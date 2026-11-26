// http_server.cpp ── LAN HTTP 控制接口（esp_http_server）
//
// 端点：
//   GET  /          → 内嵌网页控制台（index.html，编译期打包进固件）
//   GET  /status    → JSON 运行状态（连接状态 / 堆内存 / 在线时长 / 流量统计）
//   GET  /log       → 设备日志增量拉取（?since=<游标>，X-Log-Next 响应头带回新游标）
//   GET  /inventory → 背包 JSON（46 槽窗口 0 + 主手选中位）
//   POST /hold      → 请求体 = 快捷栏槽位 0-8，切换主手持有物
//   GET  /chunk     → 所在区块缓存 + bot 脚下方块柱（连续段压缩）
//   GET  /chunks    → 可视半径内的代理区块缓存清单
//   GET  /blocks    → ?y0=&count=（≤64 层）：16×16×count 方块状态 ID，
//                     uint16 LE 二进制流（512B/层流式发送），三维视图数据源
//   GET  /blockmap.js → 状态区间→方块名映射表（flash 常量，浏览器长缓存）
//   GET  /materials.js → 可选的网页材质图集
//   POST /say       → 请求体 = 聊天内容（UTF-8 纯文本，≤256 字节）
//   POST /cmd       → 请求体 = 指令（开头的 '/' 可有可无，≤256 字节）
//   POST /jump      → 跳跃一次（原版跳跃曲线，约 0.6 秒）
//   POST /walk      → 请求体 = "north|south|east|west [距离]" 或 "dx dz"
//   POST /use       → 空请求体 = 右键使用手持物品；"x y z [face]" = 对方块右键
//   POST /attack    → 左键攻击 3 格内最近的活体实体
//   POST /reconnect → 掐断当前连接，约 5 秒后自动重连
//
// 鉴权（CONFIG_MC_HTTP_TOKEN 非空时，网页本身除外）：
//   请求头 Authorization: Bearer <token>，或查询参数 ?token=<token>
//
// 所有 handler 运行在 httpd 任务内，通过 bot_control 与 mc_afk 任务交互，
// 不得让 C++ 异常逃逸到 esp_http_server 的 C 代码（bot_control 已全部吃掉）。

#include "http_server.hpp"
#include "sdkconfig.h"

#if CONFIG_MC_HTTP_ENABLE

#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "bot_control.hpp"
#include "account_manager.hpp"
#include "mc_proxy.hpp"
#include "mc_proxy_latency.hpp"
#include "cJSON.h"
#include "log_buffer.hpp"

// 物品注册表 ID → 名称、方块状态 ID → 方块名（生成文件，协议 774）
#include "item_names.inc"
#include "block_states.inc"

static const char* BlockName(const std::uint16_t state)
{
    if (state > kBlockStateMax) return "unknown";
    // kBlockStateMin 升序且区间连续：找最后一个 min <= state
    int lo = 0, hi = kBlockCount - 1;
    while (lo < hi) {
        const int mid = (lo + hi + 1) / 2;
        if (kBlockStateMin[mid] <= state) lo = mid;
        else                              hi = mid - 1;
    }
    return kBlockNames[lo];
}

static const char* TAG = "http_ctl";

// EMBED_TXTFILES 注入的网页与方块映射表（NUL 结尾）
extern const char kIndexHtml[] asm("_binary_index_html_start");
extern const char kBlockMapJs[] asm("_binary_block_map_js_start");
#ifdef MC_DASHBOARD_MATERIALS_EMBEDDED
extern const char kDashboardMaterialsStart[] asm("_binary_dashboard_materials_local_js_gz_start");
extern const char kDashboardMaterialsEnd[] asm("_binary_dashboard_materials_local_js_gz_end");
#endif

// 聊天内容上限：256 字节 UTF-8 必然 ≤ 256 个 UTF-16 单元，
// 不会触发 Minecraft 协议的 256 字符聊天上限（超限会被服务器踢出）
static constexpr std::size_t kMaxTextLength = 256;

// ── 通用辅助 ─────────────────────────────────────────────────────────────────

static esp_err_t send_json(httpd_req_t* req, const char* status, const char* json)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static bool auth_ok(httpd_req_t* req)
{
    static constexpr const char* kToken = CONFIG_MC_HTTP_TOKEN;
    if (kToken[0] == '\0') return true; // 未配置令牌 = 不鉴权

    char header[96] = {};
    if (httpd_req_get_hdr_value_str(req, "Authorization", header, sizeof(header)) == ESP_OK) {
        constexpr const char* kPrefix = "Bearer ";
        if (strncmp(header, kPrefix, strlen(kPrefix)) == 0 &&
            strcmp(header + strlen(kPrefix), kToken) == 0)
            return true;
    }

    char query[128] = {};
    char value[64]  = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "token", value, sizeof(value)) == ESP_OK &&
        strcmp(value, kToken) == 0)
        return true;

    return false;
}

static esp_err_t reject_unauthorized(httpd_req_t* req)
{
    return send_json(req, "401 Unauthorized",
                     "{\"ok\":false,\"error\":\"unauthorized\"}");
}

