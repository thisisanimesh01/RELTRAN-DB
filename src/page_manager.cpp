#include "reltran/page_manager.hpp"

#include "reltran/serialization.hpp"

#include <algorithm>

namespace reltran {

namespace {
constexpr std::size_t kHeaderMetaBytes = 20;    // 5 x uint32_t in PageId(0) payload
constexpr std::size_t kOverflowMetaBytes = 8;   // 2 x uint32_t in overflow FSM payload
}  // namespace

std::size_t PageManager::HeaderFsmCapacity() const noexcept {
  const std::size_t payload = disk_.PageSize() - Page::kHeaderSize;
  return (payload - kHeaderMetaBytes) / sizeof(std::uint16_t);
}

std::size_t PageManager::OverflowFsmCapacity() const noexcept {
  const std::size_t payload = disk_.PageSize() - Page::kHeaderSize;
  return (payload - kOverflowMetaBytes) / sizeof(std::uint16_t);
}

Result<PageManager> PageManager::Initialize(DiskManager disk) {
  PageManager pm(std::move(disk));
  if (pm.disk_.NumPages() == 0) {
    const auto p0 = pm.disk_.AllocatePage();
    if (!p0.ok()) return p0.error();
    if (p0.value() != PageId(0)) {
      return Result<PageManager>::Err(ErrorCode::kInternalError,
                                      "expected first allocated page to be PageId(0)");
    }
    pm.fsm_pages_.push_back(PageId(0));
    pm.free_space_.assign(1, 0);
    if (const Status s = pm.PersistMetadata(); !s.ok()) {
      return s.error();
    }
    if (const Status s = pm.disk_.Sync(); !s.ok()) {
      return s.error();
    }
    return pm;
  }

  if (const Status s = pm.LoadMetadata(); !s.ok()) {
    return s.error();
  }
  return pm;
}

Status PageManager::LoadMetadata() {
  fsm_pages_.clear();
  free_space_.clear();

  Page p0(disk_.PageSize());
  if (const Status s = disk_.ReadPage(PageId(0), p0); !s.ok()) {
    return s;
  }
  if (p0.Type() != PageType::kFreeList) {
    return Status::Err(ErrorCode::kCorruptedData, "PageId(0) is not a space-management page");
  }

  BinaryReader r0(p0.Payload());
  const auto head = r0.ReadU32();
  const auto free_cnt = r0.ReadU32();
  const auto cat_root = r0.ReadU32();
  const auto next_fsm = r0.ReadU32();
  const auto entry_cnt = r0.ReadU32();
  if (!head.ok() || !free_cnt.ok() || !cat_root.ok() || !next_fsm.ok() || !entry_cnt.ok()) {
    return Status::Err(ErrorCode::kCorruptedData, "truncated space-management header");
  }

  free_list_head_ = PageId(head.value());
  free_page_count_ = free_cnt.value();
  catalog_root_page_ = PageId(cat_root.value());
  fsm_pages_.push_back(PageId(0));

  if (entry_cnt.value() > HeaderFsmCapacity()) {
    return Status::Err(ErrorCode::kCorruptedData, "FSM entry count exceeds header capacity");
  }
  for (std::uint32_t i = 0; i < entry_cnt.value(); ++i) {
    const auto val = r0.ReadU16();
    if (!val.ok()) return Status(val.error());
    free_space_.push_back(val.value());
  }

  PageId cur_fsm(next_fsm.value());
  while (cur_fsm.IsValid()) {
    if (std::find(fsm_pages_.begin(), fsm_pages_.end(), cur_fsm) != fsm_pages_.end()) {
      return Status::Err(ErrorCode::kCorruptedData, "cycle detected in FSM page chain");
    }
    fsm_pages_.push_back(cur_fsm);

    Page ovf(disk_.PageSize());
    if (const Status s = disk_.ReadPage(cur_fsm, ovf); !s.ok()) {
      return s;
    }
    if (ovf.Type() != PageType::kFreeList) {
      return Status::Err(ErrorCode::kCorruptedData, "overflow FSM page has invalid PageType");
    }

    BinaryReader r(ovf.Payload());
    const auto nxt = r.ReadU32();
    const auto cnt = r.ReadU32();
    if (!nxt.ok() || !cnt.ok()) {
      return Status::Err(ErrorCode::kCorruptedData, "truncated overflow FSM header");
    }
    if (cnt.value() > OverflowFsmCapacity()) {
      return Status::Err(ErrorCode::kCorruptedData, "overflow FSM entry count exceeds capacity");
    }
    for (std::uint32_t i = 0; i < cnt.value(); ++i) {
      const auto val = r.ReadU16();
      if (!val.ok()) return Status(val.error());
      free_space_.push_back(val.value());
    }
    cur_fsm = PageId(nxt.value());
  }

  if (free_space_.size() < disk_.NumPages()) {
    free_space_.resize(disk_.NumPages(), 0);
  }
  return Status::Ok();
}

Status PageManager::PersistMetadata() {
  const std::size_t total = free_space_.size();
  const std::size_t head_cap = HeaderFsmCapacity();
  const std::size_t ovf_cap = OverflowFsmCapacity();

  std::size_t needed_overflow = 0;
  if (total > head_cap) {
    const std::size_t rem = total - head_cap;
    needed_overflow = (rem + ovf_cap - 1) / ovf_cap;
  }

  while (fsm_pages_.size() < 1 + needed_overflow) {
    const std::uint32_t old_np = disk_.NumPages();
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      auto al = wal_->LogFileAlloc(wal_->ActiveWalTxnId(), old_np, old_np + 1U);
      if (!al.ok()) return Status(al.error());
      if (const Status ws = wal_->FlushTo(al.value()); !ws.ok()) return ws;
    }
    const auto new_fsm = disk_.AllocatePage();
    if (!new_fsm.ok()) return Status(new_fsm.error());
    fsm_pages_.push_back(new_fsm.value());
    if (free_space_.size() <= new_fsm.value().value()) {
      free_space_.resize(new_fsm.value().value() + 1, 0);
    }
  }

