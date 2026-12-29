#pragma once

#include "reltran/error.hpp"
#include "reltran/lru_k_replacer.hpp"
#include "reltran/page.hpp"
#include "reltran/page_manager.hpp"
#include "reltran/types.hpp"
#include "reltran/wal.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace reltran {

class BufferPoolManager;

/// RAII handle to a pinned page in BufferPoolManager.
/// Keeps the underlying frame pinned in memory until Drop() or destruction.
/// For synchronized concurrent payload access, use ReadPageGuard / WritePageGuard.
class PageGuard {
 public:
  PageGuard() noexcept = default;
  ~PageGuard();

  PageGuard(const PageGuard&) = delete;
  PageGuard& operator=(const PageGuard&) = delete;

  PageGuard(PageGuard&& other) noexcept;
  PageGuard& operator=(PageGuard&& other) noexcept;

  [[nodiscard]] bool IsValid() const noexcept { return bpm_ != nullptr && page_ != nullptr; }
  [[nodiscard]] Page& GetPage() noexcept { return *page_; }
  [[nodiscard]] const Page& GetPage() const noexcept { return *page_; }
  [[nodiscard]] PageId Id() const noexcept { return page_id_; }

  void MarkDirty() noexcept { is_dirty_ = true; }
  void Drop();

 private:
  friend class BufferPoolManager;
  friend class ReadPageGuard;
  friend class WritePageGuard;

  PageGuard(BufferPoolManager* bpm, Page* page, PageId page_id) noexcept
      : bpm_(bpm), page_(page), page_id_(page_id) {}

  BufferPoolManager* bpm_{nullptr};
  Page* page_{nullptr};
  PageId page_id_{PageId::Invalid()};
  bool is_dirty_{false};
};

/// RAII shared-latch + pin guard for concurrent page readers.
/// Lock order: releases page_latch BEFORE unpinning in BufferPoolManager.
class ReadPageGuard {
 public:
  ReadPageGuard() noexcept = default;
  ~ReadPageGuard() { Drop(); }

  ReadPageGuard(const ReadPageGuard&) = delete;
  ReadPageGuard& operator=(const ReadPageGuard&) = delete;

  ReadPageGuard(ReadPageGuard&& other) noexcept = default;
  ReadPageGuard& operator=(ReadPageGuard&& other) noexcept {
    if (this != &other) {
      Drop();
      latch_ = std::move(other.latch_);
      guard_ = std::move(other.guard_);
    }
    return *this;
  }

  [[nodiscard]] bool IsValid() const noexcept { return guard_.IsValid(); }
  [[nodiscard]] const Page& GetPage() const noexcept { return guard_.GetPage(); }
  [[nodiscard]] PageId Id() const noexcept { return guard_.Id(); }

  void Drop() {
    if (latch_.owns_lock()) {
      latch_.unlock();
    }
    guard_.Drop();
  }

 private:
  friend class BufferPoolManager;
  ReadPageGuard(PageGuard guard, std::shared_lock<std::shared_mutex> latch) noexcept
      : latch_(std::move(latch)), guard_(std::move(guard)) {}

  std::shared_lock<std::shared_mutex> latch_;
  PageGuard guard_;
};

/// RAII exclusive-latch + pin guard for concurrent page writers.
/// Lock order: releases page_latch BEFORE unpinning in BufferPoolManager.
class WritePageGuard {
 public:
  WritePageGuard() noexcept = default;
  ~WritePageGuard() { Drop(); }

  WritePageGuard(const WritePageGuard&) = delete;
  WritePageGuard& operator=(const WritePageGuard&) = delete;

  WritePageGuard(WritePageGuard&& other) noexcept = default;
  WritePageGuard& operator=(WritePageGuard&& other) noexcept {
    if (this != &other) {
      Drop();
      latch_ = std::move(other.latch_);
      guard_ = std::move(other.guard_);
    }
    return *this;
  }

