#include "reltran/buffer_pool.hpp"

#include <cstring>
#include <utility>

namespace reltran {

// PageGuard

PageGuard::~PageGuard() { Drop(); }

PageGuard::PageGuard(PageGuard&& other) noexcept
    : bpm_(std::exchange(other.bpm_, nullptr)),
      page_(std::exchange(other.page_, nullptr)),
      page_id_(std::exchange(other.page_id_, PageId::Invalid())),
      is_dirty_(std::exchange(other.is_dirty_, false)) {}

PageGuard& PageGuard::operator=(PageGuard&& other) noexcept {
  if (this != &other) {
    Drop();
    bpm_ = std::exchange(other.bpm_, nullptr);
    page_ = std::exchange(other.page_, nullptr);
    page_id_ = std::exchange(other.page_id_, PageId::Invalid());
    is_dirty_ = std::exchange(other.is_dirty_, false);
  }
  return *this;
}

void PageGuard::Drop() {
  if (bpm_ != nullptr && page_ != nullptr) {
    (void)bpm_->UnpinPage(page_id_, is_dirty_);
    bpm_ = nullptr;
    page_ = nullptr;
    page_id_ = PageId::Invalid();
    is_dirty_ = false;
  }
}

// BufferPoolManager

BufferPoolManager::BufferPoolManager(PageManager& pm, std::size_t pool_size, std::size_t lru_k)
    : pm_(&pm), replacer_(pool_size, lru_k) {
  frames_.reserve(pool_size);
  frame_latches_.reserve(pool_size);
  for (std::size_t i = 0; i < pool_size; ++i) {
    frames_.emplace_back(pm.PageSize());
    frame_latches_.push_back(std::make_unique<std::shared_mutex>());
    free_list_.push_back(i);
  }
}

BufferPoolManager::~BufferPoolManager() {
  if (pm_ != nullptr && pm_->Disk().IsOpen()) {
    (void)FlushAllPages();
  }
}

Result<FrameId> BufferPoolManager::AcquireVictimFrame() {
  if (!free_list_.empty()) {
    const FrameId fid = free_list_.front();
    free_list_.pop_front();
    return fid;
  }
  const auto victim = replacer_.Evict();
  if (!victim.has_value()) {
    return Result<FrameId>::Err(ErrorCode::kResourceExhausted,
                                "all buffer pool frames are pinned");
  }
  const FrameId fid = *victim;
  Frame& frame = frames_[fid];
  if (frame.page_id.IsValid()) {
    if (frame.is_dirty) {
      if (wal_ != nullptr && frame.page.PageLsn().value() > 0) {
        if (const Status ws = wal_->FlushTo(frame.page.PageLsn()); !ws.ok()) {
          return ws.error();
        }
      }
      std::lock_guard<std::mutex> io_lock(disk_io_mutex_);
      if (const Status s = pm_->Disk().WritePage(frame.page); !s.ok()) {
        return s.error();
      }
      frame.is_dirty = false;
    }
    page_table_.erase(frame.page_id);
    frame.page_id = PageId::Invalid();
    frame.has_before_image = false;
  }
  return fid;
}

Result<std::pair<PageGuard, std::shared_mutex*>> BufferPoolManager::FetchPageInternal(
    PageId page_id) {
  if (!page_id.IsValid()) {
    return Result<std::pair<PageGuard, std::shared_mutex*>>::Err(ErrorCode::kInvalidArgument,
                                                                 "invalid PageId");
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto it = page_table_.find(page_id); it != page_table_.end()) {
    hit_count_.fetch_add(1, std::memory_order_relaxed);
    const FrameId fid = it->second;
    Frame& frame = frames_[fid];
    ++frame.pin_count;
    if (wal_ != nullptr && wal_->HasActiveWalTxn() && !frame.has_before_image) {
      frame.before_image.assign(frame.page.RawData().begin(), frame.page.RawData().end());
      frame.has_before_image = true;
    }
    replacer_.RecordAccess(fid);
    replacer_.SetEvictable(fid, false);
    return std::make_pair(PageGuard(this, &frame.page, page_id), frame_latches_[fid].get());
  }

  const auto fid_res = AcquireVictimFrame();
  if (!fid_res.ok()) return fid_res.error();
  miss_count_.fetch_add(1, std::memory_order_relaxed);
  const FrameId fid = fid_res.value();
  Frame& frame = frames_[fid];

  {
    std::lock_guard<std::mutex> io_lock(disk_io_mutex_);
    if (const Status s = pm_->Disk().ReadPage(page_id, frame.page); !s.ok()) {
      free_list_.push_back(fid);
      return s.error();
    }
  }

  frame.page_id = page_id;
  frame.pin_count = 1;
  frame.is_dirty = false;
  if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
    frame.before_image.assign(frame.page.RawData().begin(), frame.page.RawData().end());
    frame.has_before_image = true;
  } else {
    frame.has_before_image = false;
  }
  page_table_[page_id] = fid;
  replacer_.RecordAccess(fid);
  replacer_.SetEvictable(fid, false);
  return std::make_pair(PageGuard(this, &frame.page, page_id), frame_latches_[fid].get());
}

