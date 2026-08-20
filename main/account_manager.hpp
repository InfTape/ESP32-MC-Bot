#pragma once

#include <cstddef>
#include <string>

namespace account_manager {

inline constexpr std::size_t kMaxAccounts = 2;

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

bool Update(std::size_t account, const std::string& username,
            const std::string* password, bool enabled, bool auto_connect,
            std::string* error);
bool Connect(std::size_t account, std::string* error = nullptr);
bool Disconnect(std::size_t account);

} // namespace account_manager
