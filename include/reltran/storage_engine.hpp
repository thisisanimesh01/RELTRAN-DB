#pragma once

#include "reltran/btree_index.hpp"
#include "reltran/buffer_pool.hpp"
#include "reltran/catalog.hpp"
#include "reltran/config.hpp"
#include "reltran/error.hpp"
#include "reltran/heap_table.hpp"
#include "reltran/page_manager.hpp"
#include "reltran/schema.hpp"
#include "reltran/types.hpp"
#include "reltran/wal.hpp"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>

namespace reltran {

/// Centralized storage facade owning PageManager, BufferPoolManager, and Catalog.
/// Coordinates table records, index maintenance, uniqueness enforcement, and
/// persistent root metadata through a single BufferPoolManager page-access path.
/// Note: Does not provide ACID transaction isolation or WAL durability (Phases 4-5).
class StorageEngine {
 public:
  [[nodiscard]] static Result<std::unique_ptr<StorageEngine>> Create(
      const std::filesystem::path& db_path,
      std::uint32_t page_size = kDefaultPageSize,
      std::size_t buffer_pool_pages = 1024);

  [[nodiscard]] static Result<std::unique_ptr<StorageEngine>> Open(
      const std::filesystem::path& db_path,
      std::size_t buffer_pool_pages = 1024);

  ~StorageEngine();

  StorageEngine(const StorageEngine&) = delete;
  StorageEngine& operator=(const StorageEngine&) = delete;

  [[nodiscard]] Result<TableMetadata> CreateTable(std::string_view name, Schema schema);
  Status DropTable(std::string_view name);

  [[nodiscard]] Result<IndexMetadata> CreateIndex(std::string_view index_name,
                                                  std::string_view table_name,
                                                  std::string_view column_name,
                                                  bool unique = true,
                                                  bool is_primary_key = false);
  Status DropIndex(std::string_view index_name);

  /// Inserts a row into table_name and maintains all associated indexes.
  /// Rejects duplicate indexed keys without leaving partial heap/index state.
  [[nodiscard]] Result<RecordId> InsertRow(std::string_view table_name,
                                           std::span<const Value> values);

  /// Updates an existing row at rid and maintains all associated indexes
  /// (including RecordId relocation and indexed key updates).
  [[nodiscard]] Result<RecordId> UpdateRow(std::string_view table_name,
                                           RecordId rid,
                                           std::span<const Value> new_values);

  /// Deletes an existing row at rid and removes entries from all associated indexes.
  Status DeleteRow(std::string_view table_name, RecordId rid);

  [[nodiscard]] Result<HeapTable> OpenTable(std::string_view name) const;
  [[nodiscard]] Result<BTreeIndex> OpenIndex(std::string_view index_name) const;

  [[nodiscard]] Catalog& GetCatalog() noexcept { return *catalog_; }
  [[nodiscard]] const Catalog& GetCatalog() const noexcept { return *catalog_; }
  [[nodiscard]] BufferPoolManager& BufferPool() noexcept { return *bpm_; }
  [[nodiscard]] const BufferPoolManager& BufferPool() const noexcept { return *bpm_; }
  [[nodiscard]] PageManager& PageMgr() noexcept { return *pm_; }
  [[nodiscard]] WalManager* Wal() noexcept { return wal_.get(); }
  [[nodiscard]] const WalManager* Wal() const noexcept { return wal_.get(); }

  Status Flush();
  Status Close();
  /// Closes underlying handles without flushing dirty buffer pool pages (used in fail-closed mode).
  Status AbortClose();

 private:
  StorageEngine(std::unique_ptr<PageManager> pm,
                std::unique_ptr<BufferPoolManager> bpm,
                std::unique_ptr<Catalog> catalog,
                std::unique_ptr<WalManager> wal)
      : pm_(std::move(pm)),
        bpm_(std::move(bpm)),
        catalog_(std::move(catalog)),
        wal_(std::move(wal)) {}

  std::unique_ptr<PageManager> pm_;
  std::unique_ptr<BufferPoolManager> bpm_;
  std::unique_ptr<Catalog> catalog_;
  std::unique_ptr<WalManager> wal_;
  bool skip_flush_on_destroy_{false};
};

}  // namespace reltran