  // Write PageId(0)
  {
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      Page old_p0(disk_.PageSize());
      if (disk_.ReadPage(PageId(0), old_p0).ok()) {
        if (const Status us =
                wal_->LogPageUndoIfNeeded(wal_->ActiveWalTxnId(), PageId(0), old_p0.RawData());
            !us.ok()) {
          return us;
        }
      }
    }
    Page p0(disk_.PageSize());
    p0.Reset(PageId(0), PageType::kFreeList);
    SpanWriter w0(p0.Payload());
    const std::uint32_t head_cnt =
        static_cast<std::uint32_t>(std::min(total, head_cap));
    const PageId next_fsm =
        (needed_overflow > 0) ? fsm_pages_[1] : PageId::Invalid();

    if (const Status s = w0.WriteU32(free_list_head_.value()); !s.ok()) return s;
    if (const Status s = w0.WriteU32(free_page_count_); !s.ok()) return s;
    if (const Status s = w0.WriteU32(catalog_root_page_.value()); !s.ok()) return s;
    if (const Status s = w0.WriteU32(next_fsm.value()); !s.ok()) return s;
    if (const Status s = w0.WriteU32(head_cnt); !s.ok()) return s;
    for (std::uint32_t i = 0; i < head_cnt; ++i) {
      if (const Status s = w0.WriteU16(free_space_[i]); !s.ok()) return s;
    }
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      if (const Status fs = p0.FinalizeHeader(); !fs.ok()) return fs;
      auto rlsn = wal_->LogPageRedo(wal_->ActiveWalTxnId(), PageId(0), p0.RawData());
      if (!rlsn.ok()) return Status(rlsn.error());
      p0.SetLsn(rlsn.value());
      if (const Status ws = wal_->FlushTo(rlsn.value()); !ws.ok()) return ws;
    }
    if (const Status s = disk_.WritePage(p0); !s.ok()) return s;
  }

  // Write overflow FSM pages
  std::size_t offset = head_cap;
  for (std::size_t idx = 1; idx < fsm_pages_.size(); ++idx) {
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      Page old_ovf(disk_.PageSize());
      if (disk_.ReadPage(fsm_pages_[idx], old_ovf).ok()) {
        if (const Status us = wal_->LogPageUndoIfNeeded(
                wal_->ActiveWalTxnId(), fsm_pages_[idx], old_ovf.RawData());
            !us.ok()) {
          return us;
        }
      }
    }
    Page ovf(disk_.PageSize());
    ovf.Reset(fsm_pages_[idx], PageType::kFreeList);
    SpanWriter w(ovf.Payload());
    const std::size_t remaining = (offset < total) ? (total - offset) : 0;
    const std::uint32_t cnt = static_cast<std::uint32_t>(std::min(remaining, ovf_cap));
    const PageId next_fsm =
        (idx + 1 < fsm_pages_.size()) ? fsm_pages_[idx + 1] : PageId::Invalid();

    if (const Status s = w.WriteU32(next_fsm.value()); !s.ok()) return s;
    if (const Status s = w.WriteU32(cnt); !s.ok()) return s;
    for (std::uint32_t i = 0; i < cnt; ++i) {
      if (const Status s = w.WriteU16(free_space_[offset + i]); !s.ok()) return s;
    }
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      if (const Status fs = ovf.FinalizeHeader(); !fs.ok()) return fs;
      auto rlsn = wal_->LogPageRedo(wal_->ActiveWalTxnId(), fsm_pages_[idx], ovf.RawData());
      if (!rlsn.ok()) return Status(rlsn.error());
      ovf.SetLsn(rlsn.value());
      if (const Status ws = wal_->FlushTo(rlsn.value()); !ws.ok()) return ws;
    }
    if (const Status s = disk_.WritePage(ovf); !s.ok()) return s;
    offset += cnt;
  }

  return Status::Ok();
}