Result<std::pair<PageGuard, std::shared_mutex*>> BufferPoolManager::NewPageInternal(
    PageType type, std::uint16_t initial_free_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto fid_res = AcquireVictimFrame();
  if (!fid_res.ok()) return fid_res.error();
  miss_count_.fetch_add(1, std::memory_order_relaxed);
  const FrameId fid = fid_res.value();

  const auto pid_res = pm_->AllocatePage(type, initial_free_bytes);
  if (!pid_res.ok()) {
    free_list_.push_back(fid);
    return pid_res.error();
  }
  const PageId new_pid = pid_res.value();

  Frame& frame = frames_[fid];
  frame.page.Reset(new_pid, type);
  frame.page_id = new_pid;
  frame.pin_count = 1;
  frame.is_dirty = true;
  frame.has_before_image = false;
  page_table_[new_pid] = fid;
  replacer_.RecordAccess(fid);
  replacer_.SetEvictable(fid, false);
  return std::make_pair(PageGuard(this, &frame.page, new_pid), frame_latches_[fid].get());
}

Result<PageGuard> BufferPoolManager::FetchPage(PageId page_id) {
  auto res = FetchPageInternal(page_id);
  if (!res.ok()) return res.error();
  return std::move(res.value().first);
}

Result<PageGuard> BufferPoolManager::NewPage(PageType type, std::uint16_t initial_free_bytes) {
  auto res = NewPageInternal(type, initial_free_bytes);
  if (!res.ok()) return res.error();
  return std::move(res.value().first);
}

Result<ReadPageGuard> BufferPoolManager::FetchPageRead(PageId page_id) {
  auto res = FetchPageInternal(page_id);
  if (!res.ok()) return res.error();
  std::shared_lock<std::shared_mutex> latch(*res.value().second);
  return ReadPageGuard(std::move(res.value().first), std::move(latch));
}

Result<WritePageGuard> BufferPoolManager::FetchPageWrite(PageId page_id) {
  auto res = FetchPageInternal(page_id);
  if (!res.ok()) return res.error();
  std::unique_lock<std::shared_mutex> latch(*res.value().second);
  return WritePageGuard(std::move(res.value().first), std::move(latch));
}

Result<WritePageGuard> BufferPoolManager::NewPageWrite(PageType type,
                                                       std::uint16_t initial_free_bytes) {
  auto res = NewPageInternal(type, initial_free_bytes);
  if (!res.ok()) return res.error();
  std::unique_lock<std::shared_mutex> latch(*res.value().second);
  return WritePageGuard(std::move(res.value().first), std::move(latch));
}

