#include "app/account_manager.hpp"

#include <arpa/inet.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <utility>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

#include "app/bot_control.hpp"
#include "protocol/mc_connection.hpp"
#include "proxy/mc_proxy.hpp"

static const char* TAG = "accounts";

namespace account_manager {
namespace {

struct Slot {
    char username[17] = {};
    char password[65] = {};
    std::string password_server;
    bool enabled = false;
    bool auto_connect = false;
    volatile bool desired_online = false;
    std::atomic<std::uint32_t> revision{0};
};

Slot s_slots[kMaxAccounts];
SemaphoreHandle_t s_mutex = nullptr;
ServerConfig s_server{CONFIG_MC_HOST, CONFIG_MC_PORT};
std::vector<ServerConfig> s_server_history;
constexpr char kServerKey[] = "server";
constexpr char kServerHistoryKey[] = "server_history";
constexpr std::size_t kServerHistoryLimit = 8;
#if CONFIG_MC_PROXY_ENABLE
constexpr char kProxyAccountKey[] = "proxy_slot";
// Only one connection may own the proxy's replay state through its destructor.
std::mutex s_proxy_connection;
#endif

struct Lock {
    Lock() { xSemaphoreTake(s_mutex, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(s_mutex); }
};

bool ValidUsername(const std::string& username)
{
    if (username.empty() || username.size() > 16) return false;
    for (const unsigned char c : username) {
        if (!(std::isalnum(c) || c == '_')) return false;
    }
    return true;
}

bool NormalizeHost(std::string& host)
{
    if (host.empty() || host.size() > kMaxHostLength) return false;
    if (host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);
    if (host.find(':') != std::string::npos) {
        in6_addr address{};
        char canonical[INET6_ADDRSTRLEN];
        if (inet_pton(AF_INET6, host.c_str(), &address) != 1 ||
            !inet_ntop(AF_INET6, &address, canonical, sizeof(canonical)))
            return false;
        host = canonical;
        return true;
    }

    if (!host.empty() && host.back() == '.') host.pop_back();
    if (host.empty()) return false;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= host.size(); ++i) {
        if (i == host.size() || host[i] == '.') {
            if (i == start || i - start > 63 || host[start] == '-' || host[i - 1] == '-')
                return false;
            start = i + 1;
            continue;
        }
        char& c = host[i];
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return true;
}

void Key(char* out, const char prefix, const std::size_t account)
{
    out[0] = prefix;
    out[1] = static_cast<char>('0' + account);
    out[2] = '\0';
}

bool ReadString(nvs_handle_t nvs, const char* key, char* out,
                const std::size_t cap)
{
    std::size_t len = cap;
    return nvs_get_str(nvs, key, out, &len) == ESP_OK;
}

std::optional<ServerConfig> ParseAddress(std::string address)
{
    const auto sep = address.rfind(':');
    if (sep == std::string::npos) return std::nullopt;
    unsigned port = 0;
    const char* end = address.data() + address.size();
    const auto parsed = std::from_chars(address.data() + sep + 1, end, port);
    if (parsed.ec != std::errc{} || parsed.ptr != end || port == 0 || port > 65535)
        return std::nullopt;
    std::string host = address.substr(0, sep);
    if (!NormalizeHost(host)) return std::nullopt;
    return ServerConfig{std::move(host), static_cast<std::uint16_t>(port)};
}

void LoadServers(nvs_handle_t nvs)
{
    char stored[kMaxHostLength + 9]{};
    if (ReadString(nvs, kServerKey, stored, sizeof(stored))) {
        if (auto server = ParseAddress(stored)) s_server = std::move(*server);
    }
    std::string history((kMaxHostLength + 9) * kServerHistoryLimit + 1, '\0');
    if (!ReadString(nvs, kServerHistoryKey, history.data(), history.size())) return;
    history.resize(std::strlen(history.c_str()));
    for (std::size_t start = 0;
         start < history.size() && s_server_history.size() < kServerHistoryLimit;) {
        const auto end = history.find('\n', start);
        if (auto server = ParseAddress(history.substr(start, end - start));
            server && std::find(s_server_history.begin(), s_server_history.end(), *server) == s_server_history.end())
            s_server_history.push_back(std::move(*server));
        if (end == std::string::npos) break;
        start = end + 1;
    }
}

bool StoreString(const char* key, const std::string& value)
{
    nvs_handle_t nvs;
    if (nvs_open("mc_accounts", NVS_READWRITE, &nvs) != ESP_OK) return false;
    esp_err_t result = nvs_set_str(nvs, key, value.c_str());
    if (result == ESP_OK) result = nvs_commit(nvs);
    nvs_close(nvs);
    return result == ESP_OK;
}

void RecordServer(const ServerConfig& server)
{
    Lock lock;
    if (!s_server_history.empty() && s_server_history.front() == server) return;
    std::erase(s_server_history, server);
    s_server_history.insert(s_server_history.begin(), server);
    if (s_server_history.size() > kServerHistoryLimit) s_server_history.pop_back();
    std::string stored;
    for (const auto& entry : s_server_history) stored += entry.Address() + '\n';
    if (!StoreString(kServerHistoryKey, stored))
        ESP_LOGW(TAG, "Could not save server history");
}

bool LoadPassword(nvs_handle_t nvs, std::size_t account, Slot& slot,
                  const std::string& default_server)
{
    char key[3];
    Key(key, 'c', account);
    char record[kMaxHostLength + 9 + sizeof(slot.password)]{};
    if (ReadString(nvs, key, record, sizeof(record))) {
        const char* separator = std::strchr(record, '\n');
        if (separator && std::strlen(separator + 1) < sizeof(slot.password)) {
            slot.password_server.assign(record, static_cast<std::size_t>(separator - record));
            std::strcpy(slot.password, separator + 1);
        }
        return false;
    }
    Key(key, 'p', account);
    if (!ReadString(nvs, key, slot.password, sizeof(slot.password))) return false;
    slot.password_server = default_server;
    return true;
}

void SaveSlot(nvs_handle_t nvs, const std::size_t account, const Slot& slot)
{
    char key[3];
    Key(key, 'u', account);
    ESP_ERROR_CHECK(nvs_set_str(nvs, key, slot.username));
    Key(key, 'c', account);
    const std::string credential = slot.password_server + '\n' + slot.password;
    ESP_ERROR_CHECK(nvs_set_str(nvs, key, credential.c_str()));
    Key(key, 'e', account);
    ESP_ERROR_CHECK(nvs_set_u8(nvs, key, slot.enabled ? 1 : 0));
    Key(key, 'a', account);
    ESP_ERROR_CHECK(nvs_set_u8(nvs, key, slot.auto_connect ? 1 : 0));
}

void Persist(const std::size_t account)
{
    nvs_handle_t nvs;
    if (nvs_open("mc_accounts", NVS_READWRITE, &nvs) != ESP_OK) return;
    {
        Lock lock;
        SaveSlot(nvs, account, s_slots[account]);
    }
    nvs_commit(nvs);
    nvs_close(nvs);
}

bool CopyConnectionSettings(const std::size_t account, std::string& username,
                            std::string& password, ServerConfig& server,
                            std::uint32_t& revision, bool& proxy)
{
    Lock lock;
    const Slot& slot = s_slots[account];
    if (!slot.enabled || !slot.desired_online || slot.username[0] == '\0')
        return false;
    username = slot.username;
    server = s_server;
    if (slot.password_server == server.Address()) password = slot.password;
    revision = slot.revision.load();
    proxy = mc_proxy::ForAccount(account);
    return true;
}

void AccountTask(void* arg)
{
    const std::size_t account = reinterpret_cast<std::uintptr_t>(arg);
    ESP_LOGI(TAG, "account %u task started", static_cast<unsigned>(account));

    for (;;) {
        std::string username;
        std::string password;
        ServerConfig server{};
        std::uint32_t revision = 0;
        bool proxy = false;
        if (!CopyConnectionSettings(account, username, password, server, revision, proxy)) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        try {
#if CONFIG_MC_PROXY_ENABLE
            std::unique_lock lease(s_proxy_connection, std::defer_lock);
            if (proxy) lease.lock();
#endif
            if (s_slots[account].revision.load() != revision) continue;
            ESP_LOGI(TAG, "account %u connecting as %s",
                     static_cast<unsigned>(account), username.c_str());
            mc::IUpstreamBridge* bridge =
                proxy ? mc_proxy::BridgeForAccount(account) : nullptr;
            mc::MinecraftConnection conn(bridge, account);
            conn.Connect(server.host, server.port, username, password);
            bot_control::ConnRegistration registration(account, &conn);
            if (s_slots[account].revision.load() != revision) continue;
            conn.Run(s_slots[account].desired_online, [&] { RecordServer(server); });
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "account %u connection ended: %s",
                     static_cast<unsigned>(account), e.what());
        } catch (...) {
            ESP_LOGE(TAG, "account %u connection ended: unknown error",
                     static_cast<unsigned>(account));
        }

        for (int i = 0; i < 20 && s_slots[account].desired_online &&
                        s_slots[account].revision.load() == revision; ++i)
            vTaskDelay(pdMS_TO_TICKS(250));
    }
}

} // namespace

std::string ServerConfig::Address() const
{
    const auto port_text = std::to_string(port);
    if (host.find(':') != std::string::npos) return "[" + host + "]:" + port_text;
    return host + ':' + port_text;
}

void Init()
{
    s_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mutex != nullptr);

    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open("mc_accounts", NVS_READWRITE, &nvs));
    (void)NormalizeHost(s_server.host);
    const std::string default_server = s_server.Address();
    LoadServers(nvs);
