#include "reltran/disk_manager.hpp"

#include "reltran/checked_math.hpp"
#include "reltran/checksum.hpp"
#include "reltran/serialization.hpp"

#include <bit>
#include <chrono>
#include <limits>
#include <random>
#include <vector>

namespace reltran {

namespace {

std::uint64_t GenerateDbIdentity() {
  std::random_device rd;
  const std::uint64_t r1 = static_cast<std::uint64_t>(rd());
  const std::uint64_t r2 = static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
  const std::uint64_t id = (r1 << 32U) ^ r2;
  return (id == 0ULL) ? 1ULL : id;
}

Status ValidatePageSize(std::uint32_t page_size) {
  if (page_size < kMinPageSize || page_size > kMaxPageSize) {
    return Status::Err(ErrorCode::kInvalidArgument, "page_size out of supported range");
  }
  if (!std::has_single_bit(page_size)) {
    return Status::Err(ErrorCode::kInvalidArgument, "page_size must be a power of two");
  }
  return Status::Ok();
}

}  // namespace

Result<DiskManager> DiskManager::Create(const std::filesystem::path& db_path,
                                        std::uint32_t page_size) {
  if (const Status s = ValidatePageSize(page_size); !s.ok()) {
    return s.error();
  }
  auto file_res = FileHandle::Create(db_path, false);
  if (!file_res.ok()) {
    return file_res.error();
  }
  if (const Status ls = file_res.value().TryLockExclusive(); !ls.ok()) {
    return ls.error();
  }

  DiskManager dm(db_path, std::move(file_res.value()), page_size, 0, GenerateDbIdentity());
  if (const Status s = dm.WriteFileHeader(true); !s.ok()) {
    return s.error();
  }
  if (const Status s = dm.Sync(); !s.ok()) {
    return s.error();
  }
  return dm;
}

Result<DiskManager> DiskManager::Open(const std::filesystem::path& db_path) {
  auto file_res = FileHandle::Open(db_path, false);
  if (!file_res.ok()) {
    return file_res.error();
  }
  FileHandle file = std::move(file_res.value());
  if (const Status ls = file.TryLockExclusive(); !ls.ok()) {
    return ls.error();
  }

  const auto size_res = file.Size();
  if (!size_res.ok()) {
    return size_res.error();
  }
  if (size_res.value() < kHeaderEncodedSize) {
    return Result<DiskManager>::Err(ErrorCode::kCorruptedData,
                                    "database file is truncated (smaller than header)");
  }

  std::vector<std::byte> header_buf(kHeaderEncodedSize);
  if (const Status s = file.ReadExact(FileOffset(0), header_buf); !s.ok()) {
    return s.error();
  }

  BinaryReader reader(header_buf);
  const auto meta_res = FileMetadata::Decode(reader);
  if (!meta_res.ok()) {
    return meta_res.error();
  }
  const auto page_size_res = reader.ReadU32();
  if (!page_size_res.ok()) return page_size_res.error();
  const auto num_pages_res = reader.ReadU32();
  if (!num_pages_res.ok()) return num_pages_res.error();
  const auto stored_crc_res = reader.ReadU32();
  if (!stored_crc_res.ok()) return stored_crc_res.error();

  const std::uint32_t computed_crc =
      Crc32c(std::span<const std::byte>(header_buf).subspan(0, kHeaderEncodedSize - 4));
  if (stored_crc_res.value() != computed_crc) {
    return Result<DiskManager>::Err(ErrorCode::kChecksumMismatch,
                                    "database file header checksum mismatch");
  }

  const std::uint32_t page_size = page_size_res.value();
  if (const Status s = ValidatePageSize(page_size); !s.ok()) {
    return Result<DiskManager>::Err(ErrorCode::kCorruptedData,
                                    "invalid page_size in database file header");
  }

  const std::uint32_t num_pages = num_pages_res.value();
  const auto total_pages = CheckedAdd<std::uint64_t>(1ULL, num_pages);
  if (!total_pages.ok()) return total_pages.error();
  const auto expected_min_size = CheckedMul<std::uint64_t>(total_pages.value(), page_size);
  if (!expected_min_size.ok()) return expected_min_size.error();

  if (size_res.value() < expected_min_size.value()) {
    return Result<DiskManager>::Err(ErrorCode::kCorruptedData,
                                    "database file is truncated relative to num_pages");
  }

  std::uint64_t db_identity = 0;
  if (size_res.value() >= kHeaderEncodedSize + 12U) {
    std::vector<std::byte> id_buf(12U);
    if (file.ReadExact(FileOffset(kHeaderEncodedSize), id_buf).ok()) {
      BinaryReader ir(id_buf);
      const auto id_val = ir.ReadU64();
      const auto id_crc = ir.ReadU32();
      if (id_val.ok() && id_crc.ok() &&
          Crc32c(std::span<const std::byte>(id_buf).first(8)) == id_crc.value()) {
        db_identity = id_val.value();
      }
    }
  }

  return DiskManager(db_path, std::move(file), page_size, num_pages, db_identity);
}

Status DiskManager::WriteFileHeader(bool full_page_zero) {
  const std::size_t write_len = full_page_zero ? page_size_ : (kHeaderEncodedSize + 12U);
  std::vector<std::byte> buf(write_len, std::byte{0});
  SpanWriter writer(std::span<std::byte>(buf).subspan(0, kHeaderEncodedSize));

  FileMetadata meta;
  if (const Status s = meta.Encode(writer); !s.ok()) return s;
  if (const Status s = writer.WriteU32(page_size_); !s.ok()) return s;
  if (const Status s = writer.WriteU32(num_pages_); !s.ok()) return s;

  const std::uint32_t crc =
      Crc32c(std::span<const std::byte>(buf).subspan(0, kHeaderEncodedSize - 4));
  if (const Status s = writer.WriteU32(crc); !s.ok()) return s;

  SpanWriter id_writer(std::span<std::byte>(buf).subspan(kHeaderEncodedSize, 12U));
  if (const Status s = id_writer.WriteU64(db_identity_); !s.ok()) return s;
  const std::uint32_t id_crc =
      Crc32c(std::span<const std::byte>(buf).subspan(kHeaderEncodedSize, 8));
  if (const Status s = id_writer.WriteU32(id_crc); !s.ok()) return s;

  return file_.WriteExact(FileOffset(0), buf);
}

Status DiskManager::EnsurePageCount(std::uint32_t min_num_pages) {
  if (min_num_pages <= num_pages_) return Status::Ok();
  const std::uint64_t target_size =
      (1ULL + static_cast<std::uint64_t>(min_num_pages)) * page_size_;
  const auto cur_size = file_.Size();
  if (!cur_size.ok()) return Status(cur_size.error());
  if (cur_size.value() < target_size) {
    if (const Status ts = file_.Truncate(target_size); !ts.ok()) return ts;
  }
  num_pages_ = min_num_pages;
  return WriteFileHeader(false);
}

Status DiskManager::TruncatePages(std::uint32_t target_num_pages) {
  if (target_num_pages >= num_pages_) return Status::Ok();
  num_pages_ = target_num_pages;
  if (const Status hs = WriteFileHeader(false); !hs.ok()) return hs;
  const std::uint64_t target_size =
      (1ULL + static_cast<std::uint64_t>(target_num_pages)) * page_size_;
  return file_.Truncate(target_size);
}

Result<FileOffset> DiskManager::PageOffset(PageId page_id) const {
  if (!page_id.IsValid()) {
    return Result<FileOffset>::Err(ErrorCode::kInvalidArgument, "invalid PageId");
  }
  const auto page_index = CheckedAdd<std::uint64_t>(1ULL, page_id.value());
  if (!page_index.ok()) return page_index.error();
  const auto byte_offset = CheckedMul<std::uint64_t>(page_index.value(), page_size_);
  if (!byte_offset.ok()) return byte_offset.error();
  return FileOffset(byte_offset.value());
}

Result<PageId> DiskManager::AllocatePage() {
  if (!file_.IsOpen()) {
    return Result<PageId>::Err(ErrorCode::kInvalidArgument, "database file is closed");
  }
  if (num_pages_ >= std::numeric_limits<std::uint32_t>::max() - 1U) {
    return Result<PageId>::Err(ErrorCode::kResourceExhausted, "maximum page count reached");
  }

  const PageId new_id(num_pages_);
  const auto offset_res = PageOffset(new_id);
  if (!offset_res.ok()) return offset_res.error();

  Page blank(page_size_);
  blank.Reset(new_id, PageType::kRaw);
  if (const Status s = blank.FinalizeHeader(); !s.ok()) {
    return s.error();
  }
  if (const Status s = file_.WriteExact(offset_res.value(), blank.RawData()); !s.ok()) {
    return s.error();
  }

  ++num_pages_;
  if (const Status s = WriteFileHeader(); !s.ok()) {
    --num_pages_;
    return s.error();
  }
  return new_id;
}

Status DiskManager::ReadPage(PageId page_id, Page& page) const {
  if (!file_.IsOpen()) {
    return Status::Err(ErrorCode::kInvalidArgument, "database file is closed");
  }
  if (!page_id.IsValid() || page_id.value() >= num_pages_) {
    return Status::Err(ErrorCode::kOutOfRange, "page_id out of allocated range");
  }
  if (page.Size() != page_size_) {
    return Status::Err(ErrorCode::kInvalidArgument, "page buffer size does not match page_size");
  }

  const auto offset_res = PageOffset(page_id);
  if (!offset_res.ok()) return Status(offset_res.error());

  if (const Status s = file_.ReadExact(offset_res.value(), page.RawData()); !s.ok()) {
    return s;
  }
  return page.ValidateAndLoadHeader(page_id);
}

Status DiskManager::WritePage(Page& page) {
  if (!file_.IsOpen()) {
    return Status::Err(ErrorCode::kInvalidArgument, "database file is closed");
  }
  if (!page.Id().IsValid() || page.Id().value() >= num_pages_) {
    return Status::Err(ErrorCode::kOutOfRange, "page_id out of allocated range");
  }
  if (page.Size() != page_size_) {
    return Status::Err(ErrorCode::kInvalidArgument, "page buffer size does not match page_size");
  }

  if (const Status s = page.FinalizeHeader(); !s.ok()) {
    return s;
  }
  const auto offset_res = PageOffset(page.Id());
  if (!offset_res.ok()) return Status(offset_res.error());

  return file_.WriteExact(offset_res.value(), page.RawData());
}

Status DiskManager::Sync() { return file_.Sync(); }

Status DiskManager::Close() { return file_.Close(); }

}  // namespace reltran