/// 读取纯文本请求体到 buf（容量含结尾 NUL）；false = 过长或读取失败
static bool read_body(httpd_req_t* req, char* buf, const std::size_t buf_size)
{
    if (req->content_len >= buf_size) return false;
    std::size_t received = 0;
    while (received < req->content_len) {
        const int n = httpd_req_recv(req, buf + received,
                                     req->content_len - received);
        if (n <= 0) return false;
        received += static_cast<std::size_t>(n);
    }
    buf[received] = '\0';
    return true;
}

static std::size_t account_index(httpd_req_t* req)
{
    char query[192] = {};
    char value[8] = {};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "account", value, sizeof(value)) == ESP_OK) {
        const long account = strtol(value, nullptr, 10);
        if (account >= 0 &&
            account < static_cast<long>(account_manager::kMaxAccounts))
            return static_cast<std::size_t>(account);
    }
    return 0;
}

static std::string json_escape(const std::string& value)
{
    std::string escaped;
    escaped.reserve(value.size() + 8);
    for (const unsigned char byte : value) {
        if (byte == '"' || byte == '\\') escaped.push_back('\\');
        if (byte >= 0x20U && byte != 0x7FU)
            escaped.push_back(static_cast<char>(byte));
    }
    return escaped;
}

static esp_err_t send_action_result(httpd_req_t* req, const bot_control::SendResult result)
{
    switch (result) {
    case bot_control::SendResult::Ok:
        return send_json(req, "200 OK", "{\"ok\":true}");
    case bot_control::SendResult::NotConnected:
        return send_json(req, "503 Service Unavailable",
                         "{\"ok\":false,\"error\":\"未连接服务器（正在重连间隙）\"}");
    case bot_control::SendResult::NotInPlay:
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"尚未进入 Play 状态，稍后再试\"}");
    case bot_control::SendResult::Busy:
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"动作队列已满（执行中 + 排队 1 个），稍后再试\"}");
    case bot_control::SendResult::NoPosition:
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"尚未从服务器同步到坐标，稍后再试\"}");
    case bot_control::SendResult::NoTarget:
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"3 格内没有可攻击的活体目标\"}");
    case bot_control::SendResult::SendFailed:
    default:
        return send_json(req, "502 Bad Gateway",
                         "{\"ok\":false,\"error\":\"发送失败，连接可能已断开\"}");
    }
}

// ── 端点 handler ─────────────────────────────────────────────────────────────

static esp_err_t index_get(httpd_req_t* req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, kIndexHtml, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t accounts_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    const auto proxy = account_manager::GetProxyAccount();
    const std::string proxy_slot = proxy ? std::to_string(*proxy) : "null";
    char json[832];
    std::size_t used = static_cast<std::size_t>(
        snprintf(json, sizeof(json), "{\"ok\":true,\"proxy_slot\":%s,\"accounts\":[",
                 proxy_slot.c_str()));
    for (std::size_t i = 0; i < account_manager::kMaxAccounts; ++i) {
        account_manager::AccountInfo info{};
        account_manager::GetInfo(i, &info);
        const bot_control::Status st = bot_control::GetStatus(i);
        const int n = snprintf(
            json + used, sizeof(json) - used,
            "%s{\"id\":%u,\"username\":\"%s\",\"configured\":%s,"
            "\"enabled\":%s,\"auto_connect\":%s,\"desired_online\":%s,"
            "\"password_set\":%s,\"connected\":%s,\"state\":\"%s\"}",
            i == 0 ? "" : ",", static_cast<unsigned>(i), info.username,
            info.configured ? "true" : "false",
            info.enabled ? "true" : "false",
            info.auto_connect ? "true" : "false",
            info.desired_online ? "true" : "false",
            info.password_set ? "true" : "false",
            st.connected ? "true" : "false", st.state);
        if (n < 0 || used + static_cast<std::size_t>(n) >= sizeof(json))
            return send_json(req, "500 Internal Server Error",
                             "{\"ok\":false,\"error\":\"response overflow\"}");
        used += static_cast<std::size_t>(n);
    }
    snprintf(json + used, sizeof(json) - used, "]}");
    return send_json(req, "200 OK", json);
}

static bool valid_account_slot(const cJSON* slot)
{
    return cJSON_IsNumber(slot) && slot->valuedouble == slot->valueint &&
           slot->valueint >= 0 && slot->valueint < static_cast<int>(account_manager::kMaxAccounts);
}