Result<PageId> PageManager::AllocatePage(PageType type, std::uint16_t initial_free_bytes) {
  std::lock_guard<std::recursive_mutex> lock(*mutex_);
  if (type == PageType::kInvalid || type == PageType::kFreeList) {
    return Result<PageId>::Err(ErrorCode::kInvalidArgument,
                               "cannot allocate page with kInvalid or kFreeList type");
  }

  PageId allocated_id = PageId::Invalid();
  if (free_list_head_.IsValid()) {
    const PageId head = free_list_head_;
    Page free_page(disk_.PageSize());
    if (const Status s = disk_.ReadPage(head, free_page); !s.ok()) {
      return s.error();
    }
    if (free_page.Type() != PageType::kFreeList) {
      return Result<PageId>::Err(ErrorCode::kCorruptedData,
                                      "corrupted free-list page encountered during allocation");
    }
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      if (const Status us =
              wal_->LogPageUndoIfNeeded(wal_->ActiveWalTxnId(), head, free_page.RawData());
          !us.ok()) {
        return us.error();
      }
    }
    BinaryReader r(free_page.Payload());
    const auto next_res = r.ReadU32();
    if (!next_res.ok()) return next_res.error();

    free_list_head_ = PageId(next_res.value());
    if (free_page_count_ > 0) {
      --free_page_count_;
    }
    allocated_id = head;
  } else {
    const std::uint32_t old_np = disk_.NumPages();
    if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
      auto al = wal_->LogFileAlloc(wal_->ActiveWalTxnId(), old_np, old_np + 1U);
      if (!al.ok()) return al.error();
      if (const Status ws = wal_->FlushTo(al.value()); !ws.ok()) return ws.error();
    }
    const auto alloc_res = disk_.AllocatePage();
    if (!alloc_res.ok()) return alloc_res.error();
    allocated_id = alloc_res.value();
  }

  Page page(disk_.PageSize());
  page.Reset(allocated_id, type);
  if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
    if (const Status fs = page.FinalizeHeader(); !fs.ok()) return fs.error();
    auto rlsn = wal_->LogPageRedo(wal_->ActiveWalTxnId(), allocated_id, page.RawData());
    if (!rlsn.ok()) return rlsn.error();
    page.SetLsn(rlsn.value());
    if (const Status ws = wal_->FlushTo(rlsn.value()); !ws.ok()) return ws.error();
  }
  if (const Status s = disk_.WritePage(page); !s.ok()) {
    return s.error();
  }

  if (free_space_.size() <= allocated_id.value()) {
    free_space_.resize(allocated_id.value() + 1, 0);
  }
  free_space_[allocated_id.value()] = initial_free_bytes;

  if (const Status s = PersistMetadata(); !s.ok()) {
    return s.error();
  }
  return allocated_id;
}

