#pragma once

#include "reltran/buffer_pool.hpp"
#include "reltran/error.hpp"
#include "reltran/heap_table.hpp"
#include "reltran/schema.hpp"
#include "reltran/types.hpp"

#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace reltran {

struct TableMetadata {
  TableId id{TableId::Invalid()};
  std::string name;
  PageId first_page_id{PageId::Invalid()};
  Schema schema;
};

struct IndexMetadata {
  IndexId id{IndexId::Invalid()};
  std::string name;
  TableId table_id{TableId::Invalid()};
  std::string column_name;
  PageId root_page_id{PageId::Invalid()};
  bool unique{true};
  bool is_primary_key{false};
};

/// Persistent system catalog storing table and index metadata via BufferPoolManager.
class Catalog {
 public:
  [[nodiscard]] static Result<Catalog> Initialize(BufferPoolManager& bpm);

  [[nodiscard]] Result<TableMetadata> CreateTable(std::string_view name, Schema schema);
  Status DropTable(std::string_view name);

  [[nodiscard]] Result<TableMetadata> GetTable(std::string_view name) const;
  [[nodiscard]] Result<TableMetadata> GetTable(TableId id) const;
  [[nodiscard]] std::vector<TableMetadata> ListTables() const;

  [[nodiscard]] Result<HeapTable> OpenTable(std::string_view name) const;

  [[nodiscard]] Result<IndexMetadata> CreateIndex(std::string_view name,
                                                  std::string_view table_name,
                                                  std::string_view column_name,
                                                  PageId root_page_id,
                                                  bool unique = true,
                                                  bool is_primary_key = false);
  Status UpdateIndexRoot(IndexId id, PageId new_root_page_id);
  Status DropIndex(std::string_view name);
  [[nodiscard]] Result<IndexMetadata> GetIndex(std::string_view name) const;
  [[nodiscard]] std::vector<IndexMetadata> ListIndexesForTable(TableId table_id) const;
  [[nodiscard]] std::uint64_t SchemaVersion() const;

 private:
  Catalog(BufferPoolManager& bpm, PageId header_page_id, std::uint32_t next_table_id,
          std::uint32_t next_index_id, HeapTable tables_heap, HeapTable indexes_heap)
      : bpm_(&bpm),
        header_page_id_(header_page_id),
        next_table_id_(next_table_id),
        next_index_id_(next_index_id),
        tables_heap_(std::move(tables_heap)),
        indexes_heap_(std::move(indexes_heap)),
        mutex_(std::make_unique<std::shared_mutex>()) {}

  [[nodiscard]] Result<TableMetadata> GetTableUnlocked(std::string_view name) const;
  [[nodiscard]] Result<TableMetadata> GetTableUnlocked(TableId id) const;
  Status PersistHeader();
  Status LoadEntries();

  BufferPoolManager* bpm_;
  PageId header_page_id_;
  std::uint32_t next_table_id_{1};
  std::uint32_t next_index_id_{1};
  HeapTable tables_heap_;
  HeapTable indexes_heap_;

  struct TableEntry {
    TableMetadata meta;
    RecordId catalog_rid;
  };
  struct IndexEntry {
    IndexMetadata meta;
    RecordId catalog_rid;
  };

  std::unordered_map<std::uint32_t, TableEntry> tables_by_id_;
  std::unordered_map<std::string, std::uint32_t> table_ids_by_name_;
  std::unordered_map<std::uint32_t, IndexEntry> indexes_by_id_;
  std::unordered_map<std::string, std::uint32_t> index_ids_by_name_;
  std::uint64_t schema_version_{1};
  mutable std::unique_ptr<std::shared_mutex> mutex_;
};

}  // namespace reltran
