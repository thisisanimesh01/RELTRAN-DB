#pragma once

#include "reltran/disk_manager.hpp"
#include "reltran/error.hpp"
#include "reltran/page.hpp"
#include "reltran/types.hpp"
#include "reltran/wal.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace reltran {

/// Manages persistent page allocation, deallocation (free-list reuse), and a
/// persistent Free-Space Map (FSM) on top of DiskManager.
/// PageId(0) is reserved as the Space Management Header + initial FSM chunk.
class PageManager {
 public:
  explicit PageManager(DiskManager disk) noexcept
      : disk_(std::move(disk)), mutex_(std::make_unique<std::recursive_mutex>()) {}

  /// Initializes space management on a freshly created DiskManager (allocates PageId(0)).
  /// If the underlying DiskManager already has pages, loads existing space metadata.
  [[nodiscard]] static Result<PageManager> Initialize(DiskManager disk);

  /// Allocates a page of the given type, reusing a freed page if available.
  [[nodiscard]] Result<PageId> AllocatePage(PageType type, std::uint16_t initial_free_bytes = 0);

  /// Deallocates a previously allocated data page and pushes it onto the persistent free list.
  Status DeallocatePage(PageId page_id);

  /// Updates the tracked free-space byte count for page_id and persists the FSM entry.
  Status UpdateFreeSpace(PageId page_id, std::uint16_t free_bytes);

  /// Returns the tracked free bytes for page_id.
  [[nodiscard]] Result<std::uint16_t> GetFreeSpace(PageId page_id) const;

  /// Finds the first data page with at least needed_bytes of free space.
  [[nodiscard]] std::optional<PageId> FindPageWithSpace(std::uint16_t needed_bytes) const;

  [[nodiscard]] PageId CatalogRootPage() const noexcept {
    std::lock_guard<std::recursive_mutex> lock(*mutex_);
    return catalog_root_page_;
  }
  Status SetCatalogRootPage(PageId root_page);

  [[nodiscard]] std::uint32_t FreePageCount() const noexcept {
    std::lock_guard<std::recursive_mutex> lock(*mutex_);
    return free_page_count_;
  }
  [[nodiscard]] std::uint32_t TotalPages() const noexcept {
    std::lock_guard<std::recursive_mutex> lock(*mutex_);
    return disk_.NumPages();
  }
  [[nodiscard]] std::uint32_t PageSize() const noexcept { return disk_.PageSize(); }

  [[nodiscard]] DiskManager& Disk() noexcept { return disk_; }
  [[nodiscard]] const DiskManager& Disk() const noexcept { return disk_; }

  Status Sync() {
    std::lock_guard<std::recursive_mutex> lock(*mutex_);
    return disk_.Sync();
  }
  Status Close() {
    std::lock_guard<std::recursive_mutex> lock(*mutex_);
    return disk_.Close();
  }

  void SetWalManager(WalManager* wal) noexcept { wal_ = wal; }

 private:
  Status LoadMetadata();
  Status PersistMetadata();
  [[nodiscard]] std::size_t HeaderFsmCapacity() const noexcept;
  [[nodiscard]] std::size_t OverflowFsmCapacity() const noexcept;

  DiskManager disk_;
  WalManager* wal_{nullptr};
  PageId free_list_head_{PageId::Invalid()};
  PageId catalog_root_page_{PageId::Invalid()};
  std::uint32_t free_page_count_{0};
  std::vector<PageId> fsm_pages_;
  std::vector<std::uint16_t> free_space_;
  mutable std::unique_ptr<std::recursive_mutex> mutex_;
};

}  // namespace reltran