#if CONFIG_MC_PROXY_ENABLE
    char stored_proxy[2]{};
    if (ReadString(nvs, kProxyAccountKey, stored_proxy, sizeof(stored_proxy)) &&
        stored_proxy[0] >= '0' && stored_proxy[0] < '0' + kMaxAccounts)
        mc_proxy::SetDefaultAccount(static_cast<std::size_t>(stored_proxy[0] - '0'));
#endif
    bool changed = false;
    for (std::size_t i = 0; i < kMaxAccounts; ++i) {
        char key[3];
        Key(key, 'u', i);
        const bool exists =
            ReadString(nvs, key, s_slots[i].username,
                       sizeof(s_slots[i].username));
        if (exists && s_slots[i].username[0] == '\0') continue;
        if (LoadPassword(nvs, i, s_slots[i], default_server)) changed = true;
        std::uint8_t value = 0;
        Key(key, 'e', i);
        if (nvs_get_u8(nvs, key, &value) == ESP_OK)
            s_slots[i].enabled = value != 0;
        Key(key, 'a', i);
        if (nvs_get_u8(nvs, key, &value) == ESP_OK)
            s_slots[i].auto_connect = value != 0;

        if (!exists && i == 0) {
            std::strncpy(s_slots[i].username, CONFIG_MC_USERNAME,
                         sizeof(s_slots[i].username) - 1);
            std::strncpy(s_slots[i].password, CONFIG_MC_AUTHME_PASSWORD,
                         sizeof(s_slots[i].password) - 1);
            s_slots[i].password_server = default_server;
            s_slots[i].enabled = true;
            s_slots[i].auto_connect = true;
            changed = true;
        }
        s_slots[i].desired_online =
            s_slots[i].enabled && s_slots[i].auto_connect;
    }
    if (changed) {
        for (std::size_t i = 0; i < kMaxAccounts; ++i)
            SaveSlot(nvs, i, s_slots[i]);
        ESP_ERROR_CHECK(nvs_commit(nvs));
    }
    nvs_close(nvs);
}