static esp_err_t account_update_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    char body[512];
    if (!read_body(req, body, sizeof(body)))
        return send_json(req, "413 Payload Too Large",
                         "{\"ok\":false,\"error\":\"account payload too large\"}");

    cJSON* root = cJSON_Parse(body);
    if (root == nullptr)
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"invalid JSON\"}");
    cJSON* slot = cJSON_GetObjectItemCaseSensitive(root, "slot");
    cJSON* username = cJSON_GetObjectItemCaseSensitive(root, "username");
    cJSON* password = cJSON_GetObjectItemCaseSensitive(root, "password");
    cJSON* expected_server = cJSON_GetObjectItemCaseSensitive(root, "expected_server");
    cJSON* enabled = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    cJSON* auto_connect =
        cJSON_GetObjectItemCaseSensitive(root, "auto_connect");

    if (!valid_account_slot(slot) || !cJSON_IsString(username) ||
        !cJSON_IsBool(enabled) || !cJSON_IsBool(auto_connect) ||
        (password != nullptr && !cJSON_IsString(password)) ||
        (expected_server != nullptr && !cJSON_IsString(expected_server))) {
        cJSON_Delete(root);
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"missing or invalid fields\"}");
    }

    const int slot_number = slot->valueint;
    const std::string user = username->valuestring;
    std::string password_value;
    const std::string* password_ptr = nullptr;
    if (password != nullptr) {
        password_value = password->valuestring;
        password_ptr = &password_value;
    }
    const std::string expected = expected_server ? expected_server->valuestring : "";
    std::string error;
    const bool ok = account_manager::Update(
        static_cast<std::size_t>(slot_number), user, password_ptr,
        cJSON_IsTrue(enabled), cJSON_IsTrue(auto_connect), &error,
        expected_server ? &expected : nullptr);
    cJSON_Delete(root);
    if (!ok) {
        char response[192];
        snprintf(response, sizeof(response),
                 "{\"ok\":false,\"error\":\"%s\"}", error.c_str());
        return send_json(req, "400 Bad Request", response);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t account_connect_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    std::string error;
    if (!account_manager::Connect(account_index(req), &error)) {
        char response[192];
        snprintf(response, sizeof(response),
                 "{\"ok\":false,\"error\":\"%s\"}", error.c_str());
        return send_json(req, "409 Conflict", response);
    }
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t account_disconnect_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    account_manager::Disconnect(account_index(req));
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static esp_err_t account_delete_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    char body[128];
    if (!read_body(req, body, sizeof(body)))
        return send_json(req, "413 Payload Too Large", "{\"ok\":false,\"error\":\"请求体过大\"}");
    const std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body), &cJSON_Delete);
    const cJSON* slot = cJSON_GetObjectItemCaseSensitive(root.get(), "slot");
    const cJSON* user = cJSON_GetObjectItemCaseSensitive(root.get(), "expected_username");
    if (!valid_account_slot(slot) || !cJSON_IsString(user))
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"请选择要删除的账号\"}");
    using account_manager::DeleteResult;
    switch (account_manager::Delete(slot->valueint, user->valuestring)) {
        case DeleteResult::Deleted:
            return send_json(req, "200 OK", "{\"ok\":true}");
        case DeleteResult::AccountChanged:
            return send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"账号已变更，请刷新列表\"}");
        case DeleteResult::SaveFailed:
            return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"无法保存删除操作\"}");
    }
    return ESP_FAIL;
}

static esp_err_t proxy_default_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    char body[64];
    if (!read_body(req, body, sizeof(body)))
        return send_json(req, "413 Payload Too Large", "{\"ok\":false,\"error\":\"请求体过大\"}");
    const std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body), &cJSON_Delete);
    const cJSON* slot = cJSON_GetObjectItemCaseSensitive(root.get(), "slot");
    if (!valid_account_slot(slot))
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"请选择代理账号槽\"}");
    using account_manager::ProxyUpdate;
    switch (account_manager::UpdateProxyAccount(slot->valueint)) {
        case ProxyUpdate::Changed:
            return send_json(req, "200 OK", "{\"ok\":true,\"changed\":true}");
        case ProxyUpdate::Unchanged:
            return send_json(req, "200 OK", "{\"ok\":true,\"changed\":false}");
        case ProxyUpdate::Unavailable:
            return send_json(req, "409 Conflict", "{\"ok\":false,\"error\":\"设备的代理监听未启动\"}");
        case ProxyUpdate::Invalid:
            return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"所选账号槽尚未配置\"}");
        case ProxyUpdate::SaveFailed:
            return send_json(req, "500 Internal Server Error", "{\"ok\":false,\"error\":\"无法保存默认代理账号\"}");
    }
    return ESP_FAIL;
}

static std::string server_fields(const account_manager::ServerConfig& server)
{
    return "\"host\":\"" + json_escape(server.host) + "\",\"port\":" +
           std::to_string(server.port) + ",\"address\":\"" + json_escape(server.Address()) + '"';
}

static esp_err_t send_server_config(httpd_req_t* req, bool changed)
{
    const auto server = account_manager::GetServer();
    std::string json = "{\"ok\":true," + server_fields(server) +
        ",\"changed\":" + (changed ? "true" : "false") + ",\"history\":[";
    bool first = true;
    for (const auto& entry : account_manager::GetServerHistory()) {
        if (!first) json += ',';
        json += '{' + server_fields(entry) + '}';
        first = false;
    }
    json += "]}";
    return send_json(req, "200 OK", json.c_str());
}

static esp_err_t server_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    return send_server_config(req, false);
}

static esp_err_t server_update_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    char body[384];
    if (!read_body(req, body, sizeof(body)))
        return send_json(req, "413 Payload Too Large",
                         "{\"ok\":false,\"error\":\"server payload too large\"}");

    const std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_Parse(body), &cJSON_Delete);
    const cJSON* host = cJSON_GetObjectItemCaseSensitive(root.get(), "host");
    const cJSON* port = cJSON_GetObjectItemCaseSensitive(root.get(), "port");
    if (!cJSON_IsString(host) || !cJSON_IsNumber(port) ||
        port->valueint < 1 || port->valueint > 65535 || port->valuedouble != port->valueint)
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"enter a host and a port from 1 to 65535\"}");

    using account_manager::ServerUpdate;
    const auto result = account_manager::UpdateServer(host->valuestring,
        static_cast<std::uint16_t>(port->valueint));
    if (result == ServerUpdate::Invalid)
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"enter a valid hostname or IP address\"}");
    if (result == ServerUpdate::SaveFailed)
        return send_json(req, "500 Internal Server Error",
                         "{\"ok\":false,\"error\":\"could not save server settings\"}");
    return send_server_config(req, result == ServerUpdate::Changed);
}

