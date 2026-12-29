#include "reltran/database.hpp"

#include "reltran/backup.hpp"
#include "reltran/query_executor.hpp"
#include "reltran/query_operators_ext.hpp"
#include "reltran/query_planner.hpp"
#include "reltran/sql_parser.hpp"

#include <chrono>
#include <mutex>
#include <unordered_set>

namespace reltran::sql {

namespace detail {
struct DatabaseImpl {
  explicit DatabaseImpl(std::unique_ptr<StorageEngine> eng)
      : engine(std::move(eng)),
        txn_mgr(std::make_unique<TransactionManager>()),
        version_store(std::make_unique<VersionStore>()),
        lock_mgr(std::make_unique<LockManager>()) {}

  Status CommitTransaction(const std::shared_ptr<TransactionContext>& txn);
  Status AbortTransaction(const std::shared_ptr<TransactionContext>& txn,
                          std::string_view reason = {});
  Status Checkpoint();
  Status Backup(const std::filesystem::path& backup_dir);
  void MaybeAutoCheckpoint();
  [[nodiscard]] bool CanUseCurrentIndexes(const BoundSelect& sel,
                                          const TransactionContext* txn) const;
  std::size_t ReclaimObsoleteVersions();
  [[nodiscard]] DatabaseStats GetStats() const;
  [[nodiscard]] Result<ExecutionResult> ExecuteStatementInTxn(
      const BoundStatement& stmt, const std::shared_ptr<TransactionContext>& txn);