void StartTasks()
{
    for (std::size_t i = 0; i < kMaxAccounts; ++i) {
        char task_name[16];
        std::snprintf(task_name, sizeof(task_name), "mc_acct%u",
                      static_cast<unsigned>(i));
        const BaseType_t created = xTaskCreate(
            AccountTask, task_name, 16384,
            reinterpret_cast<void*>(static_cast<std::uintptr_t>(i)),
            5, nullptr);
        configASSERT(created == pdPASS);
    }
}

bool GetInfo(const std::size_t account, AccountInfo* out)
{
    if (account >= kMaxAccounts || out == nullptr) return false;
    Lock lock;
    const Slot& slot = s_slots[account];
    std::memset(out, 0, sizeof(*out));
    std::strncpy(out->username, slot.username, sizeof(out->username) - 1);
    out->configured = slot.username[0] != '\0';
    out->enabled = slot.enabled;
    out->auto_connect = slot.auto_connect;
    out->desired_online = slot.desired_online;
    out->password_set =
        slot.password[0] != '\0' && slot.password_server == s_server.Address();
    return true;
}

ServerConfig GetServer()
{
    Lock lock;
    return s_server;
}

std::vector<ServerConfig> GetServerHistory()
{
    Lock lock;
    return s_server_history;
}

ServerUpdate UpdateServer(std::string host, const std::uint16_t port)
{
    if (port == 0 || !NormalizeHost(host)) return ServerUpdate::Invalid;
    ServerConfig next{std::move(host), port};
    {
        Lock lock;
        if (next == s_server) return ServerUpdate::Unchanged;
        if (!StoreString(kServerKey, next.Address())) return ServerUpdate::SaveFailed;
        s_server = std::move(next);
        for (auto& slot : s_slots) ++slot.revision;
    }
    for (std::size_t i = 0; i < kMaxAccounts; ++i)
        (void)bot_control::RequestReconnect(i);
    return ServerUpdate::Changed;
}

std::optional<std::size_t> GetProxyAccount()
{
#if CONFIG_MC_PROXY_ENABLE
    if (mc_proxy::Available()) return mc_proxy::DefaultAccount();
#endif
    return std::nullopt;
}

