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

Result<HeapTable> HeapTable::Create(PageManager& pm) {
  const auto pid_res = pm.AllocatePage(PageType::kHeap);
  if (!pid_res.ok()) return pid_res.error();
  const PageId first = pid_res.value();

  Page page(pm.PageSize());
  page.Reset(first, PageType::kHeap);
  SlottedPage sp = SlottedPage::Initialize(page, PageType::kHeap);
  std::array<std::byte, 4> next_buf{};
  SpanWriter w(next_buf);
  (void)w.WriteU32(PageId::Invalid().value());
  const auto slot = sp.Insert(next_buf);
  if (!slot.ok() || slot.value() != kNextPageSlot) {
    return Result<HeapTable>::Err(ErrorCode::kInternalError,
                                  "failed to initialize heap page link slot");
  }
  if (const Status s = pm.Disk().WritePage(page); !s.ok()) return s.error();
  if (const Status s = pm.UpdateFreeSpace(first, sp.EffectiveFreeSpaceForInsert()); !s.ok()) {
    return s.error();
  }

  return HeapTable(pm, first, {first});
}

Result<HeapTable> HeapTable::Open(PageManager& pm, PageId first_page_id) {
  if (!first_page_id.IsValid()) {
    return Result<HeapTable>::Err(ErrorCode::kInvalidArgument, "invalid first_page_id");
  }

  std::vector<PageId> pages;
  PageId cur = first_page_id;
  Page page(pm.PageSize());

  while (cur.IsValid()) {
    if (std::find(pages.begin(), pages.end(), cur) != pages.end()) {
      return Result<HeapTable>::Err(ErrorCode::kCorruptedData, "cycle detected in HeapTable pages");
    }
    if (const Status s = pm.Disk().ReadPage(cur, page); !s.ok()) return s.error();
    if (page.Type() != PageType::kHeap) {
      return Result<HeapTable>::Err(ErrorCode::kCorruptedData, "expected kHeap page type");
    }
    auto sp_res = SlottedPage::Open(page);
    if (!sp_res.ok()) return sp_res.error();

    const auto next_res = ReadNextPageLink(sp_res.value());
    if (!next_res.ok()) return next_res.error();

    pages.push_back(cur);
    cur = next_res.value();
  }

  return HeapTable(pm, first_page_id, std::move(pages));
}

bool HeapTable::OwnsPage(PageId page_id) const noexcept {
  return std::find(page_ids_.begin(), page_ids_.end(), page_id) != page_ids_.end();
}

Result<PageId> HeapTable::AppendNewHeapPage() {
  const auto new_pid_res = pm_->AllocatePage(PageType::kHeap);
  if (!new_pid_res.ok()) return new_pid_res.error();
  const PageId new_pid = new_pid_res.value();

  Page new_page(pm_->PageSize());
  new_page.Reset(new_pid, PageType::kHeap);
  SlottedPage new_sp = SlottedPage::Initialize(new_page, PageType::kHeap);
  std::array<std::byte, 4> inv_buf{};
  SpanWriter w(inv_buf);
  (void)w.WriteU32(PageId::Invalid().value());
  const auto slot = new_sp.Insert(inv_buf);
  if (!slot.ok() || slot.value() != kNextPageSlot) {
    return Result<PageId>::Err(ErrorCode::kInternalError, "failed to init new heap page link");
  }
  if (const Status s = pm_->Disk().WritePage(new_page); !s.ok()) return s.error();
  if (const Status s = pm_->UpdateFreeSpace(new_pid, new_sp.EffectiveFreeSpaceForInsert());
      !s.ok()) {
    return s.error();
  }

  // Link previous tail page to new_pid.
  const PageId tail_pid = page_ids_.back();
  Page tail_page(pm_->PageSize());
  if (const Status s = pm_->Disk().ReadPage(tail_pid, tail_page); !s.ok()) return s.error();
  auto tail_sp = SlottedPage::Open(tail_page);
  if (!tail_sp.ok()) return tail_sp.error();
  if (const Status s = WriteNextPageLink(tail_sp.value(), new_pid); !s.ok()) return s.error();
  if (const Status s = pm_->Disk().WritePage(tail_page); !s.ok()) return s.error();

  page_ids_.push_back(new_pid);
  return new_pid;
}