  std::unique_ptr<StorageEngine> engine;
  std::unique_ptr<TransactionManager> txn_mgr;
  std::unique_ptr<VersionStore> version_store;
  std::unique_ptr<LockManager> lock_mgr;
  mutable std::shared_mutex ddl_mutex;
  mutable std::shared_mutex index_read_mutex;
  std::atomic<bool> closed{false};
  std::atomic<bool> failed_closed{false};
  std::atomic<std::uint64_t> ddl_wal_seq{1};
  std::atomic<std::size_t> auto_checkpoint_bytes{4ULL * 1024ULL * 1024ULL};
};
}  // namespace detail

namespace {
bool IsDdlStatement(const BoundStatement& stmt) noexcept {
  return std::holds_alternative<BoundCreateTable>(stmt.node) ||
         std::holds_alternative<BoundDropTable>(stmt.node) ||
         std::holds_alternative<BoundCreateIndex>(stmt.node) ||
         std::holds_alternative<BoundDropIndex>(stmt.node);
}
}  // namespace

Session::~Session() {
  if (active_txn_ != nullptr) {
    if (auto db = impl_.lock()) {
      if (!db->closed.load(std::memory_order_acquire)) {
        (void)db->AbortTransaction(active_txn_, "session destroyed");
      }
    }
  }
  active_txn_.reset();
}

Result<ExecutionResult> Session::Execute(std::string_view sql) {
  auto db = impl_.lock();
  if (!db || db->closed.load(std::memory_order_acquire)) {
    return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }
  if (db->failed_closed.load(std::memory_order_acquire)) {
    return Result<ExecutionResult>::Err(
        ErrorCode::kIoError,
        "Database is in fail-closed state after an unrecoverable storage error");
  }
  auto ast_res = ParseStatement(sql);
  if (!ast_res.ok()) return ast_res.error();
  auto bound_res = BindStatement(*ast_res.value(), db->engine->GetCatalog());
  if (!bound_res.ok()) return bound_res.error();
  return ExecuteBound(*bound_res.value(), *db);
}

Result<std::vector<ExecutionResult>> Session::ExecuteScript(std::string_view sql) {
  return ExecuteScriptAuthorized(sql, {});
}

Result<std::vector<ExecutionResult>> Session::ExecuteScriptAuthorized(
    std::string_view sql,
    const std::function<Status(const BoundStatement&)>& authorizer) {
  auto db = impl_.lock();
  if (!db || db->closed.load(std::memory_order_acquire)) {
    return Result<std::vector<ExecutionResult>>::Err(ErrorCode::kInvalidArgument,
                                                     "Database is closed");
  }
  if (db->failed_closed.load(std::memory_order_acquire)) {
    return Result<std::vector<ExecutionResult>>::Err(
        ErrorCode::kIoError,
        "Database is in fail-closed state after an unrecoverable storage error");
  }
  auto stmts_res = ParseStatements(sql);
  if (!stmts_res.ok()) return stmts_res.error();
  std::vector<ExecutionResult> results;
  results.reserve(stmts_res.value().size());
  for (const auto& stmt : stmts_res.value()) {
    auto bound_res = BindStatement(*stmt, db->engine->GetCatalog());
    if (!bound_res.ok()) return bound_res.error();
    if (authorizer) {
      if (const Status auth_s = authorizer(*bound_res.value()); !auth_s.ok()) {
        return auth_s.error();
      }
    }
    auto exec_res = ExecuteBound(*bound_res.value(), *db);
    if (!exec_res.ok()) return exec_res.error();
    results.push_back(std::move(exec_res.value()));
  }
  return results;
}

Result<Session::PreparedInfo> Session::Prepare(std::string_view sql) {
  constexpr std::size_t kMaxPreparedStatements = 64U;
  auto db = impl_.lock();
  if (!db || db->closed.load(std::memory_order_acquire)) {
    return Result<PreparedInfo>::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }
  if (db->failed_closed.load(std::memory_order_acquire)) {
    return Result<PreparedInfo>::Err(
        ErrorCode::kIoError,
        "Database is in fail-closed state after an unrecoverable storage error");
  }
  if (prepared_stmts_.size() >= kMaxPreparedStatements) {
    return Result<PreparedInfo>::Err(ErrorCode::kResourceExhausted,
                                     "session prepared statement cache limit reached");
  }

  auto ast_res = ParseStatement(sql);
  if (!ast_res.ok()) return ast_res.error();
  const std::uint64_t sver = db->engine->GetCatalog().SchemaVersion();
  auto bound_res = BindStatement(*ast_res.value(), db->engine->GetCatalog());
  if (!bound_res.ok()) return bound_res.error();

  const std::uint64_t id = next_prepared_id_++;
  const std::size_t pcnt = ast_res.value()->param_count;
  PreparedEntry entry;
  entry.ast = std::move(ast_res.value());
  entry.bound_template = std::move(bound_res.value());
  entry.schema_version = sver;
  entry.param_count = pcnt;
  prepared_stmts_.emplace(id, std::move(entry));
  return PreparedInfo{id, pcnt};
}

Result<ExecutionResult> Session::ExecutePrepared(
    std::uint64_t statement_id,
    std::span<const Value> params,
    const std::function<Status(const BoundStatement&)>& authorizer) {
  auto db = impl_.lock();
  if (!db || db->closed.load(std::memory_order_acquire)) {
    return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }
  if (db->failed_closed.load(std::memory_order_acquire)) {
    return Result<ExecutionResult>::Err(
        ErrorCode::kIoError,
        "Database is in fail-closed state after an unrecoverable storage error");
  }

  auto it = prepared_stmts_.find(statement_id);
  if (it == prepared_stmts_.end()) {
    return Result<ExecutionResult>::Err(ErrorCode::kNotFound, "prepared statement not found");
  }

  // Rebind automatically if schema changed since Prepare().
  const std::uint64_t cur_sver = db->engine->GetCatalog().SchemaVersion();
  if (it->second.schema_version != cur_sver) {
    auto rebound = BindStatement(*it->second.ast, db->engine->GetCatalog());
    if (!rebound.ok()) return rebound.error();
    it->second.bound_template = std::move(rebound.value());
    it->second.schema_version = cur_sver;
  }

  auto bound_params_res = BindPreparedParams(*it->second.bound_template, params);
  if (!bound_params_res.ok()) return bound_params_res.error();

  if (authorizer) {
    if (const Status auth_s = authorizer(*bound_params_res.value()); !auth_s.ok()) {
      return auth_s.error();
    }
  }
  return ExecuteBound(*bound_params_res.value(), *db);
}

Status Session::ClosePrepared(std::uint64_t statement_id) {
  if (prepared_stmts_.erase(statement_id) == 0U) {
    return Status::Err(ErrorCode::kNotFound, "prepared statement not found");
  }
  return Status::Ok();
}

Result<ExecutionResult> Session::ExecuteBound(const BoundStatement& stmt,
                                              detail::DatabaseImpl& db) {
  if (db.closed.load(std::memory_order_acquire)) {
    return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }

  if (std::holds_alternative<BoundCheckpoint>(stmt.node)) {
    if (active_txn_ != nullptr) {
      return Result<ExecutionResult>::Err(
          ErrorCode::kInvalidArgument,
          "CHECKPOINT cannot be executed inside an active transaction");
    }
    if (const Status cs = db.Checkpoint(); !cs.ok()) {
      return cs.error();
    }
    return ExecutionResult{{}, {}, 0, "Checkpoint completed", {}};
  }

  if (std::holds_alternative<BoundBegin>(stmt.node)) {
    if (active_txn_ != nullptr) {
      return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument,
                                          "Nested transactions are not supported");
    }
    auto txn_res = db.txn_mgr->BeginTransaction(true);
    if (!txn_res.ok()) return txn_res.error();
    active_txn_ = std::move(txn_res.value());
    return ExecutionResult{{}, {}, 0, "Transaction started", {}};
  }

