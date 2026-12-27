#include "reltran/slotted_page.hpp"

#include "reltran/checked_math.hpp"
#include "reltran/serialization.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

namespace reltran {

namespace {

std::uint16_t ReadU16LE(std::span<const std::byte> buf, std::size_t off) noexcept {
  return static_cast<std::uint16_t>(
      static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(buf[off])) |
      static_cast<std::uint16_t>(static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(buf[off + 1])) << 8U));
}

void WriteU16LE(std::span<std::byte> buf, std::size_t off, std::uint16_t val) noexcept {
  buf[off] = static_cast<std::byte>(val & 0xFFU);
  buf[off + 1] = static_cast<std::byte>((val >> 8U) & 0xFFU);
}

}  // namespace

SlottedPage SlottedPage::Initialize(Page& page, PageType type) {
  page.SetType(type);
  const auto payload = page.Payload();
  std::fill(payload.begin(), payload.end(), std::byte{0});

  SlottedPage sp(page);
  Header hdr;
  hdr.num_slots = 0;
  hdr.free_space_ptr = static_cast<std::uint16_t>(payload.size());
  hdr.dead_space = 0;
  hdr.flags = 0;
  sp.WriteHeader(hdr);
  return sp;
}

Result<SlottedPage> SlottedPage::Open(Page& page) {
  const auto payload = page.Payload();
  if (payload.size() < kSlottedHeaderSize) {
    return Result<SlottedPage>::Err(ErrorCode::kCorruptedData,
                                    "page payload too small for SlottedPage header");
  }
  SlottedPage sp(page);
  const Header hdr = sp.ReadHeader();
  const std::size_t dir_end =
      static_cast<std::size_t>(kSlottedHeaderSize) +
      static_cast<std::size_t>(hdr.num_slots) * kSlotEntrySize;

  if (dir_end > hdr.free_space_ptr || hdr.free_space_ptr > payload.size()) {
    return Result<SlottedPage>::Err(ErrorCode::kCorruptedData,
                                    "corrupted SlottedPage header bounds");
  }

  for (std::uint16_t i = 0; i < hdr.num_slots; ++i) {
    const Slot s = sp.ReadSlot(i);
    if (s.IsEmpty()) {
      continue;
    }
    if (s.offset < hdr.free_space_ptr ||
        static_cast<std::size_t>(s.offset) + s.length > payload.size()) {
      return Result<SlottedPage>::Err(ErrorCode::kCorruptedData,
                                      "corrupted SlottedPage slot entry bounds");
    }
  }
  return sp;
}

SlottedPage::Header SlottedPage::ReadHeader() const noexcept {
  const auto p = page_->Payload();
  return Header{ReadU16LE(p, 0), ReadU16LE(p, 2), ReadU16LE(p, 4), ReadU16LE(p, 6)};
}

void SlottedPage::WriteHeader(const Header& hdr) noexcept {
  const auto p = page_->Payload();
  WriteU16LE(p, 0, hdr.num_slots);
  WriteU16LE(p, 2, hdr.free_space_ptr);
  WriteU16LE(p, 4, hdr.dead_space);
  WriteU16LE(p, 6, hdr.flags);
}

SlottedPage::Slot SlottedPage::ReadSlot(std::uint16_t idx) const noexcept {
  const std::size_t off = kSlottedHeaderSize + static_cast<std::size_t>(idx) * kSlotEntrySize;
  const auto p = page_->Payload();
  return Slot{ReadU16LE(p, off), ReadU16LE(p, off + 2)};
}

void SlottedPage::WriteSlot(std::uint16_t idx, const Slot& slot) noexcept {
  const std::size_t off = kSlottedHeaderSize + static_cast<std::size_t>(idx) * kSlotEntrySize;
  const auto p = page_->Payload();
  WriteU16LE(p, off, slot.offset);
  WriteU16LE(p, off + 2, slot.length);
}

std::uint16_t SlottedPage::FindReusableSlot(std::uint16_t num_slots) const noexcept {
  for (std::uint16_t i = 0; i < num_slots; ++i) {
    if (ReadSlot(i).IsEmpty()) {
      return i;
    }
  }
  return num_slots;
}

std::uint16_t SlottedPage::NumSlots() const noexcept { return ReadHeader().num_slots; }