  [[nodiscard]] bool IsValid() const noexcept { return guard_.IsValid(); }
  [[nodiscard]] Page& GetPage() noexcept { return guard_.GetPage(); }
  [[nodiscard]] const Page& GetPage() const noexcept { return guard_.GetPage(); }
  [[nodiscard]] PageId Id() const noexcept { return guard_.Id(); }

  void MarkDirty() noexcept { guard_.MarkDirty(); }

  void Drop() {
    if (latch_.owns_lock()) {
      latch_.unlock();
    }
    guard_.Drop();
  }

 private:
  friend class BufferPoolManager;
  WritePageGuard(PageGuard guard, std::unique_lock<std::shared_mutex> latch) noexcept
      : latch_(std::move(latch)), guard_(std::move(guard)) {}

  std::unique_lock<std::shared_mutex> latch_;
  PageGuard guard_;
};

/// Thread-safe buffer pool managing fixed-size in-memory page frames with LRU-K eviction
/// and per-frame shared/exclusive page latches.
/// Lock order: acquire/release bpm mutex_ -> acquire frame_latches_[fid].
class BufferPoolManager {
 public:
  BufferPoolManager(PageManager& pm, std::size_t pool_size, std::size_t lru_k = 2);
  ~BufferPoolManager();

  BufferPoolManager(const BufferPoolManager&) = delete;
  BufferPoolManager& operator=(const BufferPoolManager&) = delete;

  [[nodiscard]] Result<PageGuard> FetchPage(PageId page_id);
  [[nodiscard]] Result<PageGuard> NewPage(PageType type, std::uint16_t initial_free_bytes = 0);

  [[nodiscard]] Result<ReadPageGuard> FetchPageRead(PageId page_id);
  [[nodiscard]] Result<WritePageGuard> FetchPageWrite(PageId page_id);
  [[nodiscard]] Result<WritePageGuard> NewPageWrite(PageType type,
                                                    std::uint16_t initial_free_bytes = 0);

  Status UnpinPage(PageId page_id, bool is_dirty);
  Status FlushPage(PageId page_id);
  Status FlushAllPages();
  Status DeletePage(PageId page_id);

  [[nodiscard]] PageManager& PageMgr() noexcept { return *pm_; }
  [[nodiscard]] const PageManager& PageMgr() const noexcept { return *pm_; }
  [[nodiscard]] std::uint32_t PageSize() const noexcept { return pm_->PageSize(); }
  [[nodiscard]] std::size_t PoolSize() const noexcept { return frames_.size(); }
  [[nodiscard]] std::size_t FreeFrameCount() const noexcept;
  [[nodiscard]] std::uint64_t HitCount() const noexcept {
    return hit_count_.load(std::memory_order_relaxed);
  }
  [[nodiscard]] std::uint64_t MissCount() const noexcept {
    return miss_count_.load(std::memory_order_relaxed);
  }

  void SetWalManager(WalManager* wal) noexcept { wal_ = wal; }

 private:
  struct Frame {
    explicit Frame(std::uint32_t page_size) : page(page_size) {}
    Page page;
    PageId page_id{PageId::Invalid()};
    std::uint32_t pin_count{0};
    bool is_dirty{false};
    bool has_before_image{false};
    std::vector<std::byte> before_image;
  };

  [[nodiscard]] Result<FrameId> AcquireVictimFrame();
  [[nodiscard]] Result<std::pair<PageGuard, std::shared_mutex*>> FetchPageInternal(PageId page_id);
  [[nodiscard]] Result<std::pair<PageGuard, std::shared_mutex*>> NewPageInternal(
      PageType type, std::uint16_t initial_free_bytes);

  PageManager* pm_;
  WalManager* wal_{nullptr};
  std::vector<Frame> frames_;
  std::vector<std::unique_ptr<std::shared_mutex>> frame_latches_;
  std::deque<FrameId> free_list_;
  std::unordered_map<PageId, FrameId> page_table_;
  LruKReplacer replacer_;
  mutable std::mutex mutex_;
  mutable std::mutex disk_io_mutex_;
  std::atomic<std::uint64_t> hit_count_{0};
  std::atomic<std::uint64_t> miss_count_{0};
};

}  // namespace reltran
