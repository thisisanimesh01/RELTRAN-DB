#pragma once

#include "reltran/config.hpp"
#include "reltran/error.hpp"
#include "reltran/file_io.hpp"
#include "reltran/page.hpp"
#include "reltran/types.hpp"

#include <cstdint>
#include <filesystem>

namespace reltran {

/// Manages page-aligned disk storage for a single RelTran-DB database file.
/// File layout:
///   [0 .. page_size)           Database file header (zero-padded)
///   [page_size .. ...)         Allocated pages: PageId(i) at (1 + i) * page_size
class DiskManager {
 public:
  static constexpr std::size_t kHeaderEncodedSize = 28;

  DiskManager(const DiskManager&) = delete;
  DiskManager& operator=(const DiskManager&) = delete;
  DiskManager(DiskManager&&) noexcept = default;
  DiskManager& operator=(DiskManager&&) noexcept = default;
  ~DiskManager() = default;

  /// Creates and initializes a new database file with zero allocated pages.
  [[nodiscard]] static Result<DiskManager> Create(const std::filesystem::path& db_path,
                                                  std::uint32_t page_size = kDefaultPageSize);

  /// Opens an existing database file, validating header metadata, checksum, and file size.
  [[nodiscard]] static Result<DiskManager> Open(const std::filesystem::path& db_path);

  /// Allocates a new zero-initialized page on disk and updates the file header.
  [[nodiscard]] Result<PageId> AllocatePage();

  /// Reads and checksum-verifies the page at page_id.
  Status ReadPage(PageId page_id, Page& page) const;

  /// Updates the page checksum and writes the page to disk.
  Status WritePage(Page& page);

  /// Flushes OS buffers for the database file to persistent storage.
  Status Sync();

  /// Closes the underlying database file handle.
  Status Close();

  /// Computes the checked file byte offset for page_id.
  [[nodiscard]] Result<FileOffset> PageOffset(PageId page_id) const;

  [[nodiscard]] std::uint32_t PageSize() const noexcept { return page_size_; }
  [[nodiscard]] std::uint32_t NumPages() const noexcept { return num_pages_; }
  [[nodiscard]] bool IsOpen() const noexcept { return file_.IsOpen(); }

 private:
  DiskManager(FileHandle file, std::uint32_t page_size, std::uint32_t num_pages) noexcept
      : file_(std::move(file)), page_size_(page_size), num_pages_(num_pages) {}

  Status WriteFileHeader();

  FileHandle file_;
  std::uint32_t page_size_{kDefaultPageSize};
  std::uint32_t num_pages_{0};
};

}  // namespace reltran
