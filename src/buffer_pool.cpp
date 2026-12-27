#include "reltran/buffer_pool.hpp"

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
  for (std::size_t i = 0; i < pool_size; ++i) {
    frames_.emplace_back(pm.PageSize());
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
      if (const Status s = pm_->Disk().WritePage(frame.page); !s.ok()) {
        return s.error();
      }
      frame.is_dirty = false;
    }
    page_table_.erase(frame.page_id);
    frame.page_id = PageId::Invalid();
  }
  return fid;
}

Result<PageGuard> BufferPoolManager::FetchPage(PageId page_id) {
  if (!page_id.IsValid()) {
    return Result<PageGuard>::Err(ErrorCode::kInvalidArgument, "invalid PageId");
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto it = page_table_.find(page_id); it != page_table_.end()) {
    const FrameId fid = it->second;
    Frame& frame = frames_[fid];
    ++frame.pin_count;
    replacer_.RecordAccess(fid);
    replacer_.SetEvictable(fid, false);
    return PageGuard(this, &frame.page, page_id);
  }

  const auto fid_res = AcquireVictimFrame();
  if (!fid_res.ok()) return fid_res.error();
  const FrameId fid = fid_res.value();
  Frame& frame = frames_[fid];

  if (const Status s = pm_->Disk().ReadPage(page_id, frame.page); !s.ok()) {
    free_list_.push_back(fid);
    return s.error();
  }

  frame.page_id = page_id;
  frame.pin_count = 1;
  frame.is_dirty = false;
  page_table_[page_id] = fid;
  replacer_.RecordAccess(fid);
  replacer_.SetEvictable(fid, false);
  return PageGuard(this, &frame.page, page_id);
}

Result<PageGuard> BufferPoolManager::NewPage(PageType type, std::uint16_t initial_free_bytes) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto fid_res = AcquireVictimFrame();
  if (!fid_res.ok()) return fid_res.error();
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
  page_table_[new_pid] = fid;
  replacer_.RecordAccess(fid);
  replacer_.SetEvictable(fid, false);
  return PageGuard(this, &frame.page, new_pid);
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
  }
  --frame.pin_count;
  if (frame.pin_count == 0) {
    replacer_.SetEvictable(it->second, true);
  }
  return Status::Ok();
}

Status BufferPoolManager::FlushPage(PageId page_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = page_table_.find(page_id);
  if (it == page_table_.end()) {
    return Status::Err(ErrorCode::kNotFound, "page not in buffer pool");
  }
  Frame& frame = frames_[it->second];
  if (frame.is_dirty) {
    if (const Status s = pm_->Disk().WritePage(frame.page); !s.ok()) return s;
    frame.is_dirty = false;
  }
  return Status::Ok();
}

Status BufferPoolManager::FlushAllPages() {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& frame : frames_) {
    if (frame.page_id.IsValid() && frame.is_dirty) {
      if (const Status s = pm_->Disk().WritePage(frame.page); !s.ok()) return s;
      frame.is_dirty = false;
    }
  }
  return pm_->Sync();
}

Status BufferPoolManager::DeletePage(PageId page_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (const auto it = page_table_.find(page_id); it != page_table_.end()) {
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
