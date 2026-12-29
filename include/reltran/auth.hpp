#pragma once

#include "reltran/error.hpp"
#include "reltran/sql_binder.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace reltran::auth {

enum class UserRole : std::uint8_t {
  kReadOnly = 0,
  kReadWrite = 1,
  kAdmin = 2,
};

[[nodiscard]] std::string_view RoleToString(UserRole role) noexcept;
[[nodiscard]] Result<UserRole> ParseRole(std::string_view text);

struct AuthConfig {
  std::uint32_t pbkdf2_iterations{100000U};
  std::size_t max_failed_attempts{5U};
  std::chrono::milliseconds lockout_duration{30000};
};

struct UserRecord {
  std::string username;
  UserRole role{UserRole::kReadOnly};
  std::uint32_t iterations{100000U};
  std::vector<std::uint8_t> salt;
  std::vector<std::uint8_t> hash;
};

/// Persistent credential and role manager using OpenSSL PBKDF2-HMAC-SHA256,
/// CSPRNG salts, constant-time verification, 0600 permissions, and brute-force throttling.
class AuthManager {
 public:
  explicit AuthManager(std::filesystem::path store_path, AuthConfig config = {});

  /// Loads existing credential store if present.
  Status Load();

  /// Initializes the first admin account if the store has no users yet.
  Status InitializeAdmin(std::string_view username, std::string_view password);

  [[nodiscard]] bool HasUsers() const;

  Status CreateUser(UserRole actor_role,
                    std::string_view username,
                    std::string_view password,
                    UserRole new_role);
  Status DropUser(UserRole actor_role, std::string_view username);
  Status RotatePassword(UserRole actor_role,
                        std::string_view actor_username,
                        std::string_view target_username,
                        std::string_view new_password);
  [[nodiscard]] Result<std::vector<std::pair<std::string, UserRole>>> ListUsers(
      UserRole actor_role) const;
  [[nodiscard]] std::optional<UserRole> GetUserRole(std::string_view username) const;

  [[nodiscard]] Result<UserRole> Authenticate(std::string_view username,
                                              std::string_view password,
                                              std::string_view client_key = "default");

  [[nodiscard]] std::uint64_t FailedAuthCount() const;

 private:
  struct ThrottleState {
    std::size_t failures{0};
    std::chrono::steady_clock::time_point locked_until{};
  };

  Status PersistLocked() const;
  [[nodiscard]] Result<UserRecord> MakeUserRecord(std::string_view username,
                                                  std::string_view password,
                                                  UserRole role) const;
  [[nodiscard]] static bool VerifyPassword(const UserRecord& rec, std::string_view password);

  std::filesystem::path store_path_;
  AuthConfig config_;
  mutable std::mutex mu_;
  std::unordered_map<std::string, UserRecord> users_;
  std::unordered_map<std::string, ThrottleState> throttles_;
  std::uint64_t failed_auth_count_{0};
};

/// Centralized authorization check on parsed & bound AST statements.
Status AuthorizeBoundStatement(UserRole role, const sql::BoundStatement& stmt);

}  // namespace reltran::auth