  if (std::holds_alternative<BoundCommit>(stmt.node)) {
    if (active_txn_ == nullptr) {
      return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument,
                                          "No active transaction to commit");
    }
    auto txn = std::move(active_txn_);
    const Status s = db.CommitTransaction(txn);
    if (!s.ok()) {
      (void)db.AbortTransaction(txn, s.error().message());
      return s.error();
    }
    db.MaybeAutoCheckpoint();
    return ExecutionResult{{}, {}, 0, "Transaction committed", {}};
  }

  if (std::holds_alternative<BoundRollback>(stmt.node)) {
    if (active_txn_ == nullptr) {
      return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument,
                                          "No active transaction to rollback");
    }
    auto txn = std::move(active_txn_);
    const Status s = db.AbortTransaction(txn, "explicit rollback");
    if (!s.ok()) return s.error();
    return ExecutionResult{{}, {}, 0, "Transaction rolled back", {}};
  }

  if (IsDdlStatement(stmt)) {
    if (active_txn_ != nullptr) {
      return Result<ExecutionResult>::Err(
          ErrorCode::kInvalidArgument,
          "Transactional DDL is not supported inside an explicit transaction");
    }
    std::unique_lock<std::shared_mutex> ddl_lock(db.ddl_mutex);
    if (db.closed.load(std::memory_order_acquire)) {
      return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument, "Database is closed");
    }
    if (db.failed_closed.load(std::memory_order_acquire)) {
      return Result<ExecutionResult>::Err(
          ErrorCode::kIoError,
          "Database is in fail-closed mode; reopen to recover");
    }
    if (db.txn_mgr->ActiveTransactionCount() > 0) {
      return Result<ExecutionResult>::Err(
          ErrorCode::kResourceExhausted,
          "Cannot execute DDL while other transactions are active");
    }
    WalManager* wal = db.engine->Wal();
    const TxnId ddl_txn_id(0x8000000000000000ULL |
                           db.ddl_wal_seq.fetch_add(1, std::memory_order_relaxed));
    if (wal != nullptr) {
      if (const Status bs = wal->BeginWalTxn(ddl_txn_id); !bs.ok()) {
        return bs.error();
      }
    }
    auto ddl_res = db.ExecuteStatementInTxn(stmt, nullptr);
    if (!ddl_res.ok()) {
      const bool had_mutations = (wal != nullptr && wal->HasActiveTxnMutations());
      if (wal != nullptr && wal->HasActiveWalTxn()) {
        (void)wal->AbortWalTxn(ddl_txn_id);
      }
      if (had_mutations) {
        db.failed_closed.store(true, std::memory_order_release);
      }
      return ddl_res.error();
    }
    if (wal != nullptr) {
      const auto clsn = wal->CommitWalTxn(ddl_txn_id);
      if (!clsn.ok()) {
        db.failed_closed.store(true, std::memory_order_release);
        return clsn.error();
      }
    }
    return ddl_res;
  }

  std::shared_lock<std::shared_mutex> ddl_lock(db.ddl_mutex);
  if (db.closed.load(std::memory_order_acquire)) {
    return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }
  if (db.failed_closed.load(std::memory_order_acquire)) {
    return Result<ExecutionResult>::Err(
        ErrorCode::kIoError,
        "Database is in fail-closed mode; reopen to recover");
  }
  if (active_txn_ != nullptr) {
    {
      std::lock_guard<std::mutex> tlock(active_txn_->mutex);
      if (active_txn_->state == TxnState::kAborted) {
        return Result<ExecutionResult>::Err(
            ErrorCode::kInvalidArgument,
            "Current transaction is aborted; issue ROLLBACK");
      }
    }
    auto res = db.ExecuteStatementInTxn(stmt, active_txn_);
    if (!res.ok()) {
      (void)db.AbortTransaction(active_txn_, res.error().message());
    }
    return res;
  }

  // Autocommit mode: wrap single statement in an implicit transaction.
  auto txn_res = db.txn_mgr->BeginTransaction(false);
  if (!txn_res.ok()) return txn_res.error();
  auto txn = std::move(txn_res.value());
  auto res = db.ExecuteStatementInTxn(stmt, txn);
  if (!res.ok()) {
    (void)db.AbortTransaction(txn, res.error().message());
    return res.error();
  }
  if (const Status cs = db.CommitTransaction(txn); !cs.ok()) {
    (void)db.AbortTransaction(txn, cs.error().message());
    return cs.error();
  }
  ddl_lock.unlock();
  db.MaybeAutoCheckpoint();
  return res;
}

