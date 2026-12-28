#include "reltran/heap_table.hpp"

#include "reltran/serialization.hpp"
#include "reltran/slotted_page.hpp"

#include <algorithm>
#include <array>

namespace reltran {

namespace {
constexpr SlotId kNextPageSlot(0);

Status WriteNextPageLink(SlottedPage& sp, PageId next_page) {
  std::array<std::byte, 4> buf{};
  SpanWriter w(buf);
  if (const Status s = w.WriteU32(next_page.value()); !s.ok()) return s;
  return sp.Update(kNextPageSlot, buf);
}

Result<PageId> ReadNextPageLink(const SlottedPage& sp) {
  const auto span_res = sp.Get(kNextPageSlot);
  if (!span_res.ok()) return span_res.error();
  BinaryReader r(span_res.value());
  const auto val = r.ReadU32();
  if (!val.ok()) return val.error();
  return PageId(val.value());
}

}  // namespace

Result<HeapTable> HeapTable::Create(BufferPoolManager& bpm) {
  auto guard_res = bpm.NewPage(PageType::kHeap);
  if (!guard_res.ok()) return guard_res.error();
  PageGuard guard = std::move(guard_res.value());
  const PageId first = guard.Id();

  SlottedPage sp = SlottedPage::Initialize(guard.GetPage(), PageType::kHeap);
  std::array<std::byte, 4> next_buf{};
  SpanWriter w(next_buf);
  (void)w.WriteU32(PageId::Invalid().value());
  const auto slot = sp.Insert(next_buf);
  if (!slot.ok() || slot.value() != kNextPageSlot) {
    return Result<HeapTable>::Err(ErrorCode::kInternalError,
                                  "failed to initialize heap page link slot");
  }
  const std::uint16_t free_bytes = sp.EffectiveFreeSpaceForInsert();
  guard.MarkDirty();
  guard.Drop();

  if (const Status s = bpm.PageMgr().UpdateFreeSpace(first, free_bytes); !s.ok()) {
    return s.error();
  }
  return HeapTable(bpm, first, {first});
}

Result<HeapTable> HeapTable::Open(BufferPoolManager& bpm, PageId first_page_id) {
  if (!first_page_id.IsValid()) {
    return Result<HeapTable>::Err(ErrorCode::kInvalidArgument, "invalid first_page_id");
  }

  std::vector<PageId> pages;
  PageId cur = first_page_id;

  while (cur.IsValid()) {
    if (std::find(pages.begin(), pages.end(), cur) != pages.end()) {
      return Result<HeapTable>::Err(ErrorCode::kCorruptedData, "cycle detected in HeapTable pages");
    }
    auto guard_res = bpm.FetchPage(cur);
    if (!guard_res.ok()) return guard_res.error();
    PageGuard guard = std::move(guard_res.value());

    if (guard.GetPage().Type() != PageType::kHeap) {
      return Result<HeapTable>::Err(ErrorCode::kCorruptedData, "expected kHeap page type");
    }
    auto sp_res = SlottedPage::Open(guard.GetPage());
    if (!sp_res.ok()) return sp_res.error();

    const auto next_res = ReadNextPageLink(sp_res.value());
    if (!next_res.ok()) return next_res.error();

    pages.push_back(cur);
    cur = next_res.value();
  }

  return HeapTable(bpm, first_page_id, std::move(pages));
}

bool HeapTable::OwnsPage(PageId page_id) const noexcept {
  return std::find(page_ids_.begin(), page_ids_.end(), page_id) != page_ids_.end();
}

Result<PageId> HeapTable::AppendNewHeapPage() {
  PageId new_pid = PageId::Invalid();
  std::uint16_t free_bytes = 0;
  {
    auto guard_res = bpm_->NewPageWrite(PageType::kHeap);
    if (!guard_res.ok()) return guard_res.error();
    WritePageGuard new_guard = std::move(guard_res.value());
    new_pid = new_guard.Id();

    SlottedPage new_sp = SlottedPage::Initialize(new_guard.GetPage(), PageType::kHeap);
    std::array<std::byte, 4> inv_buf{};
    SpanWriter w(inv_buf);
    (void)w.WriteU32(PageId::Invalid().value());
    const auto slot = new_sp.Insert(inv_buf);
    if (!slot.ok() || slot.value() != kNextPageSlot) {
      return Result<PageId>::Err(ErrorCode::kInternalError, "failed to init new heap page link");
    }
    free_bytes = new_sp.EffectiveFreeSpaceForInsert();
    new_guard.MarkDirty();
  }

  if (const Status s = bpm_->PageMgr().UpdateFreeSpace(new_pid, free_bytes); !s.ok()) {
    return s.error();
  }

  // Link previous tail page to new_pid.
  const PageId tail_pid = page_ids_.back();
  {
    auto tail_guard_res = bpm_->FetchPageWrite(tail_pid);
    if (!tail_guard_res.ok()) return tail_guard_res.error();
    WritePageGuard tail_guard = std::move(tail_guard_res.value());

    auto tail_sp = SlottedPage::Open(tail_guard.GetPage());
    if (!tail_sp.ok()) return tail_sp.error();
    if (const Status s = WriteNextPageLink(tail_sp.value(), new_pid); !s.ok()) return s.error();
    tail_guard.MarkDirty();
  }

  page_ids_.push_back(new_pid);
  return new_pid;
}

Result<RecordId> HeapTable::Insert(std::span<const std::byte> record) {
  if (record.empty()) {
    return Result<RecordId>::Err(ErrorCode::kInvalidArgument, "cannot insert empty record");
  }

  for (auto it = page_ids_.rbegin(); it != page_ids_.rend(); ++it) {
    const PageId pid = *it;
    const auto free_res = bpm_->PageMgr().GetFreeSpace(pid);
    if (free_res.ok() && free_res.value() < record.size()) {
      continue;
    }
    auto guard_res = bpm_->FetchPageWrite(pid);
    if (!guard_res.ok()) return guard_res.error();
    WritePageGuard guard = std::move(guard_res.value());

    auto sp_res = SlottedPage::Open(guard.GetPage());
    if (!sp_res.ok()) return sp_res.error();

    const auto ins = sp_res.value().Insert(record);
    if (ins.ok()) {
      const std::uint16_t free_bytes = sp_res.value().EffectiveFreeSpaceForInsert();
      guard.MarkDirty();
      guard.Drop();
      (void)bpm_->PageMgr().UpdateFreeSpace(pid, free_bytes);
      return RecordId{pid, ins.value()};
    }
    if (ins.error().code() != ErrorCode::kResourceExhausted) {
      return ins.error();
    }
  }

  const auto new_pid_res = AppendNewHeapPage();
  if (!new_pid_res.ok()) return new_pid_res.error();
  const PageId new_pid = new_pid_res.value();

  auto guard_res = bpm_->FetchPageWrite(new_pid);
  if (!guard_res.ok()) return guard_res.error();
  WritePageGuard guard = std::move(guard_res.value());

  auto sp_res = SlottedPage::Open(guard.GetPage());
  if (!sp_res.ok()) return sp_res.error();

  const auto ins = sp_res.value().Insert(record);
  if (!ins.ok()) return ins.error();
  const std::uint16_t free_bytes = sp_res.value().EffectiveFreeSpaceForInsert();
  guard.MarkDirty();
  guard.Drop();

  (void)bpm_->PageMgr().UpdateFreeSpace(new_pid, free_bytes);
  return RecordId{new_pid, ins.value()};
}

Result<std::vector<std::byte>> HeapTable::Get(RecordId rid) const {
  if (!rid.IsValid() || rid.slot_id == kNextPageSlot || !OwnsPage(rid.page_id)) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kOutOfRange, "invalid RecordId");
  }
  auto guard_res = bpm_->FetchPageRead(rid.page_id);
  if (!guard_res.ok()) return guard_res.error();
  ReadPageGuard guard = std::move(guard_res.value());

  auto sp_res = SlottedPage::Open(const_cast<Page&>(guard.GetPage()));
  if (!sp_res.ok()) return sp_res.error();
  const auto span_res = sp_res.value().Get(rid.slot_id);
  if (!span_res.ok()) return span_res.error();
  return std::vector<std::byte>(span_res.value().begin(), span_res.value().end());
}

