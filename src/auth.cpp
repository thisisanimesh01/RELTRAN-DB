#include "reltran/auth.hpp"

#include "reltran/file_io.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <cctype>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace reltran::auth {

namespace {

constexpr std::size_t kSaltBytes = 16U;
constexpr std::size_t kHashBytes = 32U;
constexpr std::size_t kMinPasswordLen = 8U;

Status ValidateUsername(std::string_view name) {
  if (name.empty() || name.size() > 64U) {
    return Status::Err(ErrorCode::kInvalidArgument, "username length must be 1..64");
  }
  for (const char raw : name) {
    const auto ch = static_cast<unsigned char>(raw);
    if (!(std::isalnum(ch) || ch == '_' || ch == '-')) {
      return Status::Err(ErrorCode::kInvalidArgument,
                         "username may only contain alphanumeric, '_', or '-'");
    }
  }
  return Status::Ok();
}

Status ValidatePasswordPolicy(std::string_view password) {
  if (password.size() < kMinPasswordLen || password.size() > 1024U) {
    return Status::Err(ErrorCode::kInvalidArgument,
                       "password length must be between 8 and 1024 characters");
  }
  return Status::Ok();
}

std::string HexEncode(const std::vector<std::uint8_t>& data) {
  std::ostringstream oss;
  oss << std::hex << std::setfill('0');
  for (const std::uint8_t b : data) {
    oss << std::setw(2) << static_cast<unsigned>(b);
  }
  return oss.str();
}

Result<std::vector<std::uint8_t>> HexDecode(std::string_view hex) {
  if (hex.size() % 2 != 0) {
    return Result<std::vector<std::uint8_t>>::Err(ErrorCode::kCorruptedData, "odd hex length");
  }
  std::vector<std::uint8_t> out;
  out.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    unsigned int byte = 0;
    try {
      byte = static_cast<unsigned int>(std::stoul(std::string(hex.substr(i, 2)), nullptr, 16));
    } catch (...) {
      return Result<std::vector<std::uint8_t>>::Err(ErrorCode::kCorruptedData, "invalid hex");
    }
    out.push_back(static_cast<std::uint8_t>(byte));
  }
  return out;
}

}  // namespace

std::string_view RoleToString(UserRole role) noexcept {
  switch (role) {
    case UserRole::kReadOnly:
      return "read_only";
    case UserRole::kReadWrite:
      return "read_write";
    case UserRole::kAdmin:
      return "admin";
  }
  return "read_only";
}

Result<UserRole> ParseRole(std::string_view text) {
  if (text == "read_only") return UserRole::kReadOnly;
  if (text == "read_write") return UserRole::kReadWrite;
  if (text == "admin") return UserRole::kAdmin;
  return Result<UserRole>::Err(ErrorCode::kInvalidArgument, "unknown user role");
}

AuthManager::AuthManager(std::filesystem::path store_path, AuthConfig config)
    : store_path_(std::move(store_path)), config_(config) {}

Status AuthManager::Load() {
  std::lock_guard<std::mutex> lk(mu_);
  std::error_code ec;
  if (!std::filesystem::exists(store_path_, ec)) {
    return Status::Ok();
  }
  std::ifstream ifs(store_path_);
  if (!ifs.is_open()) {
    return Status::Err(ErrorCode::kIoError, "failed to open user credential store");
  }

  std::unordered_map<std::string, UserRecord> loaded;
  std::string line;
  while (std::getline(ifs, line)) {
    if (line.empty() || line[0] == '#') continue;
    std::istringstream iss(line);
    std::string uname;
    std::string role_str;
    std::string iter_str;
    std::string salt_hex;
    std::string hash_hex;
    if (!std::getline(iss, uname, ':') || !std::getline(iss, role_str, ':') ||
        !std::getline(iss, iter_str, ':') || !std::getline(iss, salt_hex, ':') ||
        !std::getline(iss, hash_hex)) {
      return Status::Err(ErrorCode::kCorruptedData, "malformed credential record");
    }
    auto role_res = ParseRole(role_str);
    if (!role_res.ok()) return Status(role_res.error());
    auto salt_res = HexDecode(salt_hex);
    if (!salt_res.ok()) return Status(salt_res.error());
    auto hash_res = HexDecode(hash_hex);
    if (!hash_res.ok()) return Status(hash_res.error());

    UserRecord rec;
    rec.username = std::move(uname);
    rec.role = role_res.value();
    try {
      rec.iterations = static_cast<std::uint32_t>(std::stoul(iter_str));
    } catch (...) {
      return Status::Err(ErrorCode::kCorruptedData, "invalid PBKDF2 iteration count");
    }
    rec.salt = std::move(salt_res.value());
    rec.hash = std::move(hash_res.value());
    loaded.emplace(rec.username, std::move(rec));
  }
  users_ = std::move(loaded);
  return Status::Ok();
}

