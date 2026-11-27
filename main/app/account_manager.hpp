#pragma once
// account_manager.hpp ── 多账号 NVS 配置管理、服务器切换历史与连接任务调度

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "app/app_limits.hpp"

namespace account_manager {

inline constexpr std::size_t kMaxAccounts = app::kMaxAccounts;
inline constexpr std::size_t kMaxHostLength = app::kMaxHostLength;

struct ServerConfig {
    std::string host;
    std::uint16_t port;

    std::string Address() const;
    bool operator==(const ServerConfig&) const = default;
};

enum class ServerUpdate { Changed, Unchanged, Invalid, SaveFailed };
enum class ProxyUpdate { Changed, Unchanged, Unavailable, Invalid, SaveFailed };
enum class DeleteResult { Deleted, AccountChanged, SaveFailed };

struct AccountInfo {
    char username[17];
    bool configured;
    bool enabled;
    bool auto_connect;
    bool desired_online;
    bool password_set;
};

void Init();
void StartTasks();
bool GetInfo(std::size_t account, AccountInfo* out);
ServerConfig GetServer();
std::vector<ServerConfig> GetServerHistory();
ServerUpdate UpdateServer(std::string host, std::uint16_t port);
std::optional<std::size_t> GetProxyAccount();
ProxyUpdate UpdateProxyAccount(std::size_t account);

bool Update(std::size_t account, const std::string& username,
            const std::string* password, bool enabled, bool auto_connect,
            std::string* error, const std::string* expected_server = nullptr);
bool Connect(std::size_t account, std::string* error = nullptr);
bool Disconnect(std::size_t account);
DeleteResult Delete(std::size_t account, const std::string& expected_username);

} // namespace account_manager