static esp_err_t status_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    const std::size_t account = account_index(req);
    const bot_control::Status st = bot_control::GetStatus(account);
    account_manager::AccountInfo info{};
    account_manager::GetInfo(account, &info);
    const long long uptime_s = esp_timer_get_time() / 1000000LL;

    const std::string rank = json_escape(st.rank);
    const std::string server = json_escape(account_manager::GetServer().Address());
    char json[1152];
    snprintf(json, sizeof(json),
             "{\"ok\":true,\"connected\":%s,\"state\":\"%s\",\"action\":\"%s\","
             "\"has_pos\":%s,\"pos\":[%.2f,%.2f,%.2f],\"entities\":%u,\"uptime_s\":%lld,"
             "\"heap_free\":%u,\"heap_min\":%u,"
             "\"rx_kib\":%llu,\"keepalives\":%llu,\"pings\":%llu,"
             "\"server\":\"%s\",\"username\":\"%s\",\"rank\":\"%s\"}",
             st.connected ? "true" : "false", st.state, st.action,
             st.has_pos ? "true" : "false", st.x, st.y, st.z,
             static_cast<unsigned>(st.entities), uptime_s,
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT)),
             static_cast<unsigned long long>(st.rx_bytes / 1024ULL),
             static_cast<unsigned long long>(st.keepalives),
             static_cast<unsigned long long>(st.pings),
             server.c_str(), info.username, rank.c_str());
    return send_json(req, "200 OK", json);
}

#if CONFIG_MC_PROXY_ENABLE
static esp_err_t send_latency_rows(httpd_req_t* req, const mc_proxy_latency::Sample* rows,
                                   std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        const auto& row = rows[i];
        char ack[16] = "null", gap[16] = "null";
        if (row.ping_ack_us >= 0) std::snprintf(ack, sizeof(ack), "%" PRId32, row.ping_ack_us);
        if (row.rx_gap_us >= 0) std::snprintf(gap, sizeof(gap), "%" PRId32, row.rx_gap_us);
        char post_ack[192] = "null";
        const auto& traffic = row.post_ack;
        if (traffic.window_us) {
            const int traffic_size = std::snprintf(post_ack, sizeof(post_ack),
                "{\"window_us\":%" PRIu32 ",\"tcp_rx_bytes\":%" PRIu32 ",\"chunks\":%" PRIu32
                ",\"chunk_wire_bytes\":%" PRIu32 ",\"max_rx_idle_us\":%" PRIu32 "}",
                traffic.window_us, traffic.tcp_rx_bytes, traffic.chunks, traffic.chunk_wire_bytes,
                traffic.max_rx_idle_us);
            if (traffic_size < 0 || static_cast<std::size_t>(traffic_size) >= sizeof(post_ack))
                return ESP_FAIL;
        }
        char json[352];
        const int size = std::snprintf(json, sizeof(json),
            "%s{\"sequence\":%" PRIu32 ",\"uptime_ms\":%" PRId64 ",\"upstream_us\":%" PRIu32
            ",\"ping_ack_us\":%s,\"rx_gap_us\":%s,\"post_ack\":%s}", i ? "," : "", row.sequence,
            row.completed_us / 1000, row.upstream_us, ack, gap, post_ack);
        if (size < 0 || static_cast<std::size_t>(size) >= sizeof(json) ||
            httpd_resp_send_chunk(req, json, size) != ESP_OK) return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t proxy_latency_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    namespace latency = mc_proxy_latency;
    if (!latency::Read(nullptr, 0, nullptr).available)
        return send_json(req, "200 OK", "{\"available\":false}");

    std::unique_ptr<latency::Sample, decltype(&std::free)> samples(
        static_cast<latency::Sample*>(heap_caps_malloc(
            latency::kSampleCapacity * sizeof(latency::Sample), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
        &std::free);
    if (!samples)
        return send_json(req, "503 Service Unavailable", "{\"error\":\"latency snapshot memory unavailable\"}");
    latency::Sample spikes[latency::kSpikeCapacity];
    const auto snapshot = latency::Read(samples.get(), latency::kSampleCapacity, spikes);
    char header[192];
    const int size = std::snprintf(header, sizeof(header),
        "{\"available\":true,\"uptime_ms\":%" PRId64 ",\"completed\":%" PRIu32
        ",\"expired\":%" PRIu32 ",\"dropped\":%" PRIu32 ",\"samples\":[",
        esp_timer_get_time() / 1000, snapshot.completed, snapshot.expired, snapshot.dropped);
    if (size < 0 || static_cast<std::size_t>(size) >= sizeof(header)) return ESP_FAIL;
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (httpd_resp_send_chunk(req, header, size) != ESP_OK ||
        send_latency_rows(req, samples.get(), snapshot.samples) != ESP_OK ||
        httpd_resp_sendstr_chunk(req, "],\"spikes\":[") != ESP_OK ||
        send_latency_rows(req, spikes, snapshot.spikes) != ESP_OK ||
        httpd_resp_sendstr_chunk(req, "]}") != ESP_OK) return ESP_FAIL;
    return httpd_resp_send_chunk(req, nullptr, 0);
}
#endif

static esp_err_t log_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    std::uint32_t since = 0;
    char query[64];
    char value[16];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "since", value, sizeof(value)) == ESP_OK)
        since = static_cast<std::uint32_t>(strtoul(value, nullptr, 10));

    // 环形缓冲整段可达 CONFIG_MC_LOG_BUFFER_SIZE，临时缓冲走堆（PSRAM 优先）
    constexpr std::size_t kCap = CONFIG_MC_LOG_BUFFER_SIZE;
    char* buf = static_cast<char*>(
        heap_caps_malloc(kCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (buf == nullptr) buf = static_cast<char*>(malloc(kCap));
    if (buf == nullptr) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "oom", HTTPD_RESP_USE_STRLEN);
    }

    std::uint32_t next = 0;
    const std::size_t len = log_buffer_read(since, buf, kCap, &next);

    char next_str[16];
    snprintf(next_str, sizeof(next_str), "%u", static_cast<unsigned>(next));
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "X-Log-Next", next_str);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, buf, static_cast<ssize_t>(len));
    free(buf);
    return err;
}