Status detail::DatabaseImpl::CommitTransaction(const std::shared_ptr<TransactionContext>& txn) {
  if (failed_closed.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kIoError,
                       "Database is in fail-closed mode; reopen to recover");
  }
  if (txn != nullptr && !version_store->HasAnyUncommittedWrites(txn->id)) {
    const Status rs = txn_mgr->CommitReadOnly(txn);
    if (rs.ok()) {
      lock_mgr->ReleaseAll(txn->id);
      if (txn->id.value() % 64 == 0) {
        (void)ReclaimObsoleteVersions();
      }
    }
    return rs;
  }
  std::unique_lock<std::shared_mutex> idx_lk(index_read_mutex);
  WalManager* wal = engine->Wal();
  bool wal_committed = false;
  bool had_physical_mutations = false;
  const Status s = txn_mgr->CommitWithPublisher(txn, [&](Timestamp cts) -> Status {
    if (wal != nullptr) {
      if (!wal->IsHealthy()) {
        return Status::Err(ErrorCode::kIoError, "WAL writer is unavailable");
      }
      if (const Status bs = wal->BeginWalTxn(txn->id); !bs.ok()) {
        return bs;
      }
    }
    const Status vs = version_store->CommitTxn(txn->id, cts, *engine);
    if (!vs.ok()) {
      if (wal != nullptr) {
        had_physical_mutations = wal->HasActiveTxnMutations();
        if (wal->HasActiveWalTxn()) {
          (void)wal->AbortWalTxn(txn->id);
        }
      }
      return vs;
    }
    if (wal != nullptr) {
      const auto clsn = wal->CommitWalTxn(txn->id);
      if (!clsn.ok()) {
        had_physical_mutations = true;
        return Status(clsn.error());
      }
      wal_committed = true;
    }
    return Status::Ok();
  });
  if (!s.ok()) {
    const ErrorCode c = s.error().code();
    if (wal_committed || had_physical_mutations || c == ErrorCode::kIoError ||
        c == ErrorCode::kCorruptedData || c == ErrorCode::kChecksumMismatch) {
      failed_closed.store(true, std::memory_order_release);
    }
  }
  if (s.ok() && txn != nullptr) {
    lock_mgr->ReleaseAll(txn->id);
    if (txn->commit_ts % 64 == 0) {
      (void)ReclaimObsoleteVersions();
    }
  }
  return s;
}

std::size_t detail::DatabaseImpl::ReclaimObsoleteVersions() {
  return version_store->ReclaimVersions(txn_mgr->OldestActiveSnapshot());
}

DatabaseStats detail::DatabaseImpl::GetStats() const {
  const auto tstats = txn_mgr->GetStats();
  const auto lstats = lock_mgr->GetStats();
  const auto vstats = version_store->GetStats();
  DatabaseStats out;
  out.active_transactions = tstats.active_txns;
  out.committed_transactions = tstats.committed_txns;
  out.aborted_transactions = tstats.aborted_txns;
  out.write_conflicts = vstats.write_conflicts;
  out.detected_deadlocks = lstats.deadlocks_detected;
  out.lock_wait_counts = lstats.lock_waits;
  out.current_version_count = vstats.current_versions;
  out.reclaimed_version_count = vstats.reclaimed_versions;
  out.oldest_active_snapshot = tstats.oldest_active_snapshot;
  return out;
}

Status detail::DatabaseImpl::Checkpoint() {
  std::unique_lock<std::shared_mutex> ddl_lock(ddl_mutex);
  std::unique_lock<std::shared_mutex> idx_lk(index_read_mutex);
  if (closed.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }
  if (failed_closed.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kIoError,
                       "Database is in fail-closed mode; reopen to recover");
  }
  WalManager* wal = engine->Wal();
  if (wal != nullptr) {
    if (const Status fs = wal->CheckFault(WalManager::FaultPoint::kBeforeCheckpointSync);
        !fs.ok()) {
      return fs;
    }
  }
  if (const Status fs = engine->Flush(); !fs.ok()) {
    return fs;
  }
  if (const Status ds = engine->PageMgr().Disk().Sync(); !ds.ok()) {
    return ds;
  }
  if (wal != nullptr) {
    if (!wal->IsHealthy()) {
      failed_closed.store(true, std::memory_order_release);
      return Status::Err(ErrorCode::kIoError, "WAL writer is unavailable");
    }
    const auto ckpt_res = wal->CheckpointAndRotate(engine->PageMgr().Disk().NumPages());
    if (!ckpt_res.ok()) {
      if (!wal->IsHealthy()) {
        failed_closed.store(true, std::memory_order_release);
      }
      return Status(ckpt_res.error());
    }
  }
  return Status::Ok();
}

Status detail::DatabaseImpl::Backup(const std::filesystem::path& backup_dir) {
  std::unique_lock<std::shared_mutex> ddl_lock(ddl_mutex);
  std::unique_lock<std::shared_mutex> idx_lk(index_read_mutex);
  if (closed.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }
  if (failed_closed.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kIoError,
                       "Database is in fail-closed mode; reopen to recover");
  }
  if (const Status fs = engine->Flush(); !fs.ok()) {
    return fs;
  }
  if (const Status ds = engine->PageMgr().Disk().Sync(); !ds.ok()) {
    return ds;
  }
  WalManager* wal = engine->Wal();
  Lsn ckpt_lsn(0);
  if (wal != nullptr) {
    const auto ckpt_res = wal->CheckpointAndRotate(engine->PageMgr().Disk().NumPages());
    if (!ckpt_res.ok()) {
      return Status(ckpt_res.error());
    }
    ckpt_lsn = ckpt_res.value();
  }
  const DiskManager& disk = engine->PageMgr().Disk();
  const std::filesystem::path wal_path =
      wal != nullptr ? wal->Path() : std::filesystem::path(disk.DbPath().string() + ".wal");
  return BackupManager::CreateBackup(disk.DbPath(),
                                     wal_path,
                                     disk.DbIdentity(),
                                     disk.PageSize(),
                                     disk.NumPages(),
                                     ckpt_lsn,
                                     backup_dir);
}