std::uint16_t SlottedPage::LiveRecordCount() const noexcept {
  const std::uint16_t n = ReadHeader().num_slots;
  std::uint16_t live = 0;
  for (std::uint16_t i = 0; i < n; ++i) {
    if (!ReadSlot(i).IsEmpty()) {
      ++live;
    }
  }
  return live;
}

std::uint16_t SlottedPage::ContiguousFreeSpace() const noexcept {
  const Header hdr = ReadHeader();
  const std::size_t dir_end =
      kSlottedHeaderSize + static_cast<std::size_t>(hdr.num_slots) * kSlotEntrySize;
  if (hdr.free_space_ptr < dir_end) {
    return 0;
  }
  return static_cast<std::uint16_t>(hdr.free_space_ptr - dir_end);
}

std::uint16_t SlottedPage::TotalFreeSpace() const noexcept {
  const Header hdr = ReadHeader();
  return static_cast<std::uint16_t>(ContiguousFreeSpace() + hdr.dead_space);
}

std::uint16_t SlottedPage::EffectiveFreeSpaceForInsert() const noexcept {
  const Header hdr = ReadHeader();
  const std::uint16_t total = TotalFreeSpace();
  if (FindReusableSlot(hdr.num_slots) < hdr.num_slots) {
    return total;
  }
  return (total >= kSlotEntrySize) ? static_cast<std::uint16_t>(total - kSlotEntrySize) : 0;
}

Result<SlotId> SlottedPage::Insert(std::span<const std::byte> record) {
  if (record.empty()) {
    return Result<SlotId>::Err(ErrorCode::kInvalidArgument, "cannot insert empty record");
  }
  const auto payload = page_->Payload();
  if (record.size() > payload.size() - kSlottedHeaderSize - kSlotEntrySize) {
    return Result<SlotId>::Err(ErrorCode::kOutOfRange, "record exceeds maximum single-page size");
  }

  const std::uint16_t rec_len = static_cast<std::uint16_t>(record.size());
  Header hdr = ReadHeader();
  const std::uint16_t slot_idx = FindReusableSlot(hdr.num_slots);
  const std::uint16_t slot_overhead = (slot_idx == hdr.num_slots) ? kSlotEntrySize : 0;
  const std::size_t needed = static_cast<std::size_t>(rec_len) + slot_overhead;

  if (ContiguousFreeSpace() < needed) {
    if (TotalFreeSpace() < needed) {
      return Result<SlotId>::Err(ErrorCode::kResourceExhausted,
                                 "insufficient free space in SlottedPage");
    }
    if (const Status s = Compact(); !s.ok()) {
      return s.error();
    }
    hdr = ReadHeader();
  }

  const std::uint16_t new_offset = static_cast<std::uint16_t>(hdr.free_space_ptr - rec_len);
  std::copy(record.begin(), record.end(), payload.begin() + new_offset);

  WriteSlot(slot_idx, Slot{new_offset, rec_len});
  if (slot_idx == hdr.num_slots) {
    ++hdr.num_slots;
  }
  hdr.free_space_ptr = new_offset;
  WriteHeader(hdr);
  return SlotId(slot_idx);
}

Result<std::span<const std::byte>> SlottedPage::Get(SlotId slot_id) const {
  const Header hdr = ReadHeader();
  if (!slot_id.IsValid() || slot_id.value() >= hdr.num_slots) {
    return Result<std::span<const std::byte>>::Err(ErrorCode::kOutOfRange, "slot_id out of range");
  }
  const Slot s = ReadSlot(slot_id.value());
  if (s.IsEmpty()) {
    return Result<std::span<const std::byte>>::Err(ErrorCode::kNotFound, "slot is deleted");
  }
  return std::span<const std::byte>(page_->Payload().subspan(s.offset, s.length));
}