static esp_err_t text_post(httpd_req_t* req, const bool as_command)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    char body[kMaxTextLength + 1];
    if (!read_body(req, body, sizeof(body)))
        return send_json(req, "413 Payload Too Large",
                         "{\"ok\":false,\"error\":\"内容过长（上限 256 字节）或读取失败\"}");
    if (body[0] == '\0')
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"请求体为空\"}");

    const std::size_t account = account_index(req);
    const auto result = as_command ? bot_control::Command(body, account)
                                   : bot_control::Say(body, account);
    return send_action_result(req, result);
}

static esp_err_t say_post(httpd_req_t* req) { return text_post(req, false); }
static esp_err_t cmd_post(httpd_req_t* req) { return text_post(req, true);  }

static esp_err_t jump_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
    return send_action_result(req, bot_control::Jump(account_index(req)));
}

/// "north|south|east|west [距离]"（方向词可缩写为首字母）或 "dx dz"
static bool parse_walk(const char* body, double* dx, double* dz)
{
    char   word[16] = {};
    double a = 0.0, b = 0.0;

    if (sscanf(body, "%lf %lf", &a, &b) == 2) {
        *dx = a;
        *dz = b;
    } else if (sscanf(body, "%15s %lf", word, &a) >= 1) {
        const double dist = (sscanf(body, "%*s %lf", &a) == 1) ? a : 1.0;
        // Minecraft 坐标系：北 = -Z，南 = +Z，东 = +X，西 = -X
        if      (strcmp(word, "north") == 0 || strcmp(word, "n") == 0) { *dx = 0;     *dz = -dist; }
        else if (strcmp(word, "south") == 0 || strcmp(word, "s") == 0) { *dx = 0;     *dz = dist;  }
        else if (strcmp(word, "east")  == 0 || strcmp(word, "e") == 0) { *dx = dist;  *dz = 0;     }
        else if (strcmp(word, "west")  == 0 || strcmp(word, "w") == 0) { *dx = -dist; *dz = 0;     }
        else return false;
    } else {
        return false;
    }

    const double total = std::sqrt(*dx * *dx + *dz * *dz);
    return std::isfinite(total) && total > 1e-6 && total <= bot_control::kMaxWalkDistance;
}

static esp_err_t walk_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    char body[64];
    if (!read_body(req, body, sizeof(body)) || body[0] == '\0')
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"格式：north|south|east|west [距离] 或 dx dz\"}");

    double dx = 0.0, dz = 0.0;
    if (!parse_walk(body, &dx, &dz))
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"无法解析，或总距离超出 0~32 格\"}");
    return send_action_result(req, bot_control::Walk(dx, dz, account_index(req)));
}

static esp_err_t use_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    char body[64];
    if (!read_body(req, body, sizeof(body)))
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"请求体过长\"}");

    if (body[0] == '\0')  // 空请求体 = 右键使用手持物品
        return send_action_result(req, bot_control::UseItem(account_index(req)));

    int x = 0, y = 0, z = 0, face = 1;
    const int matched = sscanf(body, "%d %d %d %d", &x, &y, &z, &face);
    if (matched < 3 || face < 0 || face > 5)
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"格式：空 = 右键手持物；或 x y z [face 0-5]\"}");
    return send_action_result(
        req, bot_control::UseOnBlock(x, y, z, face, account_index(req)));
}