void detail::DatabaseImpl::MaybeAutoCheckpoint() {
  const std::size_t threshold = auto_checkpoint_bytes.load(std::memory_order_acquire);
  if (threshold == 0 || closed.load(std::memory_order_acquire) ||
      failed_closed.load(std::memory_order_acquire)) {
    return;
  }
  WalManager* wal = engine->Wal();
  if (wal != nullptr && wal->FileSizeBytes() >= threshold) {
    (void)Checkpoint();
  }
}

Status detail::DatabaseImpl::AbortTransaction(const std::shared_ptr<TransactionContext>& txn,
                                              std::string_view reason) {
  if (txn != nullptr) {
    version_store->AbortTxn(txn->id);
    lock_mgr->ReleaseAll(txn->id);
  }
  return txn_mgr->Abort(txn, reason);
}

bool detail::DatabaseImpl::CanUseCurrentIndexes(const BoundSelect& sel,
                                                const TransactionContext* txn) const {
  if (txn == nullptr) return true;
  if (txn->snapshot_ts < txn_mgr->LatestCommitTimestamp()) {
    return false;
  }
  for (const auto& t : sel.tables) {
    if (version_store->HasUncommittedWrites(t.table.id, txn->id)) {
      return false;
    }
  }
  for (const auto& j : sel.joins) {
    if (version_store->HasUncommittedWrites(j.right.table.id, txn->id)) {
      return false;
    }
  }
  return true;
}

Database::Database(std::unique_ptr<StorageEngine> engine)
    : impl_(std::make_shared<detail::DatabaseImpl>(std::move(engine))),
      default_session_(std::make_unique<Session>(impl_)) {}

Database::~Database() {
  if (impl_ != nullptr && !impl_->closed.load(std::memory_order_acquire)) {
    (void)Close();
  }
}

std::unique_ptr<Session> Database::CreateSession() {
  return std::make_unique<Session>(impl_);
}

Result<std::unique_ptr<Database>> Database::Create(const std::filesystem::path& db_path,
                                                   std::uint32_t page_size,
                                                   std::size_t buffer_pool_pages) {
  auto eng = StorageEngine::Create(db_path, page_size, buffer_pool_pages);
  if (!eng.ok()) return eng.error();
  return std::unique_ptr<Database>(new Database(std::move(eng.value())));
}

Result<std::unique_ptr<Database>> Database::Open(const std::filesystem::path& db_path,
                                                 std::size_t buffer_pool_pages) {
  auto eng = StorageEngine::Open(db_path, buffer_pool_pages);
  if (!eng.ok()) return eng.error();
  return std::unique_ptr<Database>(new Database(std::move(eng.value())));
}

Result<ExecutionResult> Database::Execute(std::string_view sql) {
  return default_session_->Execute(sql);
}

Result<std::vector<ExecutionResult>> Database::ExecuteScript(std::string_view sql) {
  return default_session_->ExecuteScript(sql);
}

Result<Database::PreparedInfo> Database::Prepare(std::string_view sql) {
  auto res = default_session_->Prepare(sql);
  if (!res.ok()) return res.error();
  return PreparedInfo{res.value().statement_id, res.value().param_count};
}

Result<ExecutionResult> Database::ExecutePrepared(
    std::uint64_t statement_id,
    std::span<const Value> params,
    const std::function<Status(const BoundStatement&)>& authorizer) {
  return default_session_->ExecutePrepared(statement_id, params, authorizer);
}

Status Database::ClosePrepared(std::uint64_t statement_id) {
  return default_session_->ClosePrepared(statement_id);
}

bool Database::IsClosed() const noexcept {
  return impl_->closed.load(std::memory_order_acquire);
}
bool Database::IsFailedClosed() const noexcept {
  return impl_->failed_closed.load(std::memory_order_acquire);
}
StorageEngine& Database::Engine() noexcept { return *impl_->engine; }
const StorageEngine& Database::Engine() const noexcept { return *impl_->engine; }
TransactionManager& Database::TxnManager() noexcept { return *impl_->txn_mgr; }
const TransactionManager& Database::TxnManager() const noexcept { return *impl_->txn_mgr; }
VersionStore& Database::Versions() noexcept { return *impl_->version_store; }
const VersionStore& Database::Versions() const noexcept { return *impl_->version_store; }
LockManager& Database::Locks() noexcept { return *impl_->lock_mgr; }
const LockManager& Database::Locks() const noexcept { return *impl_->lock_mgr; }

Status Database::CommitTransaction(const std::shared_ptr<TransactionContext>& txn) {
  return impl_->CommitTransaction(txn);
}
Status Database::AbortTransaction(const std::shared_ptr<TransactionContext>& txn,
                                  std::string_view reason) {
  return impl_->AbortTransaction(txn, reason);
}
std::size_t Database::ReclaimObsoleteVersions() {
  return impl_->ReclaimObsoleteVersions();
}
DatabaseStats Database::GetStats() const { return impl_->GetStats(); }