Result<RecordId> HeapTable::Update(RecordId rid, std::span<const std::byte> new_record) {
  if (!rid.IsValid() || rid.slot_id == kNextPageSlot || !OwnsPage(rid.page_id)) {
    return Result<RecordId>::Err(ErrorCode::kOutOfRange, "invalid RecordId");
  }
  {
    auto guard_res = bpm_->FetchPageWrite(rid.page_id);
    if (!guard_res.ok()) return guard_res.error();
    WritePageGuard guard = std::move(guard_res.value());

    auto sp_res = SlottedPage::Open(guard.GetPage());
    if (!sp_res.ok()) return sp_res.error();

    const Status upd = sp_res.value().Update(rid.slot_id, new_record);
    if (upd.ok()) {
      const std::uint16_t free_bytes = sp_res.value().EffectiveFreeSpaceForInsert();
      guard.MarkDirty();
      guard.Drop();
      (void)bpm_->PageMgr().UpdateFreeSpace(rid.page_id, free_bytes);
      return rid;
    }
    if (upd.code() != ErrorCode::kResourceExhausted) {
      return upd.error();
    }
  }

  // Relocate: insert into another page first, then delete old record.
  const auto new_rid = Insert(new_record);
  if (!new_rid.ok()) return new_rid.error();
  if (const Status s = Delete(rid); !s.ok()) return s.error();
  return new_rid.value();
}

