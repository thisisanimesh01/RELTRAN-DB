#pragma once

#include "reltran/error.hpp"
#include "reltran/types.hpp"
#include "reltran/version_store.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace reltran {

enum class LockMode : std::uint8_t {
  kShared = 0,
  kExclusive = 1,
};

enum class LockResourceKind : std::uint8_t {
  kRow = 0,
  kIndexKey = 1,
};

struct LockResource {
  LockResourceKind kind{LockResourceKind::kRow};
  std::uint32_t container_id{0};
  std::uint64_t object_id{0};

  static LockResource Row(TableId tid, RowId rid) noexcept {
    return LockResource{LockResourceKind::kRow, tid.value(), rid};
  }
  static LockResource IndexKey(IndexId iid, std::int64_t key) noexcept {
    return LockResource{LockResourceKind::kIndexKey, iid.value(),
                        static_cast<std::uint64_t>(key)};
  }

  bool operator==(const LockResource&) const = default;
};

struct LockResourceHash {
  std::size_t operator()(const LockResource& r) const noexcept {
    std::size_t h = static_cast<std::size_t>(r.kind);
    h ^= std::hash<std::uint32_t>{}(r.container_id) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
    h ^= std::hash<std::uint64_t>{}(r.object_id) + 0x9e3779b9U + (h << 6U) + (h >> 2U);
    return h;
  }
};

struct LockManagerStats {
  std::size_t active_locks{0};
  std::uint64_t lock_waits{0};
  std::uint64_t lock_timeouts{0};
  std::uint64_t deadlocks_detected{0};
};

/// Transaction-aware lock manager supporting shared/exclusive locks on logical RowIds
/// and unique index keys, bounded waiting, cancellation, and wait-for graph tracking.
/// Lock ordering: LockManager::mutex_ is never held while acquiring VersionStore,
/// Catalog, or BufferPoolManager locks.
class LockManager {
 public:
  LockManager() = default;
  ~LockManager() = default;

  LockManager(const LockManager&) = delete;
  LockManager& operator=(const LockManager&) = delete;

  Status AcquireLock(TxnId txn_id,
                     const LockResource& resource,
                     LockMode mode,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds(500));

  void ReleaseAll(TxnId txn_id);
  void CancelTxn(TxnId txn_id);
  void CancelAll();

  /// Runs cycle detection on the current wait-for graph and returns a cycle if found.
  [[nodiscard]] std::optional<std::vector<TxnId>> DetectDeadlockCycle() const;

  /// Picks a deterministic victim (highest TxnId in cycle), cancels it, and returns its id.
  [[nodiscard]] std::optional<TxnId> DetectAndCancelDeadlock();

  [[nodiscard]] LockManagerStats GetStats() const;

 private:
  struct LockHolder {
    TxnId txn_id;
    LockMode mode;
  };

  struct LockQueue {
    std::vector<LockHolder> holders;
  };

  static bool IsCompatible(const LockQueue& q, TxnId requester, LockMode mode) noexcept;
  void UpdateWaitForEdgesLocked(TxnId waiter, const LockQueue& q);
  void ClearWaitForEdgesLocked(TxnId waiter);
  [[nodiscard]] std::optional<std::vector<TxnId>> FindCycleLocked() const;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::unordered_map<LockResource, LockQueue, LockResourceHash> lock_table_;
  std::unordered_map<std::uint64_t, std::vector<LockResource>> txn_locks_;
  std::unordered_map<std::uint64_t, std::unordered_set<std::uint64_t>> wait_for_;
  std::unordered_set<std::uint64_t> cancelled_txns_;
  std::atomic<std::uint64_t> lock_waits_{0};
  std::atomic<std::uint64_t> lock_timeouts_{0};
  std::atomic<std::uint64_t> deadlocks_detected_{0};
};

}  // namespace reltran