Status AuthManager::PersistLocked() const {
  if (store_path_.has_parent_path()) {
    std::error_code ec;
    std::filesystem::create_directories(store_path_.parent_path(), ec);
  }
  std::filesystem::path tmp = store_path_;
  tmp += ".tmp";

  std::ostringstream oss;
  oss << "# RelTran-DB credential store v1\n";
  for (const auto& [_, rec] : users_) {
    oss << rec.username << ':' << RoleToString(rec.role) << ':' << rec.iterations << ':'
        << HexEncode(rec.salt) << ':' << HexEncode(rec.hash) << '\n';
  }
  const std::string body = oss.str();

  const int fd = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) {
    return Status::Err(ErrorCode::kIoError, "failed to create temporary credential file");
  }
  (void)::fchmod(fd, 0600);
  std::size_t off = 0;
  while (off < body.size()) {
    const ssize_t n = ::write(fd, body.data() + off, body.size() - off);
    if (n < 0) {
      ::close(fd);
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      return Status::Err(ErrorCode::kIoError, "failed writing credential file");
    }
    off += static_cast<std::size_t>(n);
  }
  (void)::fsync(fd);
  ::close(fd);

  std::error_code ec;
  std::filesystem::rename(tmp, store_path_, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return Status::Err(ErrorCode::kIoError, "failed renaming credential file");
  }
  (void)::chmod(store_path_.c_str(), 0600);
  return FileHandle::SyncParentDirectory(store_path_);
}

Result<UserRecord> AuthManager::MakeUserRecord(std::string_view username,
                                               std::string_view password,
                                               UserRole role) const {
  if (const Status us = ValidateUsername(username); !us.ok()) return us.error();
  if (const Status ps = ValidatePasswordPolicy(password); !ps.ok()) return ps.error();

  UserRecord rec;
  rec.username = std::string(username);
  rec.role = role;
  rec.iterations = config_.pbkdf2_iterations;
  rec.salt.resize(kSaltBytes);
  if (RAND_bytes(rec.salt.data(), static_cast<int>(rec.salt.size())) != 1) {
    return Result<UserRecord>::Err(ErrorCode::kInternalError, "CSPRNG salt generation failed");
  }
  rec.hash.resize(kHashBytes);
  if (PKCS5_PBKDF2_HMAC(password.data(),
                        static_cast<int>(password.size()),
                        rec.salt.data(),
                        static_cast<int>(rec.salt.size()),
                        static_cast<int>(rec.iterations),
                        EVP_sha256(),
                        static_cast<int>(rec.hash.size()),
                        rec.hash.data()) != 1) {
    return Result<UserRecord>::Err(ErrorCode::kInternalError, "PBKDF2-HMAC-SHA256 failed");
  }
  return rec;
}

bool AuthManager::VerifyPassword(const UserRecord& rec, std::string_view password) {
  if (rec.hash.empty() || rec.salt.empty()) return false;
  std::vector<std::uint8_t> derived(rec.hash.size());
  if (PKCS5_PBKDF2_HMAC(password.data(),
                        static_cast<int>(password.size()),
                        rec.salt.data(),
                        static_cast<int>(rec.salt.size()),
                        static_cast<int>(rec.iterations),
                        EVP_sha256(),
                        static_cast<int>(derived.size()),
                        derived.data()) != 1) {
    return false;
  }
  return CRYPTO_memcmp(derived.data(), rec.hash.data(), rec.hash.size()) == 0;
}

Status AuthManager::InitializeAdmin(std::string_view username, std::string_view password) {
  std::lock_guard<std::mutex> lk(mu_);
  if (!users_.empty()) {
    return Status::Err(ErrorCode::kAlreadyExists, "credential store already initialized");
  }
  auto rec_res = MakeUserRecord(username, password, UserRole::kAdmin);
  if (!rec_res.ok()) return Status(rec_res.error());
  users_.emplace(rec_res.value().username, std::move(rec_res.value()));
  return PersistLocked();
}

bool AuthManager::HasUsers() const {
  std::lock_guard<std::mutex> lk(mu_);
  return !users_.empty();
}

Status AuthManager::CreateUser(UserRole actor_role,
                               std::string_view username,
                               std::string_view password,
                               UserRole new_role) {
  if (actor_role != UserRole::kAdmin) {
    return Status::Err(ErrorCode::kInvalidArgument, "permission denied: admin role required");
  }
  std::lock_guard<std::mutex> lk(mu_);
  if (users_.contains(std::string(username))) {
    return Status::Err(ErrorCode::kAlreadyExists, "user already exists");
  }
  auto rec_res = MakeUserRecord(username, password, new_role);
  if (!rec_res.ok()) return Status(rec_res.error());
  users_.emplace(rec_res.value().username, std::move(rec_res.value()));
  return PersistLocked();
}

