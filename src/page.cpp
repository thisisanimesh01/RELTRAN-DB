#include "reltran/page.hpp"

#include "reltran/checksum.hpp"
#include "reltran/serialization.hpp"

#include <algorithm>
#include <array>

namespace reltran {

Page::Page(std::uint32_t page_size) : data_(page_size, std::byte{0}) {}

void Page::Reset(PageId id, PageType type) {
  std::fill(data_.begin(), data_.end(), std::byte{0});
  page_id_ = id;
  lsn_ = Lsn(0);
  page_type_ = type;
  flags_ = 0;
  free_space_offset_ = static_cast<std::uint16_t>(kHeaderSize);
}

std::uint32_t Page::ComputeChecksum() const noexcept {
  const auto prefix = std::span<const std::byte>(data_).subspan(0, 20);
  const auto suffix = std::span<const std::byte>(data_).subspan(kHeaderSize);
  const std::uint32_t crc = Crc32c(prefix);
  return Crc32cExtend(crc, suffix);
}

Status Page::FinalizeHeader() {
  if (data_.size() < kHeaderSize) {
    return Status::Err(ErrorCode::kInvalidArgument, "page buffer smaller than header");
  }
  if (!page_id_.IsValid()) {
    return Status::Err(ErrorCode::kInvalidArgument, "cannot finalize page with invalid PageId");
  }

  SpanWriter writer(std::span<std::byte>(data_).subspan(0, kHeaderSize));
  if (const Status s = writer.WriteU32(page_id_.value()); !s.ok()) return s;
  if (const Status s = writer.WriteU64(lsn_.value()); !s.ok()) return s;
  if (const Status s = writer.WriteU8(static_cast<std::uint8_t>(page_type_)); !s.ok()) return s;
  if (const Status s = writer.WriteU8(flags_); !s.ok()) return s;
  if (const Status s = writer.WriteU16(free_space_offset_); !s.ok()) return s;
  if (const Status s = writer.WriteU32(0U); !s.ok()) return s;

  const std::uint32_t crc = ComputeChecksum();
  return writer.WriteU32(crc);
}

Status Page::ValidateAndLoadHeader(PageId expected_id) {
  if (data_.size() < kHeaderSize) {
    return Status::Err(ErrorCode::kCorruptedData, "page buffer smaller than header");
  }

  BinaryReader reader(std::span<const std::byte>(data_).subspan(0, kHeaderSize));
  const auto pid = reader.ReadU32();
  if (!pid.ok()) return Status(pid.error());
  const auto lsn = reader.ReadU64();
  if (!lsn.ok()) return Status(lsn.error());
  const auto ptype = reader.ReadU8();
  if (!ptype.ok()) return Status(ptype.error());
  const auto flags = reader.ReadU8();
  if (!flags.ok()) return Status(flags.error());
  const auto free_off = reader.ReadU16();
  if (!free_off.ok()) return Status(free_off.error());
  const auto reserved = reader.ReadU32();
  if (!reserved.ok()) return Status(reserved.error());
  const auto stored_crc = reader.ReadU32();
  if (!stored_crc.ok()) return Status(stored_crc.error());

  const std::uint32_t computed_crc = ComputeChecksum();
  if (stored_crc.value() != computed_crc) {
    return Status::Err(ErrorCode::kChecksumMismatch, "page checksum mismatch");
  }

  const PageId loaded_id(pid.value());
  if (expected_id.IsValid() && loaded_id != expected_id) {
    return Status::Err(ErrorCode::kCorruptedData, "page ID mismatch on disk");
  }
  if (ptype.value() == static_cast<std::uint8_t>(PageType::kInvalid) ||
      ptype.value() > static_cast<std::uint8_t>(PageType::kFreeList)) {
    return Status::Err(ErrorCode::kCorruptedData, "invalid page_type in page header");
  }
  if (free_off.value() < kHeaderSize || free_off.value() > data_.size()) {
    return Status::Err(ErrorCode::kCorruptedData, "page free_space_offset out of bounds");
  }

  page_id_ = loaded_id;
  lsn_ = Lsn(lsn.value());
  page_type_ = static_cast<PageType>(ptype.value());
  flags_ = flags.value();
  free_space_offset_ = free_off.value();
  return Status::Ok();
}

}  // namespace reltran
