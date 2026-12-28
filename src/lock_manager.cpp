#include "reltran/lock_manager.hpp"

#include <algorithm>

namespace reltran {

bool LockManager::IsCompatible(const LockQueue& q, TxnId requester, LockMode mode) noexcept {
  for (const auto& h : q.holders) {
    if (h.txn_id == requester) continue;
    if (mode == LockMode::kExclusive || h.mode == LockMode::kExclusive) {
      return false;
    }
  }
  return true;
}

void LockManager::UpdateWaitForEdgesLocked(TxnId waiter, const LockQueue& q) {
  auto& edges = wait_for_[waiter.value()];
  edges.clear();
  for (const auto& h : q.holders) {
    if (h.txn_id != waiter) {
      edges.insert(h.txn_id.value());
    }
  }
}

void LockManager::ClearWaitForEdgesLocked(TxnId waiter) { wait_for_.erase(waiter.value()); }

std::optional<std::vector<TxnId>> LockManager::FindCycleLocked() const {
  // 0 = unvisited, 1 = visiting, 2 = visited
  std::unordered_map<std::uint64_t, int> state;
  std::vector<std::uint64_t> stack;

  auto dfs = [&](auto& self, std::uint64_t u) -> std::optional<std::vector<TxnId>> {
    state[u] = 1;
    stack.push_back(u);
    if (const auto it = wait_for_.find(u); it != wait_for_.end()) {
      for (const std::uint64_t v : it->second) {
        const int st = state[v];
        if (st == 1) {
          std::vector<TxnId> cycle;
          auto pos = std::find(stack.begin(), stack.end(), v);
          for (auto cur = pos; cur != stack.end(); ++cur) {
            cycle.emplace_back(*cur);
          }
          return cycle;
        }
        if (st == 0) {
          if (auto c = self(self, v); c.has_value()) {
            return c;
          }
        }
      }
    }
    stack.pop_back();
    state[u] = 2;
    return std::nullopt;
  };

  for (const auto& [u, _] : wait_for_) {
    if (state[u] == 0) {
      if (auto c = dfs(dfs, u); c.has_value()) {
        return c;
      }
    }
  }
  return std::nullopt;
}

Status LockManager::AcquireLock(TxnId txn_id,
                                const LockResource& resource,
                                LockMode mode,
                                std::chrono::milliseconds timeout) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (cancelled_txns_.contains(txn_id.value())) {
    return Status::Err(ErrorCode::kResourceExhausted,
                       "transaction cancelled (deadlock victim or aborted)");
  }

  auto& q = lock_table_[resource];
  // Check if already holding compatible or stronger lock
  for (auto& h : q.holders) {
    if (h.txn_id == txn_id) {
      if (h.mode == LockMode::kExclusive || mode == LockMode::kShared) {
        return Status::Ok();
      }
      // Upgrade kShared -> kExclusive if sole holder
      if (q.holders.size() == 1) {
        h.mode = LockMode::kExclusive;
        return Status::Ok();
      }
    }
  }

  if (IsCompatible(q, txn_id, mode)) {
    q.holders.push_back(LockHolder{txn_id, mode});
    txn_locks_[txn_id.value()].push_back(resource);
    return Status::Ok();
  }

  lock_waits_.fetch_add(1, std::memory_order_relaxed);
  const auto deadline = std::chrono::steady_clock::now() + timeout;

