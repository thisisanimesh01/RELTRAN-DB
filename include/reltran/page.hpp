#pragma once

#include "reltran/config.hpp"
#include "reltran/error.hpp"
#include "reltran/types.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace reltran {

enum class PageType : std::uint8_t {
  kInvalid = 0,
  kRaw = 1,
  kHeap = 2,
  kBTreeInternal = 3,
  kBTreeLeaf = 4,
  kFreeList = 5,
};

/// Fixed-size in-memory representation of a database disk page.
/// Layout (little-endian):
///   [0..4)   page_id (uint32_t)
///   [4..12)  lsn (uint64_t)
///   [12..13) page_type (uint8_t)
///   [13..14) flags (uint8_t)
///   [14..16) free_space_offset (uint16_t)
///   [16..20) reserved (uint32_t)
///   [20..24) checksum (uint32_t, CRC32C over [0..20) + [24..page_size))
///   [24..page_size) payload
class Page {
 public:
  static constexpr std::size_t kHeaderSize = 24;

  explicit Page(std::uint32_t page_size = kDefaultPageSize);

  void Reset(PageId id, PageType type = PageType::kRaw);

  [[nodiscard]] PageId Id() const noexcept { return page_id_; }
  [[nodiscard]] Lsn PageLsn() const noexcept { return lsn_; }
  [[nodiscard]] PageType Type() const noexcept { return page_type_; }
  [[nodiscard]] std::uint8_t Flags() const noexcept { return flags_; }
  [[nodiscard]] std::uint16_t FreeSpaceOffset() const noexcept { return free_space_offset_; }
  [[nodiscard]] std::uint32_t Size() const noexcept {
    return static_cast<std::uint32_t>(data_.size());
  }

  void SetLsn(Lsn lsn) noexcept { lsn_ = lsn; }
  void SetType(PageType type) noexcept { page_type_ = type; }
  void SetFlags(std::uint8_t flags) noexcept { flags_ = flags; }
  void SetFreeSpaceOffset(std::uint16_t offset) noexcept { free_space_offset_ = offset; }

  [[nodiscard]] std::span<std::byte> Payload() noexcept {
    return std::span<std::byte>(data_).subspan(kHeaderSize);
  }
  [[nodiscard]] std::span<const std::byte> Payload() const noexcept {
    return std::span<const std::byte>(data_).subspan(kHeaderSize);
  }

  [[nodiscard]] std::span<std::byte> RawData() noexcept { return data_; }
  [[nodiscard]] std::span<const std::byte> RawData() const noexcept { return data_; }

  /// Serializes the page header into data_[0..24) and updates the CRC32C checksum.
  Status FinalizeHeader();

  /// Deserializes and validates the page header and CRC32C checksum against expected_id.
  Status ValidateAndLoadHeader(PageId expected_id);

 private:
  [[nodiscard]] std::uint32_t ComputeChecksum() const noexcept;

  std::vector<std::byte> data_;
  PageId page_id_{PageId::Invalid()};
  Lsn lsn_{0};
  PageType page_type_{PageType::kInvalid};
  std::uint8_t flags_{0};
  std::uint16_t free_space_offset_{static_cast<std::uint16_t>(kHeaderSize)};
};

}  // namespace reltran
