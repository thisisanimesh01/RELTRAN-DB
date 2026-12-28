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
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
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

/// Independent SQL session sharing a Database instance and TransactionManager.
/// Preserves explicit transaction state across statements and aborts any active
/// transaction on destruction.
class Session {
 public:
  explicit Session(Database& db) noexcept : db_(&db) {}
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  [[nodiscard]] Result<ExecutionResult> Execute(std::string_view sql);
  [[nodiscard]] Result<std::vector<ExecutionResult>> ExecuteScript(std::string_view sql);

  [[nodiscard]] bool HasActiveTransaction() const noexcept { return active_txn_ != nullptr; }
  [[nodiscard]] std::shared_ptr<TransactionContext> ActiveTransaction() const noexcept {
    return active_txn_;
  }

 private:
  [[nodiscard]] Result<ExecutionResult> ExecuteBound(const BoundStatement& stmt);

  Database* db_;
  std::shared_ptr<TransactionContext> active_txn_;
};

/// Shared SQL database instance owning StorageEngine and TransactionManager.
/// Supports multiple concurrent Session objects with autocommit, explicit
/// BEGIN/COMMIT/ROLLBACK transactions, and serialized DDL guards.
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

  Status Flush();
  Status Close();

  [[nodiscard]] bool IsClosed() const noexcept {
    return closed_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool IsFailedClosed() const noexcept {
    return failed_closed_.load(std::memory_order_acquire);
  }
  [[nodiscard]] StorageEngine& Engine() noexcept { return *engine_; }
  [[nodiscard]] const StorageEngine& Engine() const noexcept { return *engine_; }
  [[nodiscard]] TransactionManager& TxnManager() noexcept { return *txn_mgr_; }
  [[nodiscard]] const TransactionManager& TxnManager() const noexcept { return *txn_mgr_; }
  [[nodiscard]] VersionStore& Versions() noexcept { return *version_store_; }
  [[nodiscard]] const VersionStore& Versions() const noexcept { return *version_store_; }
  [[nodiscard]] LockManager& Locks() noexcept { return *lock_mgr_; }
  [[nodiscard]] const LockManager& Locks() const noexcept { return *lock_mgr_; }

  Status CommitTransaction(const std::shared_ptr<TransactionContext>& txn);
  Status AbortTransaction(const std::shared_ptr<TransactionContext>& txn,
                          std::string_view reason = {});

  std::size_t ReclaimObsoleteVersions();
  [[nodiscard]] DatabaseStats GetStats() const;

 private:
  friend class Session;

  explicit Database(std::unique_ptr<StorageEngine> engine);

  [[nodiscard]] bool CanUseCurrentIndexes(const BoundSelect& sel,
                                          const TransactionContext* txn) const;
  [[nodiscard]] Result<ExecutionResult> ExecuteStatementInTxn(
      const BoundStatement& stmt, const std::shared_ptr<TransactionContext>& txn);

  std::unique_ptr<StorageEngine> engine_;
  std::unique_ptr<TransactionManager> txn_mgr_;
  std::unique_ptr<VersionStore> version_store_;
  std::unique_ptr<LockManager> lock_mgr_;
  std::unique_ptr<Session> default_session_;
  mutable std::shared_mutex ddl_mutex_;
  std::atomic<bool> closed_{false};
  std::atomic<bool> failed_closed_{false};
};

}  // namespace reltran::sql