  while (true) {
    UpdateWaitForEdgesLocked(txn_id, lock_table_[resource]);

    // Check for deadlock immediately when entering wait state
    if (auto cycle = FindCycleLocked(); cycle.has_value()) {
      TxnId victim = (*cycle)[0];
      for (const TxnId tid : *cycle) {
        if (tid.value() > victim.value()) {
          victim = tid;
        }
      }
      deadlocks_detected_.fetch_add(1, std::memory_order_relaxed);
      cancelled_txns_.insert(victim.value());
      cv_.notify_all();
      if (victim == txn_id) {
        ClearWaitForEdgesLocked(txn_id);
        return Status::Err(ErrorCode::kResourceExhausted,
                           "deadlock detected; transaction chosen as victim");
      }
    }

    const bool woken = cv_.wait_until(lock, deadline, [&]() {
      if (cancelled_txns_.contains(txn_id.value())) return true;
      return IsCompatible(lock_table_[resource], txn_id, mode);
    });

    if (cancelled_txns_.contains(txn_id.value())) {
      ClearWaitForEdgesLocked(txn_id);
      return Status::Err(ErrorCode::kResourceExhausted,
                         "transaction cancelled while waiting for lock");
    }

    auto& cur_q = lock_table_[resource];
    if (IsCompatible(cur_q, txn_id, mode)) {
      ClearWaitForEdgesLocked(txn_id);
      bool upgraded = false;
      for (auto& h : cur_q.holders) {
        if (h.txn_id == txn_id) {
          h.mode = mode;
          upgraded = true;
          break;
        }
      }
      if (!upgraded) {
        cur_q.holders.push_back(LockHolder{txn_id, mode});
        txn_locks_[txn_id.value()].push_back(resource);
      }
      return Status::Ok();
    }

    if (!woken || std::chrono::steady_clock::now() >= deadline) {
      ClearWaitForEdgesLocked(txn_id);
      lock_timeouts_.fetch_add(1, std::memory_order_relaxed);
      return Status::Err(ErrorCode::kResourceExhausted, "lock wait timeout");
    }
  }
}

void LockManager::ReleaseAll(TxnId txn_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  ClearWaitForEdgesLocked(txn_id);
  cancelled_txns_.erase(txn_id.value());

  const auto it = txn_locks_.find(txn_id.value());
  if (it != txn_locks_.end()) {
    for (const auto& res : it->second) {
      const auto lit = lock_table_.find(res);
      if (lit == lock_table_.end()) continue;
      auto& holders = lit->second.holders;
      holders.erase(
          std::remove_if(holders.begin(), holders.end(),
                         [&](const LockHolder& h) { return h.txn_id == txn_id; }),
          holders.end());
      if (holders.empty()) {
        lock_table_.erase(lit);
      }
    }
    txn_locks_.erase(it);
  }
  cv_.notify_all();
}

void LockManager::CancelTxn(TxnId txn_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  cancelled_txns_.insert(txn_id.value());
  cv_.notify_all();
}

void LockManager::CancelAll() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& [tid, _] : wait_for_) {
    cancelled_txns_.insert(tid);
  }
  cv_.notify_all();
}

std::optional<std::vector<TxnId>> LockManager::DetectDeadlockCycle() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return FindCycleLocked();
}

std::optional<TxnId> LockManager::DetectAndCancelDeadlock() {
  std::lock_guard<std::mutex> lock(mutex_);
  auto cycle = FindCycleLocked();
  if (!cycle.has_value() || cycle->empty()) return std::nullopt;
  TxnId victim = (*cycle)[0];
  for (const TxnId tid : *cycle) {
    if (tid.value() > victim.value()) victim = tid;
  }
  deadlocks_detected_.fetch_add(1, std::memory_order_relaxed);
  cancelled_txns_.insert(victim.value());
  cv_.notify_all();
  return victim;
}

LockManagerStats LockManager::GetStats() const {
  std::lock_guard<std::mutex> lock(mutex_);
  LockManagerStats s;
  for (const auto& [_, q] : lock_table_) {
    s.active_locks += q.holders.size();
  }
  s.lock_waits = lock_waits_.load(std::memory_order_relaxed);
  s.lock_timeouts = lock_timeouts_.load(std::memory_order_relaxed);
  s.deadlocks_detected = deadlocks_detected_.load(std::memory_order_relaxed);
  return s;
}

}  // namespace reltran