Status BufferPoolManager::UnpinPage(PageId page_id, bool is_dirty) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = page_table_.find(page_id);
  if (it == page_table_.end()) {
    return Status::Err(ErrorCode::kNotFound, "page not in buffer pool");
  }
  Frame& frame = frames_[it->second];
  if (frame.pin_count == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "page pin_count is already zero");
  }
  if (is_dirty) {
    frame.is_dirty = true;
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      const TxnId wtxn = wal_->ActiveWalTxnId();
      if (frame.has_before_image) {
        if (const Status us = wal_->LogPageUndoIfNeeded(wtxn, page_id, frame.before_image);
            !us.ok()) {
          --frame.pin_count;
          if (frame.pin_count == 0) replacer_.SetEvictable(it->second, true);
          return us;
        }
      }
      if (const Status fs = frame.page.FinalizeHeader(); !fs.ok()) {
        --frame.pin_count;
        if (frame.pin_count == 0) replacer_.SetEvictable(it->second, true);
        return fs;
      }
      auto rlsn = wal_->LogPageRedo(wtxn, page_id, frame.page.RawData());
      if (!rlsn.ok()) {
        --frame.pin_count;
        if (frame.pin_count == 0) replacer_.SetEvictable(it->second, true);
        return Status(rlsn.error());
      }
      frame.page.SetLsn(rlsn.value());
      frame.has_before_image = false;
    }
  }
  --frame.pin_count;
  if (frame.pin_count == 0) {
    replacer_.SetEvictable(it->second, true);
  }
  return Status::Ok();
}

Status BufferPoolManager::FlushPage(PageId page_id) {
  FrameId fid = 0;
  std::shared_mutex* latch = nullptr;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = page_table_.find(page_id);
    if (it == page_table_.end()) {
      return Status::Err(ErrorCode::kNotFound, "page not in buffer pool");
    }
    fid = it->second;
    Frame& frame = frames_[fid];
    if (!frame.is_dirty) {
      return Status::Ok();
    }
    ++frame.pin_count;
    replacer_.SetEvictable(fid, false);
    latch = frame_latches_[fid].get();
  }

  Page copy(pm_->PageSize());
  {
    std::shared_lock<std::shared_mutex> page_lock(*latch);
    copy = frames_[fid].page;
  }

  if (wal_ != nullptr && copy.PageLsn().value() > 0) {
    if (const Status ws = wal_->FlushTo(copy.PageLsn()); !ws.ok()) {
      std::lock_guard<std::mutex> lock(mutex_);
      Frame& frame = frames_[fid];
      --frame.pin_count;
      if (frame.pin_count == 0) replacer_.SetEvictable(fid, true);
      return ws;
    }
  }
  if (wal_ != nullptr) {
    if (const Status fs = wal_->CheckFault(WalManager::FaultPoint::kDuringDataWrite); !fs.ok()) {
      std::lock_guard<std::mutex> lock(mutex_);
      Frame& frame = frames_[fid];
      --frame.pin_count;
      if (frame.pin_count == 0) replacer_.SetEvictable(fid, true);
      return fs;
    }
  }

  Status write_status = Status::Ok();
  {
    std::lock_guard<std::mutex> io_lock(disk_io_mutex_);
    write_status = pm_->Disk().WritePage(copy);
  }

  {
    std::lock_guard<std::mutex> lock(mutex_);
    Frame& frame = frames_[fid];
    if (write_status.ok() && frame.page_id == page_id) {
      frame.is_dirty = false;
    }
    --frame.pin_count;
    if (frame.pin_count == 0) {
      replacer_.SetEvictable(fid, true);
    }
  }
  return write_status;
}

Status BufferPoolManager::FlushAllPages() {
  std::vector<PageId> dirty_ids;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& frame : frames_) {
      if (frame.page_id.IsValid() && frame.is_dirty) {
        dirty_ids.push_back(frame.page_id);
      }
    }
  }
  for (const PageId pid : dirty_ids) {
    const Status s = FlushPage(pid);
    if (!s.ok() && s.error().code() != ErrorCode::kNotFound) {
      return s;
    }
  }
  return pm_->Sync();
}

Status BufferPoolManager::DeletePage(PageId page_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto it = page_table_.find(page_id); it != page_table_.end()) {
    hit_count_.fetch_add(1, std::memory_order_relaxed);
    const FrameId fid = it->second;
    Frame& frame = frames_[fid];
    if (frame.pin_count > 0) {
      return Status::Err(ErrorCode::kResourceExhausted, "cannot delete pinned page");
    }
    replacer_.Remove(fid);
    page_table_.erase(it);
    frame.page_id = PageId::Invalid();
    frame.is_dirty = false;
    free_list_.push_back(fid);
  }
  return pm_->DeallocatePage(page_id);
}

std::size_t BufferPoolManager::FreeFrameCount() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return free_list_.size();
}

}  // namespace reltran