ProxyUpdate UpdateProxyAccount(const std::size_t account)
{
#if CONFIG_MC_PROXY_ENABLE
    if (!mc_proxy::Available()) return ProxyUpdate::Unavailable;
    Lock lock;
    if (account >= kMaxAccounts || s_slots[account].username[0] == '\0')
        return ProxyUpdate::Invalid;
    const auto previous = mc_proxy::DefaultAccount();
    if (previous == account) return ProxyUpdate::Unchanged;
    if (!StoreString(kProxyAccountKey, std::to_string(account)))
        return ProxyUpdate::SaveFailed;
    mc_proxy::SetDefaultAccount(account);
    ++s_slots[previous].revision;
    ++s_slots[account].revision;
    (void)bot_control::RequestReconnect(previous);
    (void)bot_control::RequestReconnect(account);
    return ProxyUpdate::Changed;
#else
    (void)account;
    return ProxyUpdate::Unavailable;
#endif
}

bool Update(const std::size_t account, const std::string& username,
            const std::string* password, const bool enabled,
            const bool auto_connect, std::string* error,
            const std::string* expected_server)
{
    if (account >= kMaxAccounts) {
        if (error) *error = "invalid account";
        return false;
    }
    if (!username.empty() && !ValidUsername(username)) {
        if (error) *error = "username must be 1-16 letters, digits or underscore";
        return false;
    }
    if (enabled && username.empty()) {
        if (error) *error = "enabled account requires a username";
        return false;
    }
    if (password != nullptr && password->size() > 64) {
        if (error) *error = "password too long";
        return false;
    }

    bool reconnect = false;
    {
        Lock lock;
        const std::string server_address = s_server.Address();
        if (password && expected_server && *expected_server != server_address) {
            if (error) *error = "server changed, refresh before saving the password";
            return false;
        }
        for (std::size_t other = 0; other < kMaxAccounts; ++other) {
            if (other != account && enabled && s_slots[other].enabled &&
                username == s_slots[other].username) {
                if (error) *error = "duplicate username";
                return false;
            }
        }
        Slot& slot = s_slots[account];
        const bool username_changed = username != slot.username;
        reconnect = slot.desired_online &&
                    (username_changed ||
                     (password != nullptr && (*password != slot.password ||
                                              slot.password_server != server_address)));
        std::memset(slot.username, 0, sizeof(slot.username));
        std::memcpy(slot.username, username.data(), username.size());
        if (username_changed) {
            std::memset(slot.password, 0, sizeof(slot.password));
            slot.password_server.clear();
        }
        if (password != nullptr) {
            std::memset(slot.password, 0, sizeof(slot.password));
            std::memcpy(slot.password, password->data(), password->size());
            slot.password_server = server_address;
        }
        slot.enabled = enabled;
        slot.auto_connect = auto_connect;
        if (!enabled) slot.desired_online = false;
        if (reconnect || !enabled) ++slot.revision;
    }

    Persist(account);
    if (reconnect || !enabled)
        (void)bot_control::RequestReconnect(account);
    return true;
}

bool Connect(const std::size_t account, std::string* error)
{
    if (account >= kMaxAccounts) return false;
    {
        Lock lock;
        Slot& slot = s_slots[account];
        if (!slot.enabled || slot.username[0] == '\0') {
            if (error) *error = "account is disabled or not configured";
            return false;
        }
        slot.desired_online = true;
    }
    return true;
}

bool Disconnect(const std::size_t account)
{
    if (account >= kMaxAccounts) return false;
    {
        Lock lock;
        s_slots[account].desired_online = false;
        ++s_slots[account].revision;
    }
    (void)bot_control::RequestReconnect(account);
    return true;
}

DeleteResult Delete(const std::size_t account, const std::string& expected_username)
{
    Lock lock;
    if (account >= kMaxAccounts || expected_username.empty() ||
        expected_username != s_slots[account].username)
        return DeleteResult::AccountChanged;

    char key[3];
    Key(key, 'u', account);
    if (!StoreString(key, "")) return DeleteResult::SaveFailed;

    nvs_handle_t nvs;
    if (nvs_open("mc_accounts", NVS_READWRITE, &nvs) == ESP_OK) {
        for (const char prefix : {'c', 'p', 'e', 'a'}) {
            Key(key, prefix, account);
            const auto result = nvs_erase_key(nvs, key);
            if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND)
                ESP_LOGW(TAG, "Could not erase an obsolete account setting");
        }
        if (nvs_commit(nvs) != ESP_OK)
            ESP_LOGW(TAG, "Could not commit account cleanup");
        nvs_close(nvs);
    }

    Slot& slot = s_slots[account];
    std::memset(slot.username, 0, sizeof(slot.username));
    std::memset(slot.password, 0, sizeof(slot.password));
    slot.password_server.clear();
    slot.enabled = false;
    slot.auto_connect = false;
    slot.desired_online = false;
    ++slot.revision;
    (void)bot_control::RequestReconnect(account);
    return DeleteResult::Deleted;
}

} // namespace account_manager