Status HeapTable::Delete(RecordId rid) {
  if (!rid.IsValid() || rid.slot_id == kNextPageSlot || !OwnsPage(rid.page_id)) {
    return Status::Err(ErrorCode::kOutOfRange, "invalid RecordId");
  }
  auto guard_res = bpm_->FetchPageWrite(rid.page_id);
  if (!guard_res.ok()) return Status(guard_res.error());
  WritePageGuard guard = std::move(guard_res.value());

  auto sp_res = SlottedPage::Open(guard.GetPage());
  if (!sp_res.ok()) return Status(sp_res.error());
  if (const Status s = sp_res.value().Delete(rid.slot_id); !s.ok()) return s;

  const std::uint16_t free_bytes = sp_res.value().EffectiveFreeSpaceForInsert();
  guard.MarkDirty();
  guard.Drop();
  return bpm_->PageMgr().UpdateFreeSpace(rid.page_id, free_bytes);
}

Status HeapTable::Scan(
    const std::function<bool(RecordId, std::span<const std::byte>)>& callback) const {
  for (const PageId pid : page_ids_) {
    auto guard_res = bpm_->FetchPageRead(pid);
    if (!guard_res.ok()) return Status(guard_res.error());
    ReadPageGuard guard = std::move(guard_res.value());

    auto sp_res = SlottedPage::Open(const_cast<Page&>(guard.GetPage()));
    if (!sp_res.ok()) return Status(sp_res.error());
    const auto& sp = sp_res.value();

    const std::uint16_t num_slots = sp.NumSlots();
    for (std::uint16_t slot = 1; slot < num_slots; ++slot) {
      const auto rec = sp.Get(SlotId(slot));
      if (rec.ok()) {
        if (!callback(RecordId{pid, SlotId(slot)}, rec.value())) {
          return Status::Ok();
        }
      } else if (rec.error().code() != ErrorCode::kNotFound) {
        return Status(rec.error());
      }
    }
  }
  return Status::Ok();
}

Status HeapTable::Drop() {
  for (const PageId pid : page_ids_) {
    if (const Status s = bpm_->DeletePage(pid); !s.ok()) {
      return s;
    }
  }
  page_ids_.clear();
  first_page_id_ = PageId::Invalid();
  return Status::Ok();
}

}  // namespace reltran
