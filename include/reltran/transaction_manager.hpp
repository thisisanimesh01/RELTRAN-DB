#pragma once

#include "reltran/error.hpp"
#include "reltran/types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace reltran {

using Timestamp = std::uint64_t;
inline constexpr Timestamp kInvalidTimestamp = 0;
inline constexpr Timestamp kInfinityTimestamp = std::numeric_limits<Timestamp>::max() - 1;
inline constexpr Timestamp kUncommittedTimestamp = std::numeric_limits<Timestamp>::max();

enum class TxnState : std::uint8_t {
  kActive = 0,
  kCommitted = 1,
  kAborted = 2,
};

[[nodiscard]] std::string_view TxnStateName(TxnState state) noexcept;

/// Per-transaction state and snapshot metadata.
struct TransactionContext {
  TxnId id{TxnId::Invalid()};
  TxnState state{TxnState::kActive};
  Timestamp snapshot_ts{kInvalidTimestamp};
  Timestamp commit_ts{kInvalidTimestamp};
  bool is_explicit{false};
  std::string abort_reason;
  mutable std::mutex mutex;
};

struct TransactionStats {
  std::size_t active_txns{0};
  std::uint64_t committed_txns{0};
  std::uint64_t aborted_txns{0};
  Timestamp oldest_active_snapshot{kInvalidTimestamp};
  Timestamp latest_commit_ts{kInvalidTimestamp};
};

/// Coordinates transaction lifecycles, monotonic commit timestamps, and the active
/// transaction registry.
class TransactionManager {
 public:
  TransactionManager() = default;
  ~TransactionManager() = default;

  TransactionManager(const TransactionManager&) = delete;
  TransactionManager& operator=(const TransactionManager&) = delete;

  [[nodiscard]] Result<std::shared_ptr<TransactionContext>> BeginTransaction(
      bool is_explicit = true);

  Status Commit(const std::shared_ptr<TransactionContext>& txn);
  Status CommitReadOnly(const std::shared_ptr<TransactionContext>& txn);
  Status CommitWithPublisher(const std::shared_ptr<TransactionContext>& txn,
                             const std::function<Status(Timestamp)>& publisher);
  Status Abort(const std::shared_ptr<TransactionContext>& txn,
               std::string_view reason = {});

  /// Aborts all remaining active transactions (e.g. during Database::Close()).
  std::size_t AbortAllActive(std::string_view reason = "database closing");

  [[nodiscard]] std::size_t ActiveTransactionCount() const;
  [[nodiscard]] bool HasOtherActiveTransactions(TxnId exclude_id) const;
  [[nodiscard]] Timestamp OldestActiveSnapshot() const;
  [[nodiscard]] Timestamp LatestCommitTimestamp() const noexcept {
    return latest_commit_ts_.load(std::memory_order_acquire);
  }
  [[nodiscard]] TransactionStats GetStats() const;

 private:
  mutable std::mutex registry_mutex_;
  std::mutex commit_mutex_;
  std::atomic<std::uint64_t> next_txn_id_{1};
  std::atomic<Timestamp> latest_commit_ts_{0};
  std::unordered_map<std::uint64_t, std::shared_ptr<TransactionContext>> active_txns_;
  std::atomic<std::uint64_t> committed_count_{0};
  std::atomic<std::uint64_t> aborted_count_{0};
};

}  // namespace reltran