Status Database::Flush() {
  if (impl_->closed.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kInvalidArgument, "Database is closed");
  }
  if (impl_->failed_closed.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kIoError,
                       "Database is in fail-closed mode; reopen to recover");
  }
  return impl_->engine->Flush();
}

Status Database::Checkpoint() { return impl_->Checkpoint(); }

void Database::SetAutoCheckpointThreshold(std::size_t wal_bytes) noexcept {
  impl_->auto_checkpoint_bytes.store(wal_bytes, std::memory_order_release);
}

Status Database::Backup(const std::filesystem::path& backup_dir) {
  return impl_->Backup(backup_dir);
}

Status Database::Restore(const std::filesystem::path& backup_dir,
                         const std::filesystem::path& dest_db_path) {
  return BackupManager::RestoreBackup(backup_dir, dest_db_path);
}

Status Database::Close() {
  if (impl_->closed.exchange(true, std::memory_order_acq_rel)) {
    return Status::Ok();
  }
  impl_->lock_mgr->CancelAll();
  std::unique_lock<std::shared_mutex> ddl_lock(impl_->ddl_mutex);
  (void)impl_->txn_mgr->AbortAllActive("database closing");
  if (impl_->failed_closed.load(std::memory_order_acquire)) {
    return impl_->engine->AbortClose();
  }
  return impl_->engine->Close();
}