Status AuthManager::DropUser(UserRole actor_role, std::string_view username) {
  if (actor_role != UserRole::kAdmin) {
    return Status::Err(ErrorCode::kInvalidArgument, "permission denied: admin role required");
  }
  std::lock_guard<std::mutex> lk(mu_);
  auto it = users_.find(std::string(username));
  if (it == users_.end()) {
    return Status::Err(ErrorCode::kNotFound, "user not found");
  }
  if (it->second.role == UserRole::kAdmin) {
    std::size_t admin_count = 0;
    for (const auto& [_, u] : users_) {
      if (u.role == UserRole::kAdmin) ++admin_count;
    }
    if (admin_count <= 1U) {
      return Status::Err(ErrorCode::kInvalidArgument, "cannot drop the last admin user");
    }
  }
  users_.erase(it);
  return PersistLocked();
}

Status AuthManager::RotatePassword(UserRole actor_role,
                                   std::string_view actor_username,
                                   std::string_view target_username,
                                   std::string_view new_password) {
  if (actor_role != UserRole::kAdmin && actor_username != target_username) {
    return Status::Err(ErrorCode::kInvalidArgument,
                       "permission denied: cannot rotate another user's password");
  }
  std::lock_guard<std::mutex> lk(mu_);
  auto it = users_.find(std::string(target_username));
  if (it == users_.end()) {
    return Status::Err(ErrorCode::kNotFound, "user not found");
  }
  auto rec_res = MakeUserRecord(target_username, new_password, it->second.role);
  if (!rec_res.ok()) return Status(rec_res.error());
  it->second = std::move(rec_res.value());
  return PersistLocked();
}

Result<std::vector<std::pair<std::string, UserRole>>> AuthManager::ListUsers(
    UserRole actor_role) const {
  if (actor_role != UserRole::kAdmin) {
    return Result<std::vector<std::pair<std::string, UserRole>>>::Err(
        ErrorCode::kInvalidArgument, "permission denied: admin role required");
  }
  std::lock_guard<std::mutex> lk(mu_);
  std::vector<std::pair<std::string, UserRole>> out;
  out.reserve(users_.size());
  for (const auto& [name, rec] : users_) {
    out.emplace_back(name, rec.role);
  }
  return out;
}

Result<UserRole> AuthManager::Authenticate(std::string_view username,
                                           std::string_view password,
                                           std::string_view client_key) {
  std::lock_guard<std::mutex> lk(mu_);
  const auto now = std::chrono::steady_clock::now();
  const std::string tkey = std::string(client_key) + ":" + std::string(username);
  auto& ts = throttles_[tkey];
  if (ts.failures >= config_.max_failed_attempts && now < ts.locked_until) {
    ++failed_auth_count_;
    return Result<UserRole>::Err(ErrorCode::kResourceExhausted,
                                 "authentication temporarily throttled due to failed attempts");
  }
  if (now >= ts.locked_until && ts.failures >= config_.max_failed_attempts) {
    ts.failures = 0;
  }

  auto it = users_.find(std::string(username));
  if (it == users_.end() || !VerifyPassword(it->second, password)) {
    ++ts.failures;
    ++failed_auth_count_;
    if (ts.failures >= config_.max_failed_attempts) {
      ts.locked_until = now + config_.lockout_duration;
    }
    return Result<UserRole>::Err(ErrorCode::kInvalidArgument, "invalid username or password");
  }

  ts.failures = 0;
  ts.locked_until = {};
  return it->second.role;
}

std::uint64_t AuthManager::FailedAuthCount() const {
  std::lock_guard<std::mutex> lk(mu_);
  return failed_auth_count_;
}

Status AuthorizeBoundStatement(UserRole role, const sql::BoundStatement& stmt) {
  if (role == UserRole::kAdmin) {
    return Status::Ok();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, sql::BoundSelect> ||
                      std::is_same_v<T, sql::BoundBegin> ||
                      std::is_same_v<T, sql::BoundCommit> ||
                      std::is_same_v<T, sql::BoundRollback>) {
          return Status::Ok();
        } else if constexpr (std::is_same_v<T, sql::BoundExplain>) {
          if (node.inner == nullptr) {
            return Status::Err(ErrorCode::kInvalidArgument, "invalid EXPLAIN inner statement");
          }
          return AuthorizeBoundStatement(role, *node.inner);
        } else if constexpr (std::is_same_v<T, sql::BoundInsert> ||
                             std::is_same_v<T, sql::BoundUpdate> ||
                             std::is_same_v<T, sql::BoundDelete>) {
          if (role == UserRole::kReadWrite) {
            return Status::Ok();
          }
          return Status::Err(ErrorCode::kInvalidArgument,
                             "permission denied: read_only role cannot execute DML");
        } else {
          // BoundCreateTable, BoundDropTable, BoundCreateIndex, BoundDropIndex, BoundCheckpoint
          return Status::Err(ErrorCode::kInvalidArgument,
                             "permission denied: admin role required for DDL/admin operations");
        }
      },
      stmt.node);
}

}  // namespace reltran::auth