static esp_err_t inventory_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    mc::MinecraftConnection::InventoryView view{};
    if (!bot_control::GetInventory(&view, account_index(req)))
        return send_json(req, "503 Service Unavailable",
                         "{\"ok\":false,\"error\":\"未连接服务器（正在重连间隙）\"}");

    // 46 槽全非空的最坏情况 ~4.5KB，走堆
    constexpr std::size_t kJsonCap = 6144;
    char* json = static_cast<char*>(
        heap_caps_malloc(kJsonCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (json == nullptr) json = static_cast<char*>(malloc(kJsonCap));
    if (json == nullptr) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "oom", HTTPD_RESP_USE_STRLEN);
    }

    std::size_t used = static_cast<std::size_t>(snprintf(
        json, kJsonCap, "{\"ok\":true,\"synced\":%s,\"held\":%u,\"slots\":[",
        view.synced ? "true" : "false", static_cast<unsigned>(view.held)));
    bool first = true;
    for (std::size_t i = 0; i < mc::MinecraftConnection::kInventorySize; ++i) {
        const auto& slot = view.slots[i];
        if (!slot.known || slot.item_id == 0) continue;
        const char* name = (slot.item_id > 0 && slot.item_id < kItemNameCount)
                               ? kItemNames[slot.item_id] : "unknown";
        const int n = snprintf(json + used, kJsonCap - used,
                               "%s{\"s\":%u,\"id\":%d,\"n\":\"%s\",\"c\":%u}",
                               first ? "" : ",", static_cast<unsigned>(i),
                               static_cast<int>(slot.item_id), name,
                               static_cast<unsigned>(slot.count));
        if (n < 0 || used + static_cast<std::size_t>(n) >= kJsonCap - 4) break;
        used += static_cast<std::size_t>(n);
        first = false;
    }
    snprintf(json + used, kJsonCap - used, "]}");

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