Result<RecordId> HeapTable::Insert(std::span<const std::byte> record) {
  if (record.empty()) {
    return Result<RecordId>::Err(ErrorCode::kInvalidArgument, "cannot insert empty record");
  }

  Page page(pm_->PageSize());
  // Try existing pages (starting from tail, then earlier pages).
  for (auto it = page_ids_.rbegin(); it != page_ids_.rend(); ++it) {
    const PageId pid = *it;
    const auto free_res = pm_->GetFreeSpace(pid);
    if (free_res.ok() && free_res.value() < record.size()) {
      continue;
    }
    if (const Status s = pm_->Disk().ReadPage(pid, page); !s.ok()) return s.error();
    auto sp_res = SlottedPage::Open(page);
    if (!sp_res.ok()) return sp_res.error();

    const auto ins = sp_res.value().Insert(record);
    if (ins.ok()) {
      if (const Status s = pm_->Disk().WritePage(page); !s.ok()) return s.error();
      (void)pm_->UpdateFreeSpace(pid, sp_res.value().EffectiveFreeSpaceForInsert());
      return RecordId{pid, ins.value()};
    }
    if (ins.error().code() != ErrorCode::kResourceExhausted) {
      return ins.error();
    }
  }

  const auto new_pid_res = AppendNewHeapPage();
  if (!new_pid_res.ok()) return new_pid_res.error();
  const PageId new_pid = new_pid_res.value();

  if (const Status s = pm_->Disk().ReadPage(new_pid, page); !s.ok()) return s.error();
  auto sp_res = SlottedPage::Open(page);
  if (!sp_res.ok()) return sp_res.error();

  const auto ins = sp_res.value().Insert(record);
  if (!ins.ok()) return ins.error();
  if (const Status s = pm_->Disk().WritePage(page); !s.ok()) return s.error();
  (void)pm_->UpdateFreeSpace(new_pid, sp_res.value().EffectiveFreeSpaceForInsert());
  return RecordId{new_pid, ins.value()};
}

Result<std::vector<std::byte>> HeapTable::Get(RecordId rid) const {
  if (!rid.IsValid() || rid.slot_id == kNextPageSlot || !OwnsPage(rid.page_id)) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kOutOfRange, "invalid RecordId");
  }
  Page page(pm_->PageSize());
  if (const Status s = pm_->Disk().ReadPage(rid.page_id, page); !s.ok()) return s.error();
  auto sp_res = SlottedPage::Open(page);
  if (!sp_res.ok()) return sp_res.error();
  const auto span_res = sp_res.value().Get(rid.slot_id);
  if (!span_res.ok()) return span_res.error();
  return std::vector<std::byte>(span_res.value().begin(), span_res.value().end());
}

Result<RecordId> HeapTable::Update(RecordId rid, std::span<const std::byte> new_record) {
  if (!rid.IsValid() || rid.slot_id == kNextPageSlot || !OwnsPage(rid.page_id)) {
    return Result<RecordId>::Err(ErrorCode::kOutOfRange, "invalid RecordId");
  }
  Page page(pm_->PageSize());
  if (const Status s = pm_->Disk().ReadPage(rid.page_id, page); !s.ok()) return s.error();
  auto sp_res = SlottedPage::Open(page);
  if (!sp_res.ok()) return sp_res.error();

  const Status upd = sp_res.value().Update(rid.slot_id, new_record);
  if (upd.ok()) {
    if (const Status s = pm_->Disk().WritePage(page); !s.ok()) return s.error();
    (void)pm_->UpdateFreeSpace(rid.page_id, sp_res.value().EffectiveFreeSpaceForInsert());
    return rid;
  }
  if (upd.code() != ErrorCode::kResourceExhausted) {
    return upd.error();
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
  Page page(pm_->PageSize());
  if (const Status s = pm_->Disk().ReadPage(rid.page_id, page); !s.ok()) return s;
  auto sp_res = SlottedPage::Open(page);
  if (!sp_res.ok()) return Status(sp_res.error());
  if (const Status s = sp_res.value().Delete(rid.slot_id); !s.ok()) return s;
  if (const Status s = pm_->Disk().WritePage(page); !s.ok()) return s;
  return pm_->UpdateFreeSpace(rid.page_id, sp_res.value().EffectiveFreeSpaceForInsert());
}

Status HeapTable::Scan(
    const std::function<bool(RecordId, std::span<const std::byte>)>& callback) const {
  Page page(pm_->PageSize());
  for (const PageId pid : page_ids_) {
    if (const Status s = pm_->Disk().ReadPage(pid, page); !s.ok()) return s;
    auto sp_res = SlottedPage::Open(page);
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
    if (const Status s = pm_->DeallocatePage(pid); !s.ok()) {
      return s;
    }
  }
  page_ids_.clear();
  first_page_id_ = PageId::Invalid();
  return Status::Ok();
}

}  // namespace reltran
