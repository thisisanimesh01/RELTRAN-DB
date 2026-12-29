#include "reltran/transaction_manager.hpp"

#include <algorithm>
#include <vector>

namespace reltran {

std::string_view TxnStateName(TxnState state) noexcept {
  switch (state) {
    case TxnState::kActive:
      return "ACTIVE";
    case TxnState::kCommitted:
      return "COMMITTED";
    case TxnState::kAborted:
      return "ABORTED";
  }
  return "UNKNOWN";
}

Result<std::shared_ptr<TransactionContext>> TransactionManager::BeginTransaction(bool is_explicit) {
  std::lock_guard<std::mutex> lock(registry_mutex_);
  const TxnId id(next_txn_id_.fetch_add(1, std::memory_order_relaxed));
  const Timestamp snap = latest_commit_ts_.load(std::memory_order_acquire);

  auto ctx = std::make_shared<TransactionContext>();
  ctx->id = id;
  ctx->state = TxnState::kActive;
  ctx->snapshot_ts = snap;
  ctx->commit_ts = kInvalidTimestamp;
  ctx->is_explicit = is_explicit;

  active_txns_.emplace(id.value(), ctx);
  return ctx;
}

Status TransactionManager::Commit(const std::shared_ptr<TransactionContext>& txn) {
  return CommitWithPublisher(txn, [](Timestamp) { return Status::Ok(); });
}

Status TransactionManager::CommitWithPublisher(
    const std::shared_ptr<TransactionContext>& txn,
    const std::function<Status(Timestamp)>& publisher) {
  if (txn == nullptr) {
    return Status::Err(ErrorCode::kInvalidArgument, "null transaction context");
  }

  // Serialized commit publication section.
  std::lock_guard<std::mutex> commit_lock(commit_mutex_);
  Timestamp candidate_ts = kInvalidTimestamp;
  {
    std::lock_guard<std::mutex> txn_lock(txn->mutex);
    if (txn->state == TxnState::kCommitted) {
      return Status::Err(ErrorCode::kInvalidArgument, "transaction is already committed");
    }
    if (txn->state == TxnState::kAborted) {
      return Status::Err(ErrorCode::kInvalidArgument,
                         "cannot commit an aborted transaction; issue ROLLBACK");
    }
    candidate_ts = latest_commit_ts_.load(std::memory_order_acquire) + 1;
  }

  if (const Status ps = publisher(candidate_ts); !ps.ok()) {
    return ps;
  }

  {
    std::lock_guard<std::mutex> txn_lock(txn->mutex);
    latest_commit_ts_.store(candidate_ts, std::memory_order_release);
    txn->commit_ts = candidate_ts;
    txn->state = TxnState::kCommitted;
  }

  {
    std::lock_guard<std::mutex> reg_lock(registry_mutex_);
    active_txns_.erase(txn->id.value());
  }
  committed_count_.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

Status TransactionManager::CommitReadOnly(const std::shared_ptr<TransactionContext>& txn) {
  if (txn == nullptr) {
    return Status::Err(ErrorCode::kInvalidArgument, "null transaction context");
  }
  {
    std::lock_guard<std::mutex> txn_lock(txn->mutex);
    if (txn->state == TxnState::kCommitted) {
      return Status::Err(ErrorCode::kInvalidArgument, "transaction is already committed");
    }
    if (txn->state == TxnState::kAborted) {
      return Status::Err(ErrorCode::kInvalidArgument,
                         "cannot commit an aborted transaction; issue ROLLBACK");
    }
    txn->commit_ts = latest_commit_ts_.load(std::memory_order_acquire);
    txn->state = TxnState::kCommitted;
  }
  {
    std::lock_guard<std::mutex> reg_lock(registry_mutex_);
    active_txns_.erase(txn->id.value());
  }
  committed_count_.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

Status TransactionManager::Abort(const std::shared_ptr<TransactionContext>& txn,
                                 std::string_view reason) {
  if (txn == nullptr) {
    return Status::Err(ErrorCode::kInvalidArgument, "null transaction context");
  }

  {
    std::lock_guard<std::mutex> txn_lock(txn->mutex);
    if (txn->state == TxnState::kCommitted) {
      return Status::Err(ErrorCode::kInvalidArgument, "cannot abort a committed transaction");
    }
    if (txn->state == TxnState::kAborted) {
      return Status::Ok();
    }
    txn->state = TxnState::kAborted;
    if (!reason.empty()) {
      txn->abort_reason = std::string(reason);
    }
  }

  {
    std::lock_guard<std::mutex> reg_lock(registry_mutex_);
    active_txns_.erase(txn->id.value());
  }
  aborted_count_.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

std::size_t TransactionManager::AbortAllActive(std::string_view reason) {
  std::vector<std::shared_ptr<TransactionContext>> to_abort;
  {
    std::lock_guard<std::mutex> reg_lock(registry_mutex_);
    to_abort.reserve(active_txns_.size());
    for (const auto& [_, ctx] : active_txns_) {
      to_abort.push_back(ctx);
    }
  }
  for (const auto& ctx : to_abort) {
    (void)Abort(ctx, reason);
  }
  return to_abort.size();
}

std::size_t TransactionManager::ActiveTransactionCount() const {
  std::lock_guard<std::mutex> reg_lock(registry_mutex_);
  return active_txns_.size();
}

bool TransactionManager::HasOtherActiveTransactions(TxnId exclude_id) const {
  std::lock_guard<std::mutex> reg_lock(registry_mutex_);
  for (const auto& [id, _] : active_txns_) {
    if (id != exclude_id.value()) {
      return true;
    }
  }
  return false;
}

Timestamp TransactionManager::OldestActiveSnapshot() const {
  std::lock_guard<std::mutex> reg_lock(registry_mutex_);
  if (active_txns_.empty()) {
    return latest_commit_ts_.load(std::memory_order_acquire);
  }
  Timestamp oldest = kInfinityTimestamp;
  for (const auto& [_, ctx] : active_txns_) {
    std::lock_guard<std::mutex> txn_lock(ctx->mutex);
    oldest = std::min(oldest, ctx->snapshot_ts);
  }
  return oldest;
}

TransactionStats TransactionManager::GetStats() const {
  TransactionStats s;
  s.committed_txns = committed_count_.load(std::memory_order_relaxed);
  s.aborted_txns = aborted_count_.load(std::memory_order_relaxed);
  s.latest_commit_ts = latest_commit_ts_.load(std::memory_order_acquire);
  std::lock_guard<std::mutex> reg_lock(registry_mutex_);
  s.active_txns = active_txns_.size();
  if (active_txns_.empty()) {
    s.oldest_active_snapshot = s.latest_commit_ts;
  } else {
    Timestamp oldest = kInfinityTimestamp;
    for (const auto& [_, ctx] : active_txns_) {
      std::lock_guard<std::mutex> txn_lock(ctx->mutex);
      oldest = std::min(oldest, ctx->snapshot_ts);
    }
    s.oldest_active_snapshot = oldest;
  }
  return s;
}

}  // namespace reltran