Status SlottedPage::Update(SlotId slot_id, std::span<const std::byte> new_record) {
  if (new_record.empty()) {
    return Status::Err(ErrorCode::kInvalidArgument, "cannot update record to empty");
  }
  Header hdr = ReadHeader();
  if (!slot_id.IsValid() || slot_id.value() >= hdr.num_slots) {
    return Status::Err(ErrorCode::kOutOfRange, "slot_id out of range");
  }
  const Slot old_slot = ReadSlot(slot_id.value());
  if (old_slot.IsEmpty()) {
    return Status::Err(ErrorCode::kNotFound, "cannot update deleted slot");
  }

  const auto payload = page_->Payload();
  if (new_record.size() > payload.size() - kSlottedHeaderSize - kSlotEntrySize) {
    return Status::Err(ErrorCode::kOutOfRange, "record exceeds maximum single-page size");
  }

  const std::uint16_t new_len = static_cast<std::uint16_t>(new_record.size());
  if (new_len <= old_slot.length) {
    std::copy(new_record.begin(), new_record.end(), payload.begin() + old_slot.offset);
    const std::uint16_t saved = static_cast<std::uint16_t>(old_slot.length - new_len);
    WriteSlot(slot_id.value(), Slot{old_slot.offset, new_len});
    hdr.dead_space = static_cast<std::uint16_t>(hdr.dead_space + saved);
    WriteHeader(hdr);
    return Status::Ok();
  }

  // Growing record: check if contiguous or total (with old_slot reclaimed) is enough.
  const std::size_t reclaimable = static_cast<std::size_t>(TotalFreeSpace()) + old_slot.length;
  if (reclaimable < new_len) {
    return Status::Err(ErrorCode::kResourceExhausted,
                       "insufficient space in SlottedPage for record growth");
  }

  if (ContiguousFreeSpace() < new_len) {
    // Mark old slot dead, compact, then write new record.
    // Note: if Compact() runs, all other slots remain valid and old_slot's bytes are reclaimed.
    WriteSlot(slot_id.value(), Slot{0, 0});
    hdr.dead_space = static_cast<std::uint16_t>(hdr.dead_space + old_slot.length);
    WriteHeader(hdr);
    if (const Status s = Compact(); !s.ok()) {
      return s;
    }
    hdr = ReadHeader();
  } else {
    hdr.dead_space = static_cast<std::uint16_t>(hdr.dead_space + old_slot.length);
  }

  const std::uint16_t new_offset = static_cast<std::uint16_t>(hdr.free_space_ptr - new_len);
  std::copy(new_record.begin(), new_record.end(), payload.begin() + new_offset);
  WriteSlot(slot_id.value(), Slot{new_offset, new_len});
  hdr.free_space_ptr = new_offset;
  WriteHeader(hdr);
  return Status::Ok();
}

Status SlottedPage::Delete(SlotId slot_id) {
  Header hdr = ReadHeader();
  if (!slot_id.IsValid() || slot_id.value() >= hdr.num_slots) {
    return Status::Err(ErrorCode::kOutOfRange, "slot_id out of range");
  }
  const Slot s = ReadSlot(slot_id.value());
  if (s.IsEmpty()) {
    return Status::Err(ErrorCode::kNotFound, "slot already deleted");
  }

  WriteSlot(slot_id.value(), Slot{0, 0});
  hdr.dead_space = static_cast<std::uint16_t>(hdr.dead_space + s.length);
  WriteHeader(hdr);
  return Status::Ok();
}

Status SlottedPage::Compact() {
  Header hdr = ReadHeader();
  const auto payload = page_->Payload();
  std::vector<std::byte> scratch(payload.size(), std::byte{0});

  std::uint16_t write_ptr = static_cast<std::uint16_t>(payload.size());
  for (std::uint16_t i = 0; i < hdr.num_slots; ++i) {
    const Slot s = ReadSlot(i);
    if (s.IsEmpty()) {
      continue;
    }
    write_ptr = static_cast<std::uint16_t>(write_ptr - s.length);
    std::copy(payload.begin() + s.offset, payload.begin() + s.offset + s.length,
              scratch.begin() + write_ptr);
    WriteSlot(i, Slot{write_ptr, s.length});
  }

  std::copy(scratch.begin() + write_ptr, scratch.end(), payload.begin() + write_ptr);
  const std::size_t dir_end =
      kSlottedHeaderSize + static_cast<std::size_t>(hdr.num_slots) * kSlotEntrySize;
  std::fill(payload.begin() + static_cast<std::ptrdiff_t>(dir_end),
            payload.begin() + write_ptr, std::byte{0});

  hdr.free_space_ptr = write_ptr;
  hdr.dead_space = 0;
  WriteHeader(hdr);
  return Status::Ok();
}

}  // namespace reltran
