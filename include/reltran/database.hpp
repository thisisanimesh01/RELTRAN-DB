#pragma once

#include "reltran/config.hpp"
#include "reltran/error.hpp"
#include "reltran/lock_manager.hpp"
#include "reltran/schema.hpp"
#include "reltran/sql_binder.hpp"
#include "reltran/storage_engine.hpp"
#include "reltran/transaction_manager.hpp"
#include "reltran/version_store.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace reltran::sql {

class Database;

struct ExecutionResult {
  std::vector<std::string> column_names;
  std::vector<std::vector<Value>> rows;
  std::size_t affected_rows{0};
  std::string message;
  std::string explain_text;
};

struct DatabaseStats {
  std::size_t active_transactions{0};
  std::uint64_t committed_transactions{0};
  std::uint64_t aborted_transactions{0};
  std::uint64_t write_conflicts{0};
  std::uint64_t detected_deadlocks{0};
  std::uint64_t lock_wait_counts{0};
  std::size_t current_version_count{0};
  std::uint64_t reclaimed_version_count{0};
  Timestamp oldest_active_snapshot{kInvalidTimestamp};
};

namespace detail {
struct DatabaseImpl;
}  // namespace detail

/// Independent SQL session sharing a Database instance via weak lifetime tracking.
/// Preserves explicit transaction state across statements and aborts any active
/// transaction on destruction if the Database is still open.
class Session {
 public:
  explicit Session(std::weak_ptr<detail::DatabaseImpl> impl) noexcept
      : impl_(std::move(impl)) {}
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  [[nodiscard]] Result<ExecutionResult> Execute(std::string_view sql);
  [[nodiscard]] Result<std::vector<ExecutionResult>> ExecuteScript(std::string_view sql);
  [[nodiscard]] Result<std::vector<ExecutionResult>> ExecuteScriptAuthorized(
      std::string_view sql,
      const std::function<Status(const BoundStatement&)>& authorizer);

  struct PreparedInfo {
    std::uint64_t statement_id{0};
    std::size_t param_count{0};
  };

  [[nodiscard]] Result<PreparedInfo> Prepare(std::string_view sql);
  [[nodiscard]] Result<ExecutionResult> ExecutePrepared(
      std::uint64_t statement_id,
      std::span<const Value> params,
      const std::function<Status(const BoundStatement&)>& authorizer = {});
  Status ClosePrepared(std::uint64_t statement_id);

  [[nodiscard]] bool HasActiveTransaction() const noexcept { return active_txn_ != nullptr; }
  [[nodiscard]] std::shared_ptr<TransactionContext> ActiveTransaction() const noexcept {
    return active_txn_;
  }

 private:
  struct PreparedEntry {
    std::unique_ptr<Statement> ast;
    std::unique_ptr<BoundStatement> bound_template;
    std::uint64_t schema_version{0};
    std::size_t param_count{0};
  };

  [[nodiscard]] Result<ExecutionResult> ExecuteBound(const BoundStatement& stmt,
                                                     detail::DatabaseImpl& db);

  std::weak_ptr<detail::DatabaseImpl> impl_;
  std::shared_ptr<TransactionContext> active_txn_;
  std::unordered_map<std::uint64_t, PreparedEntry> prepared_stmts_;
  std::uint64_t next_prepared_id_{1};
};

/// Shared SQL database instance owning StorageEngine, TransactionManager,
/// VersionStore, and LockManager. Supports multiple concurrent Session objects.
class Database {
 public:
  [[nodiscard]] static Result<std::unique_ptr<Database>> Create(
      const std::filesystem::path& db_path,
      std::uint32_t page_size = kDefaultPageSize,
      std::size_t buffer_pool_pages = 1024);

  [[nodiscard]] static Result<std::unique_ptr<Database>> Open(
      const std::filesystem::path& db_path,
      std::size_t buffer_pool_pages = 1024);

  ~Database();

  [[nodiscard]] std::unique_ptr<Session> CreateSession();

  [[nodiscard]] Result<ExecutionResult> Execute(std::string_view sql);
  [[nodiscard]] Result<std::vector<ExecutionResult>> ExecuteScript(std::string_view sql);
  [[nodiscard]] Result<std::vector<ExecutionResult>> ExecuteScriptAuthorized(
      std::string_view sql,
      const std::function<Status(const BoundStatement&)>& authorizer);

  struct PreparedInfo {
    std::uint64_t statement_id{0};
    std::size_t param_count{0};
  };

  [[nodiscard]] Result<PreparedInfo> Prepare(std::string_view sql);
  [[nodiscard]] Result<ExecutionResult> ExecutePrepared(
      std::uint64_t statement_id,
      std::span<const Value> params,
      const std::function<Status(const BoundStatement&)>& authorizer = {});
  Status ClosePrepared(std::uint64_t statement_id);

  Status Flush();
  Status Checkpoint();
  void SetAutoCheckpointThreshold(std::size_t wal_bytes) noexcept;
  Status Backup(const std::filesystem::path& backup_dir);
  static Status Restore(const std::filesystem::path& backup_dir,
                        const std::filesystem::path& dest_db_path);
  Status Close();

  [[nodiscard]] bool IsClosed() const noexcept;
  [[nodiscard]] bool IsFailedClosed() const noexcept;
  [[nodiscard]] StorageEngine& Engine() noexcept;
  [[nodiscard]] const StorageEngine& Engine() const noexcept;
  [[nodiscard]] TransactionManager& TxnManager() noexcept;
  [[nodiscard]] const TransactionManager& TxnManager() const noexcept;
  [[nodiscard]] VersionStore& Versions() noexcept;
  [[nodiscard]] const VersionStore& Versions() const noexcept;
  [[nodiscard]] LockManager& Locks() noexcept;
  [[nodiscard]] const LockManager& Locks() const noexcept;

  Status CommitTransaction(const std::shared_ptr<TransactionContext>& txn);
  Status AbortTransaction(const std::shared_ptr<TransactionContext>& txn,
                          std::string_view reason = {});

  std::size_t ReclaimObsoleteVersions();
  [[nodiscard]] DatabaseStats GetStats() const;

 private:
  explicit Database(std::unique_ptr<StorageEngine> engine);

  std::shared_ptr<detail::DatabaseImpl> impl_;
  std::unique_ptr<Session> default_session_;
};

}  // namespace reltran::sql