static esp_err_t chunk_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    mc::MinecraftConnection::ChunkStatus st{};
    const std::size_t account = account_index(req);
    if (!bot_control::GetChunk(&st, account))
        return send_json(req, "503 Service Unavailable",
                         "{\"ok\":false,\"error\":\"未连接服务器（正在重连间隙）\"}");
    if (!st.cached)
        return send_json(req, "200 OK",
                         "{\"ok\":true,\"cached\":false,"
                         "\"hint\":\"尚未收到所在区块（或体积超出可用内存被放弃）\"}");

    static std::uint16_t column[24 * 16];   // httpd 单任务串行,静态缓冲安全
    std::int32_t base_y = 0;
    const int n = bot_control::GetChunkColumn(
        column, 24 * 16, &base_y, account);

    constexpr std::size_t kCap = 4096;
    char* json = static_cast<char*>(
        heap_caps_malloc(kCap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (json == nullptr) json = static_cast<char*>(malloc(kCap));
    if (json == nullptr) {
        httpd_resp_set_status(req, "500 Internal Server Error");
        return httpd_resp_send(req, "oom", HTTPD_RESP_USE_STRLEN);
    }

    std::size_t used = static_cast<std::size_t>(snprintf(
        json, kCap,
        "{\"ok\":true,\"cached\":true,\"current\":%s,\"chunk\":[%ld,%ld],"
        "\"sections\":%ld,\"base_y\":%ld,\"data_bytes\":%u,\"column\":[",
        st.current ? "true" : "false", static_cast<long>(st.cx),
        static_cast<long>(st.cz), static_cast<long>(st.sections),
        static_cast<long>(st.base_y), static_cast<unsigned>(st.data_bytes)));

    // 方块柱连续段压缩：[{"from":,"to":,"b":"stone"}…]
    bool first = true;
    for (int i = 0; i < n;) {
        int j = i;
        while (j + 1 < n && column[j + 1] == column[i]) ++j;
        const int w = snprintf(json + used, kCap - used,
                               "%s{\"from\":%d,\"to\":%d,\"b\":\"%s\"}",
                               first ? "" : ",", static_cast<int>(base_y) + i,
                               static_cast<int>(base_y) + j, BlockName(column[i]));
        if (w < 0 || used + static_cast<std::size_t>(w) >= kCap - 96) break;
        used += static_cast<std::size_t>(w);
        first = false;
        i = j + 1;
    }
    used += static_cast<std::size_t>(snprintf(json + used, kCap - used, "]"));

    // 站立信息：脚下 / 脚 / 头（依赖 /status 的 pos.y；直接由列给出）
    if (n > 0) {
        bot_control::Status s = bot_control::GetStatus(account);
        const int feet = static_cast<int>(std::floor(s.y)) - base_y;
        if (s.has_pos && feet - 1 >= 0 && feet + 1 < n)
            snprintf(json + used, kCap - used,
                     ",\"standing_on\":\"%s\",\"feet\":\"%s\",\"head\":\"%s\"}",
                     BlockName(column[feet - 1]), BlockName(column[feet]),
                     BlockName(column[feet + 1]));
        else
            snprintf(json + used, kCap - used, "}");
    } else {
        snprintf(json + used, kCap - used, "}");
    }

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

static esp_err_t blockmap_get(httpd_req_t* req)
{
    httpd_resp_set_type(req, "text/javascript; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, kBlockMapJs, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t materials_get(httpd_req_t* req)
{
    httpd_resp_set_type(req, "text/javascript; charset=utf-8");
#ifdef MC_DASHBOARD_MATERIALS_EMBEDDED
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, kDashboardMaterialsStart,
                           kDashboardMaterialsEnd - kDashboardMaterialsStart);
#else
    return httpd_resp_sendstr(req, "const DASHBOARD_MATERIALS = null;");
#endif
}

static esp_err_t chunks_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);
#if CONFIG_MC_PROXY_ENABLE
    const auto account = account_index(req);
    if (mc_proxy::ForAccount(account)) {
        mc_proxy::ChunkMap map{};
        if (!mc_proxy::GetChunkMap(account, map))
            return send_json(req, "409 Conflict",
                             "{\"error\":\"等待位置同步…\"}");
        char cached[mc_proxy::kMapDiameter * mc_proxy::kMapDiameter + 1];
        for (std::size_t i = 0; i < map.cached.size(); ++i)
            cached[i] = map.cached[i] ? '1' : '0';
        cached[map.cached.size()] = '\0';
        char json[sizeof(cached) + 128];
        snprintf(json, sizeof(json),
                 "{\"cx\":%" PRId32 ",\"cz\":%" PRId32 ",\"radius\":%" PRId32
                 ",\"world\":%" PRIu32 ",\"cached\":\"%s\"}",
                 map.x, map.z, mc::kViewDistance, map.world, cached);
        return send_json(req, "200 OK", json);
    }
#endif
    return send_json(req, "200 OK", "{\"radius\":0}");
}

static void blocks_headers(httpd_req_t* req, char (&hdr)[4][16],
                           std::int32_t cx, std::int32_t cz, int y0, int count)
{
    snprintf(hdr[0], sizeof(hdr[0]), "%" PRId32, cx);
    snprintf(hdr[1], sizeof(hdr[1]), "%" PRId32, cz);
    snprintf(hdr[2], sizeof(hdr[2]), "%d", y0);
    snprintf(hdr[3], sizeof(hdr[3]), "%d", count);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "X-Chunk-X", hdr[0]);
    httpd_resp_set_hdr(req, "X-Chunk-Z", hdr[1]);
    httpd_resp_set_hdr(req, "X-Y0", hdr[2]);
    httpd_resp_set_hdr(req, "X-Count", hdr[3]);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

static esp_err_t blocks_get(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    const std::size_t account = account_index(req);
    char query[192]{};
    httpd_req_get_url_query_str(req, query, sizeof(query));
    const auto read_int = [&query](const char* key, auto& out) {
        char value[16]{};
        if (httpd_query_key_value(query, key, value, sizeof(value)) != ESP_OK) return false;
        const char* end = value + strlen(value);
        const auto result = std::from_chars(value, end, out);
        return result.ec == std::errc{} && result.ptr == end;
    };
    int y0 = 0, count = 24;
    const bool has_y0 = read_int("y0", y0);
    read_int("count", count);
    count = std::clamp(count, 1, 64);
    char hdr[4][16];
#if CONFIG_MC_PROXY_ENABLE
    std::uint32_t world = 0;
    if (read_int("world", world)) {
        std::int32_t cx = 0, cz = 0;
        if (!has_y0 || !read_int("cx", cx) || !read_int("cz", cz))
            return send_json(req, "400 Bad Request",
                             "{\"error\":\"需要区块坐标和起始 Y\"}");
        if (!mc_proxy::ForAccount(account))
            return send_json(req, "404 Not Found", "{\"error\":\"账号未启用代理区块缓存\"}");
        const std::size_t size = static_cast<std::size_t>(count) * 256;
        std::unique_ptr<std::uint16_t, decltype(&free)> states(
            static_cast<std::uint16_t*>(
                heap_caps_malloc(size * sizeof(std::uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)),
            &free);
        if (!states)
            return send_json(req, "503 Service Unavailable", "{\"error\":\"区块缓冲不足\"}");
        switch (mc_proxy::ReadMapChunk(account, world, cx, cz, y0, {states.get(), size})) {
            case mc_proxy::MapChunkResult::Missing:
                return send_json(req, "404 Not Found", "{\"error\":\"区块暂无缓存\"}");
            case mc_proxy::MapChunkResult::NoMemory:
                return send_json(req, "503 Service Unavailable", "{\"error\":\"区块解压缓冲不足\"}");
            case mc_proxy::MapChunkResult::Invalid:
                return send_json(req, "422 Unprocessable Content", "{\"error\":\"区块数据无法解析\"}");
            case mc_proxy::MapChunkResult::Ok:
                blocks_headers(req, hdr, cx, cz, y0, count);
                return httpd_resp_send(req, reinterpret_cast<const char*>(states.get()),
                                       size * sizeof(std::uint16_t));
        }
    }
#endif

    mc::MinecraftConnection::ChunkStatus st{};
    if (!bot_control::GetChunk(&st, account) || !st.cached || !st.current)
        return send_json(req, "409 Conflict",
                         "{\"ok\":false,\"error\":\"所在区块暂无缓存\"}");
    count = std::min(count, static_cast<int>(st.sections * 16));
    y0 = std::clamp(has_y0 ? y0 : st.base_y, st.base_y, st.base_y + st.sections * 16 - count);
    blocks_headers(req, hdr, st.cx, st.cz, y0, count);

    // 逐层流式输出:常驻内存只有这 512 字节(httpd 任务串行,静态安全)
    static std::uint16_t layer[256];
    for (int y = y0; y < y0 + count; ++y) {
        if (!bot_control::GetSlabLayer(
                static_cast<std::int32_t>(y), layer, account))
            std::memset(layer, 0, sizeof(layer));   // 失效层补 air,保长度可预期
        if (httpd_resp_send_chunk(req, reinterpret_cast<const char*>(layer),
                                  sizeof(layer)) != ESP_OK)
            return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

static esp_err_t hold_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    char body[8];
    if (!read_body(req, body, sizeof(body)))
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"请求体 = 快捷栏槽位 0-8\"}");
    int slot = -1;
    if (sscanf(body, "%d", &slot) != 1 || slot < 0 || slot > 8)
        return send_json(req, "400 Bad Request",
                         "{\"ok\":false,\"error\":\"槽位须为 0-8\"}");
    return send_action_result(
        req, bot_control::HoldSlot(slot, account_index(req)));
}

static esp_err_t attack_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    std::int32_t entity_id = 0;
    double       distance  = 0.0;
    const auto result =
        bot_control::Attack(&entity_id, &distance, account_index(req));
    if (result != bot_control::SendResult::Ok)
        return send_action_result(req, result);

    char json[96];
    snprintf(json, sizeof(json),
             "{\"ok\":true,\"target\":%ld,\"dist\":%.2f}",
             static_cast<long>(entity_id), distance);
    return send_json(req, "200 OK", json);
}

static esp_err_t reconnect_post(httpd_req_t* req)
{
    if (!auth_ok(req)) return reject_unauthorized(req);

    if (!bot_control::RequestReconnect(account_index(req)))
        return send_json(req, "503 Service Unavailable",
                         "{\"ok\":false,\"error\":\"当前没有活跃连接\"}");
    ESP_LOGW(TAG, "reconnect requested via HTTP");
    return send_json(req, "200 OK", "{\"ok\":true}");
}

// ── 启动 ─────────────────────────────────────────────────────────────────────

void http_server_start()
{
    httpd_config_t config  = HTTPD_DEFAULT_CONFIG();
    config.server_port     = CONFIG_MC_HTTP_PORT;
    config.stack_size      = 8192;   // handler 内有 640B JSON + 257B body 缓冲
    config.lru_purge_enable = true;
    // HTTPD reserves three sockets internally. Leave room for two Minecraft
    // sessions and one accept descriptor within LWIP's default 10 sockets.
    config.max_open_sockets = 4;
#if CONFIG_MC_PROXY_ENABLE
    config.max_open_sockets -= 2;  // Proxy listener and one Minecraft client.
#endif
    static const httpd_uri_t kRoutes[] = {
        { .uri = "/",          .method = HTTP_GET,  .handler = index_get,     .user_ctx = nullptr },
        { .uri = "/accounts",  .method = HTTP_GET,  .handler = accounts_get,  .user_ctx = nullptr },
        { .uri = "/account",   .method = HTTP_POST, .handler = account_update_post, .user_ctx = nullptr },
        { .uri = "/account/connect", .method = HTTP_POST, .handler = account_connect_post, .user_ctx = nullptr },
        { .uri = "/account/disconnect", .method = HTTP_POST, .handler = account_disconnect_post, .user_ctx = nullptr },
        { .uri = "/account/delete", .method = HTTP_POST, .handler = account_delete_post, .user_ctx = nullptr },
        { .uri = "/proxy/default", .method = HTTP_POST, .handler = proxy_default_post, .user_ctx = nullptr },
        { .uri = "/server",    .method = HTTP_GET,  .handler = server_get,     .user_ctx = nullptr },
        { .uri = "/server",    .method = HTTP_POST, .handler = server_update_post, .user_ctx = nullptr },
        { .uri = "/status",    .method = HTTP_GET,  .handler = status_get,    .user_ctx = nullptr },
        { .uri = "/log",       .method = HTTP_GET,  .handler = log_get,       .user_ctx = nullptr },
#if CONFIG_MC_PROXY_ENABLE
        { .uri = "/proxy/latency", .method = HTTP_GET, .handler = proxy_latency_get, .user_ctx = nullptr },
#endif
        { .uri = "/inventory", .method = HTTP_GET,  .handler = inventory_get, .user_ctx = nullptr },
        { .uri = "/chunk",     .method = HTTP_GET,  .handler = chunk_get,     .user_ctx = nullptr },
        { .uri = "/chunks",    .method = HTTP_GET,  .handler = chunks_get,    .user_ctx = nullptr },
        { .uri = "/blocks",    .method = HTTP_GET,  .handler = blocks_get,    .user_ctx = nullptr },
        { .uri = "/blockmap.js", .method = HTTP_GET, .handler = blockmap_get, .user_ctx = nullptr },
        { .uri = "/materials.js", .method = HTTP_GET, .handler = materials_get, .user_ctx = nullptr },
        { .uri = "/hold",      .method = HTTP_POST, .handler = hold_post,     .user_ctx = nullptr },
        { .uri = "/say",       .method = HTTP_POST, .handler = say_post,      .user_ctx = nullptr },
        { .uri = "/cmd",       .method = HTTP_POST, .handler = cmd_post,      .user_ctx = nullptr },
        { .uri = "/jump",      .method = HTTP_POST, .handler = jump_post,     .user_ctx = nullptr },
        { .uri = "/walk",      .method = HTTP_POST, .handler = walk_post,     .user_ctx = nullptr },
        { .uri = "/use",       .method = HTTP_POST, .handler = use_post,      .user_ctx = nullptr },
        { .uri = "/attack",    .method = HTTP_POST, .handler = attack_post,   .user_ctx = nullptr },
        { .uri = "/reconnect", .method = HTTP_POST, .handler = reconnect_post, .user_ctx = nullptr },
    };
    config.max_uri_handlers = std::size(kRoutes);
    httpd_handle_t server = nullptr;
    const esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        return;
    }
    for (const httpd_uri_t& route : kRoutes)
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &route));

    ESP_LOGI(TAG, "HTTP 控制台已启动，端口 %d", CONFIG_MC_HTTP_PORT);
}

#endif // CONFIG_MC_HTTP_ENABLE
