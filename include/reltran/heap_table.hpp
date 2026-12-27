#pragma once

#include "reltran/error.hpp"
#include "reltran/page_manager.hpp"
#include "reltran/types.hpp"

#include <cstddef>
#include <functional>
#include <span>
#include <vector>

namespace reltran {

/// Unordered collection of variable-length records stored across a persistent chain
/// of SlottedPage-formatted PageType::kHeap pages.
/// SlotId(0) on each heap page stores the 4-byte little-endian next_page_id.
class HeapTable {
 public:
  /// Creates a new empty HeapTable by allocating its first heap page.
  [[nodiscard]] static Result<HeapTable> Create(PageManager& pm);

  /// Opens an existing HeapTable starting at first_page_id.
  [[nodiscard]] static Result<HeapTable> Open(PageManager& pm, PageId first_page_id);

  [[nodiscard]] Result<RecordId> Insert(std::span<const std::byte> record);
  [[nodiscard]] Result<std::vector<std::byte>> Get(RecordId rid) const;

  /// Updates the record at rid. Returns rid if updated in-place, or a new RecordId if relocated.
  [[nodiscard]] Result<RecordId> Update(RecordId rid, std::span<const std::byte> new_record);

  Status Delete(RecordId rid);

  /// Scans all live records in page/slot order. Return false from callback to stop early.
  Status Scan(
      const std::function<bool(RecordId, std::span<const std::byte>)>& callback) const;

  /// Deallocates all pages owned by this HeapTable.
  Status Drop();

  [[nodiscard]] PageId FirstPageId() const noexcept { return first_page_id_; }
  [[nodiscard]] const std::vector<PageId>& PageIds() const noexcept { return page_ids_; }

 private:
  HeapTable(PageManager& pm, PageId first_page_id, std::vector<PageId> page_ids)
      : pm_(&pm), first_page_id_(first_page_id), page_ids_(std::move(page_ids)) {}

  [[nodiscard]] bool OwnsPage(PageId page_id) const noexcept;
  [[nodiscard]] Result<PageId> AppendNewHeapPage();

  PageManager* pm_;
  PageId first_page_id_;
  std::vector<PageId> page_ids_;
};

}  // namespace reltran