Result<ExecutionResult> detail::DatabaseImpl::ExecuteStatementInTxn(
    const BoundStatement& stmt, const std::shared_ptr<TransactionContext>& txn) {
  auto* engine_ = engine.get();
  auto* version_store_ = version_store.get();
  auto* lock_mgr_ = lock_mgr.get();
  if (const auto* ct = std::get_if<BoundCreateTable>(&stmt.node)) {
    if (ct->if_not_exists && engine_->GetCatalog().GetTable(ct->table_name).ok()) {
      return ExecutionResult{{}, {}, 0, "Table already exists", {}};
    }
    auto tmeta = engine_->CreateTable(ct->table_name, ct->schema);
    if (!tmeta.ok()) return tmeta.error();

    if (ct->primary_key_column.has_value()) {
      const std::string idx_name = "__pk_" + ct->table_name + "_" + *ct->primary_key_column;
      auto imeta =
          engine_->CreateIndex(idx_name, ct->table_name, *ct->primary_key_column, true, true);
      if (!imeta.ok()) {
        (void)engine_->DropTable(ct->table_name);
        return imeta.error();
      }
    }
    for (const auto& ucol : ct->unique_columns) {
      const std::string idx_name = "__uq_" + ct->table_name + "_" + ucol;
      auto imeta = engine_->CreateIndex(idx_name, ct->table_name, ucol, true, false);
      if (!imeta.ok()) {
        (void)engine_->DropTable(ct->table_name);
        return imeta.error();
      }
    }
    return ExecutionResult{{}, {}, 0, "Table '" + ct->table_name + "' created", {}};
  }

  if (const auto* dt = std::get_if<BoundDropTable>(&stmt.node)) {
    const auto tmeta = engine_->GetCatalog().GetTable(dt->table_name);
    if (dt->if_exists && !tmeta.ok()) {
      return ExecutionResult{{}, {}, 0, "Table does not exist", {}};
    }
    if (!tmeta.ok()) return tmeta.error();
    const TableId dropped_id = tmeta.value().id;
    if (const Status s = engine_->DropTable(dt->table_name); !s.ok()) return s.error();
    version_store_->DropTableState(dropped_id);
    return ExecutionResult{{}, {}, 0, "Table '" + dt->table_name + "' dropped", {}};
  }

  if (const auto* ci = std::get_if<BoundCreateIndex>(&stmt.node)) {
    if (ci->if_not_exists && engine_->GetCatalog().GetIndex(ci->index_name).ok()) {
      return ExecutionResult{{}, {}, 0, "Index already exists", {}};
    }
    auto imeta =
        engine_->CreateIndex(ci->index_name, ci->table_name, ci->column_name, ci->unique, false);
    if (!imeta.ok()) return imeta.error();
    return ExecutionResult{{}, {}, 0, "Index '" + ci->index_name + "' created", {}};
  }

  if (const auto* di = std::get_if<BoundDropIndex>(&stmt.node)) {
    if (di->if_exists && !engine_->GetCatalog().GetIndex(di->index_name).ok()) {
      return ExecutionResult{{}, {}, 0, "Index does not exist", {}};
    }
    if (const Status s = engine_->DropIndex(di->index_name); !s.ok()) return s.error();
    return ExecutionResult{{}, {}, 0, "Index '" + di->index_name + "' dropped", {}};
  }

  if (const auto* ins = std::get_if<BoundInsert>(&stmt.node)) {
    if (const Status s =
            version_store_->EnsureTableLoaded(ins->table.id, ins->table.name, *engine_);
        !s.ok()) {
      return s.error();
    }
    const auto indexes = engine_->GetCatalog().ListIndexesForTable(ins->table.id);
    for (const auto& imeta : indexes) {
      const auto col_idx = ins->table.schema.FindColumn(imeta.column_name);
      if (!col_idx.has_value()) continue;

      std::unordered_set<std::int64_t> batch_keys;
      for (const auto& row : ins->rows) {
        const auto key = BTreeIndex::ExtractKey(row[*col_idx]);
        if (!key.ok()) return key.error();
        if (!batch_keys.insert(key.value()).second) {
          return Result<ExecutionResult>::Err(ErrorCode::kAlreadyExists,
                                              "duplicate key in INSERT batch");
        }
        if (const Status ls = lock_mgr_->AcquireLock(
                txn->id, LockResource::IndexKey(imeta.id, key.value()), LockMode::kExclusive);
            !ls.ok()) {
          return ls.error();
        }
      }
    }

    const auto visible_rows =
        version_store_->ScanVisible(ins->table.id, txn->id, txn->snapshot_ts);
    for (const auto& imeta : indexes) {
      const auto col_idx = ins->table.schema.FindColumn(imeta.column_name);
      if (!col_idx.has_value()) continue;

      std::unordered_set<std::int64_t> existing_keys;
      for (const auto& [_, vrow] : visible_rows) {
        const auto ek = BTreeIndex::ExtractKey(vrow[*col_idx]);
        if (ek.ok()) {
          existing_keys.insert(ek.value());
        }
      }
      for (const auto& row : ins->rows) {
        const auto key = BTreeIndex::ExtractKey(row[*col_idx]);
        if (!key.ok()) return key.error();
        if (existing_keys.contains(key.value())) {
          return Result<ExecutionResult>::Err(ErrorCode::kAlreadyExists,
                                              "duplicate key violates unique constraint");
        }
      }
    }

    for (const auto& row : ins->rows) {
      auto rid = version_store_->StageInsert(ins->table.id, txn->id, row);
      if (!rid.ok()) return rid.error();
    }
    return ExecutionResult{{},
                           {},
                           ins->rows.size(),
                           std::to_string(ins->rows.size()) + " row(s) inserted",
                           {}};
  }

  if (const auto* upd = std::get_if<BoundUpdate>(&stmt.node)) {
    if (const Status s =
            version_store_->EnsureTableLoaded(upd->table.id, upd->table.name, *engine_);
        !s.ok()) {
      return s.error();
    }
    const auto visible_rows =
        version_store_->ScanVisible(upd->table.id, txn->id, txn->snapshot_ts);

    struct PendingUpdate {
      RowId row_id;
      std::vector<Value> new_row;
    };
    std::vector<PendingUpdate> updates;
    for (const auto& [row_id, row] : visible_rows) {
      if (upd->where != nullptr) {
        auto pred = EvalBoundPredicate(*upd->where, row);
        if (!pred.ok()) return pred.error();
        if (!IsTrue(pred.value())) continue;
      }
      std::vector<Value> updated = row;
      for (const auto& a : upd->assignments) {
        auto val = EvalBoundExpr(*a.value, row);
        if (!val.ok()) return val.error();
        auto casted = CastValue(val.value(), a.column_type);
        if (!casted.ok()) return casted.error();
        if (casted.value().IsNull() && !a.nullable) {
          return Result<ExecutionResult>::Err(
              ErrorCode::kInvalidArgument,
              "NULL value for NOT NULL column '" + a.column_name + "'");
        }
        updated[a.column_index] = std::move(casted.value());
      }
      updates.push_back(PendingUpdate{row_id, std::move(updated)});
    }

    const auto indexes = engine_->GetCatalog().ListIndexesForTable(upd->table.id);
    for (const auto& u : updates) {
      if (const Status ls = lock_mgr_->AcquireLock(
              txn->id, LockResource::Row(upd->table.id, u.row_id), LockMode::kExclusive);
          !ls.ok()) {
        return ls.error();
      }
      for (const auto& imeta : indexes) {
        const auto col_idx = upd->table.schema.FindColumn(imeta.column_name);
        if (!col_idx.has_value()) continue;
        const auto key = BTreeIndex::ExtractKey(u.new_row[*col_idx]);
        if (key.ok()) {
          if (const Status ks = lock_mgr_->AcquireLock(
                  txn->id, LockResource::IndexKey(imeta.id, key.value()), LockMode::kExclusive);
              !ks.ok()) {
            return ks.error();
          }
        }
      }
      if (const Status s = version_store_->StageUpdate(upd->table.id, u.row_id, *txn, u.new_row);
          !s.ok()) {
        return s.error();
      }
    }
    return ExecutionResult{
        {}, {}, updates.size(), std::to_string(updates.size()) + " row(s) updated", {}};
  }

  if (const auto* del = std::get_if<BoundDelete>(&stmt.node)) {
    if (const Status s =
            version_store_->EnsureTableLoaded(del->table.id, del->table.name, *engine_);
        !s.ok()) {
      return s.error();
    }
    const auto visible_rows =
        version_store_->ScanVisible(del->table.id, txn->id, txn->snapshot_ts);

    std::vector<RowId> to_delete;
    for (const auto& [row_id, row] : visible_rows) {
      if (del->where != nullptr) {
        auto pred = EvalBoundPredicate(*del->where, row);
        if (!pred.ok()) return pred.error();
        if (!IsTrue(pred.value())) continue;
      }
      to_delete.push_back(row_id);
    }

    for (const RowId row_id : to_delete) {
      if (const Status ls = lock_mgr_->AcquireLock(
              txn->id, LockResource::Row(del->table.id, row_id), LockMode::kExclusive);
          !ls.ok()) {
        return ls.error();
      }
      if (const Status s = version_store_->StageDelete(del->table.id, row_id, *txn); !s.ok()) {
        return s.error();
      }
    }
    return ExecutionResult{
        {}, {}, to_delete.size(), std::to_string(to_delete.size()) + " row(s) deleted", {}};
  }

  if (const auto* sel = std::get_if<BoundSelect>(&stmt.node)) {
    std::shared_lock<std::shared_mutex> idx_lk(index_read_mutex, std::defer_lock);
    bool allow_idx = CanUseCurrentIndexes(*sel, txn.get());
    if (allow_idx) {
      idx_lk.lock();
      allow_idx = CanUseCurrentIndexes(*sel, txn.get());
      if (!allow_idx) {
        idx_lk.unlock();
      }
    }
    auto plan_res = BuildQueryPlan(*sel, *engine_, true, allow_idx);
    if (!plan_res.ok()) return plan_res.error();

    ExecutionContext ctx{*engine_, QueryLimits{}, false, version_store_, txn.get()};
    auto op_res = BuildPhysicalOperators(plan_res.value().physical_root, ctx);
    if (!op_res.ok()) return op_res.error();

    OperatorPtr root = std::move(op_res.value());
    if (const Status s = root->Init(); !s.ok()) {
      root->Close();
      return s.error();
    }
    std::vector<std::vector<Value>> rows;
    while (true) {
      auto next_res = root->Next();
      if (!next_res.ok()) {
        root->Close();
        return next_res.error();
      }
      if (!next_res.value().has_value()) {
        break;
      }
      rows.push_back(std::move(next_res.value()->values));
    }
    root->Close();
    return ExecutionResult{
        std::move(plan_res.value().output_column_names), std::move(rows), 0, {}, {}};
  }

  if (const auto* exp = std::get_if<BoundExplain>(&stmt.node)) {
    const auto* inner_sel = std::get_if<BoundSelect>(&exp->inner->node);
    if (inner_sel == nullptr) {
      return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument,
                                          "EXPLAIN currently supports SELECT statements only");
    }
    std::shared_lock<std::shared_mutex> idx_lk(index_read_mutex, std::defer_lock);
    bool allow_idx = CanUseCurrentIndexes(*inner_sel, txn.get());
    if (allow_idx) {
      idx_lk.lock();
      allow_idx = CanUseCurrentIndexes(*inner_sel, txn.get());
      if (!allow_idx) {
        idx_lk.unlock();
      }
    }
    auto plan_res = BuildQueryPlan(*inner_sel, *engine_, true, allow_idx);
    if (!plan_res.ok()) return plan_res.error();

    if (!exp->analyze) {
      std::string text = FormatExplainPlan(plan_res.value().physical_root, nullptr, false, 0.0);
      return ExecutionResult{
          {"QUERY PLAN"}, {{Value::Varchar(text)}}, 0, {}, std::move(text)};
    }

    ExecutionContext ctx{*engine_, QueryLimits{}, true, version_store_, txn.get()};
    auto op_res = BuildPhysicalOperators(plan_res.value().physical_root, ctx);
    if (!op_res.ok()) return op_res.error();
    OperatorPtr root = std::move(op_res.value());

    const auto start = std::chrono::steady_clock::now();
    if (const Status s = root->Init(); !s.ok()) {
      root->Close();
      return s.error();
    }
    while (true) {
      auto next_res = root->Next();
      if (!next_res.ok()) {
        root->Close();
        return next_res.error();
      }
      if (!next_res.value().has_value()) {
        break;
      }
    }
    const auto end = std::chrono::steady_clock::now();
    const double total_ms =
        std::chrono::duration<double, std::milli>(end - start).count();

    std::string text =
        FormatExplainPlan(plan_res.value().physical_root, root.get(), true, total_ms);
    root->Close();
    return ExecutionResult{
        {"QUERY PLAN"}, {{Value::Varchar(text)}}, 0, {}, std::move(text)};
  }

  return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument,
                                      "Unsupported statement type");
}

}  // namespace reltran::sql