Status PageManager::DeallocatePage(PageId page_id) {
  std::lock_guard<std::recursive_mutex> lock(*mutex_);
  if (!page_id.IsValid() || page_id == PageId(0) || page_id.value() >= disk_.NumPages()) {
    return Status::Err(ErrorCode::kOutOfRange, "cannot deallocate invalid or reserved PageId");
  }
  if (std::find(fsm_pages_.begin(), fsm_pages_.end(), page_id) != fsm_pages_.end()) {
    return Status::Err(ErrorCode::kInvalidArgument, "cannot deallocate FSM metadata page");
  }

  Page existing(disk_.PageSize());
  if (const Status s = disk_.ReadPage(page_id, existing); !s.ok()) {
    return s;
  }
  if (existing.Type() == PageType::kFreeList) {
    return Status::Err(ErrorCode::kInvalidArgument, "page is already deallocated");
  }

  Page free_page(disk_.PageSize());
  free_page.Reset(page_id, PageType::kFreeList);
  SpanWriter writer(free_page.Payload());
  if (const Status s = writer.WriteU32(free_list_head_.value()); !s.ok()) {
    return s;
  }
  if (wal_ != nullptr && wal_->HasActiveWalTxn()) {
    if (const Status us =
            wal_->LogPageUndoIfNeeded(wal_->ActiveWalTxnId(), page_id, existing.RawData());
        !us.ok()) {
      return us;
    }
    if (const Status fs = free_page.FinalizeHeader(); !fs.ok()) return fs;
    auto rlsn = wal_->LogPageRedo(wal_->ActiveWalTxnId(), page_id, free_page.RawData());
    if (!rlsn.ok()) return Status(rlsn.error());
    free_page.SetLsn(rlsn.value());
    if (const Status ws = wal_->FlushTo(rlsn.value()); !ws.ok()) return ws;
  }
  if (const Status s = disk_.WritePage(free_page); !s.ok()) {
    return s;
  }

  free_list_head_ = page_id;
  ++free_page_count_;
  if (page_id.value() < free_space_.size()) {
    free_space_[page_id.value()] = 0;
  }
  return PersistMetadata();
}

Status PageManager::UpdateFreeSpace(PageId page_id, std::uint16_t free_bytes) {
  std::lock_guard<std::recursive_mutex> lock(*mutex_);
  if (!page_id.IsValid() || page_id == PageId(0) || page_id.value() >= disk_.NumPages()) {
    return Status::Err(ErrorCode::kOutOfRange, "page_id out of range");
  }
  if (free_space_.size() <= page_id.value()) {
    free_space_.resize(page_id.value() + 1, 0);
  }
  free_space_[page_id.value()] = free_bytes;
  return PersistMetadata();
}

Result<std::uint16_t> PageManager::GetFreeSpace(PageId page_id) const {
  std::lock_guard<std::recursive_mutex> lock(*mutex_);
  if (!page_id.IsValid() || page_id.value() >= free_space_.size()) {
    return Result<std::uint16_t>::Err(ErrorCode::kOutOfRange, "page_id out of range");
  }
  return free_space_[page_id.value()];
}

std::optional<PageId> PageManager::FindPageWithSpace(std::uint16_t needed_bytes) const {
  std::lock_guard<std::recursive_mutex> lock(*mutex_);
  for (std::uint32_t i = 1; i < free_space_.size(); ++i) {
    if (free_space_[i] >= needed_bytes) {
      return PageId(i);
    }
  }
  return std::nullopt;
}

Status PageManager::SetCatalogRootPage(PageId root_page) {
  std::lock_guard<std::recursive_mutex> lock(*mutex_);
  catalog_root_page_ = root_page;
  return PersistMetadata();
}

}  // namespace reltran
