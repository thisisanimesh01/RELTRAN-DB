#pragma once

#include "reltran/error.hpp"
#include "reltran/page.hpp"
#include "reltran/types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace reltran {

/// Manages variable-length records inside a Page's payload using a slotted-page layout.
/// Layout within Page::Payload():
///   [0..2)   num_slots (uint16_t)
///   [2..4)   free_space_ptr (uint16_t)
///   [4..6)   dead_space (uint16_t)
///   [6..8)   flags (uint16_t)
///   [8 .. 8 + 4*num_slots)  Slot directory: (offset: uint16_t, length: uint16_t)
///   [free_space_ptr .. payload_size)  Packed variable-length record bytes
class SlottedPage {
 public:
  static constexpr std::uint16_t kSlottedHeaderSize = 8;
  static constexpr std::uint16_t kSlotEntrySize = 4;

  /// Initializes an empty slotted page over page.Payload() and sets page type.
  static SlottedPage Initialize(Page& page, PageType type = PageType::kHeap);

  /// Wraps an existing Page after validating its slotted-page directory invariants.
  [[nodiscard]] static Result<SlottedPage> Open(Page& page);

  /// Inserts a variable-length record, compacting dead space automatically if needed.
  [[nodiscard]] Result<SlotId> Insert(std::span<const std::byte> record);

  /// Reads a live record by SlotId.
  [[nodiscard]] Result<std::span<const std::byte>> Get(SlotId slot_id) const;

  /// Updates an existing record in-place or via relocation/compaction.
  /// Leaves the existing record untouched if the page lacks space.
  Status Update(SlotId slot_id, std::span<const std::byte> new_record);

  /// Marks a slot as deleted and accounts its bytes as reclaimable dead space.
  Status Delete(SlotId slot_id);

  /// Compacts live records to eliminate dead space while preserving live SlotIds.
  Status Compact();

  [[nodiscard]] std::uint16_t NumSlots() const noexcept;
  [[nodiscard]] std::uint16_t LiveRecordCount() const noexcept;
  [[nodiscard]] std::uint16_t ContiguousFreeSpace() const noexcept;
  [[nodiscard]] std::uint16_t TotalFreeSpace() const noexcept;
  [[nodiscard]] std::uint16_t EffectiveFreeSpaceForInsert() const noexcept;

 private:
  explicit SlottedPage(Page& page) noexcept : page_(&page) {}

  struct Header {
    std::uint16_t num_slots{0};
    std::uint16_t free_space_ptr{0};
    std::uint16_t dead_space{0};
    std::uint16_t flags{0};
  };

  struct Slot {
    std::uint16_t offset{0};
    std::uint16_t length{0};

    [[nodiscard]] constexpr bool IsEmpty() const noexcept { return offset == 0 && length == 0; }
  };

  [[nodiscard]] Header ReadHeader() const noexcept;
  void WriteHeader(const Header& hdr) noexcept;
  [[nodiscard]] Slot ReadSlot(std::uint16_t idx) const noexcept;
  void WriteSlot(std::uint16_t idx, const Slot& slot) noexcept;
  [[nodiscard]] std::uint16_t FindReusableSlot(std::uint16_t num_slots) const noexcept;

  Page* page_;
};

}  // namespace reltran
