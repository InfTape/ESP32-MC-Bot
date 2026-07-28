#include "account_manager.hpp"

#include <cctype>
#include <cstdint>
#include <cstring>
#include <exception>
#include <string>

#include "bot_control.hpp"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mc_protocol.hpp"
#include "nvs.h"
#include "sdkconfig.h"
#include "takeover_proxy.hpp"

static const char* TAG = "accounts";

namespace account_manager {
namespace {

struct Slot {
    char username[17] = {};
    char password[65] = {};
    bool enabled = false;
    bool auto_connect = false;
    volatile bool desired_online = false;
};

Slot s_slots[kMaxAccounts];
SemaphoreHandle_t s_mutex = nullptr;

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

void SaveSlot(nvs_handle_t nvs, const std::size_t account, const Slot& slot)
{
    char key[3];
    Key(key, 'u', account);
    ESP_ERROR_CHECK(nvs_set_str(nvs, key, slot.username));
    Key(key, 'p', account);
    ESP_ERROR_CHECK(nvs_set_str(nvs, key, slot.password));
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

bool CopyCredentials(const std::size_t account, std::string* username,
                     std::string* password)
{
    Lock lock;
    const Slot& slot = s_slots[account];
    if (!slot.enabled || !slot.desired_online || slot.username[0] == '\0')
        return false;
    *username = slot.username;
    *password = slot.password;
    return true;
}

void AccountTask(void* arg)
{
    const std::size_t account =
        reinterpret_cast<std::uintptr_t>(arg);
    ESP_LOGI(TAG, "account %u task started",
             static_cast<unsigned>(account));

    for (;;) {
        std::string username;
        std::string password;
        if (!CopyCredentials(account, &username, &password)) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        try {
            ESP_LOGI(TAG, "account %u connecting as %s",
                     static_cast<unsigned>(account), username.c_str());
            mc::MinecraftConnection conn;
            conn.Connect(CONFIG_MC_HOST,
                         static_cast<std::uint16_t>(CONFIG_MC_PORT),
                         username, password);
            takeover_proxy::UpstreamRegistration takeover_registration(
                account, &conn);
            bot_control::ConnRegistration registration(account, &conn);
            conn.Run(s_slots[account].desired_online);
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "account %u connection ended: %s",
                     static_cast<unsigned>(account), e.what());
        } catch (...) {
            ESP_LOGE(TAG, "account %u connection ended: unknown error",
                     static_cast<unsigned>(account));
        }

        for (int i = 0; i < 20 && s_slots[account].desired_online; ++i)
            vTaskDelay(pdMS_TO_TICKS(250));
    }
}

} // namespace

void Init()
{
    s_mutex = xSemaphoreCreateMutex();
    configASSERT(s_mutex != nullptr);

    nvs_handle_t nvs;
    ESP_ERROR_CHECK(nvs_open("mc_accounts", NVS_READWRITE, &nvs));
    bool changed = false;
    for (std::size_t i = 0; i < kMaxAccounts; ++i) {
        char key[3];
        Key(key, 'u', i);
        const bool exists =
            ReadString(nvs, key, s_slots[i].username,
                       sizeof(s_slots[i].username));
        Key(key, 'p', i);
        (void)ReadString(nvs, key, s_slots[i].password,
                         sizeof(s_slots[i].password));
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
    static const char* kNames[kMaxAccounts] = {"mc_acct0", "mc_acct1"};
    for (std::size_t i = 0; i < kMaxAccounts; ++i) {
        const BaseType_t created = xTaskCreate(
            AccountTask, kNames[i], 16384,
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
    out->password_set = slot.password[0] != '\0';
    return true;
}

bool Update(const std::size_t account, const std::string& username,
            const std::string* password, const bool enabled,
            const bool auto_connect, std::string* error)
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
        const std::size_t other = account == 0 ? 1 : 0;
        if (enabled && s_slots[other].enabled &&
            username == s_slots[other].username) {
            if (error) *error = "duplicate username";
            return false;
        }
        Slot& slot = s_slots[account];
        reconnect = slot.desired_online &&
                    (username != slot.username ||
                     (password != nullptr && *password != slot.password));
        std::memset(slot.username, 0, sizeof(slot.username));
        std::memcpy(slot.username, username.data(), username.size());
        if (password != nullptr) {
            std::memset(slot.password, 0, sizeof(slot.password));
            std::memcpy(slot.password, password->data(), password->size());
        }
        slot.enabled = enabled;
        slot.auto_connect = auto_connect;
        if (!enabled) slot.desired_online = false;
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
    }
    (void)bot_control::RequestReconnect(account);
    return true;
}

} // namespace account_manager
