#include "reltran/storage_engine.hpp"

#include "reltran/disk_manager.hpp"
#include "reltran/recovery_manager.hpp"

#include <utility>
#include <vector>

namespace reltran {

Result<std::unique_ptr<StorageEngine>> StorageEngine::Create(
    const std::filesystem::path& db_path,
    std::uint32_t page_size,
    std::size_t buffer_pool_pages) {
  auto dm = DiskManager::Create(db_path, page_size);
  if (!dm.ok()) return dm.error();
  auto pm_res = PageManager::Initialize(std::move(dm.value()));
  if (!pm_res.ok()) return pm_res.error();

  auto pm = std::make_unique<PageManager>(std::move(pm_res.value()));
  std::filesystem::path wal_path = db_path;
  wal_path += ".wal";
  auto wal_res = WalManager::Create(wal_path, pm->Disk().DbIdentity(), true);
  if (!wal_res.ok()) return wal_res.error();
  auto wal = std::move(wal_res.value());
  auto bpm = std::make_unique<BufferPoolManager>(*pm, buffer_pool_pages, 2);
  pm->SetWalManager(wal.get());
  bpm->SetWalManager(wal.get());

  auto cat_res = Catalog::Initialize(*bpm);
  if (!cat_res.ok()) return cat_res.error();
  auto cat = std::make_unique<Catalog>(std::move(cat_res.value()));

  return std::unique_ptr<StorageEngine>(
      new StorageEngine(std::move(pm), std::move(bpm), std::move(cat), std::move(wal)));
}

Result<std::unique_ptr<StorageEngine>> StorageEngine::Open(
    const std::filesystem::path& db_path,
    std::size_t buffer_pool_pages) {
  auto dm = DiskManager::Open(db_path);
  if (!dm.ok()) return dm.error();
  std::filesystem::path wal_path = db_path;
  wal_path += ".wal";
  if (std::filesystem::exists(wal_path)) {
    auto rec_res = RecoveryManager::Recover(dm.value(), wal_path);
    if (!rec_res.ok()) return rec_res.error();
  }
  auto pm_res = PageManager::Initialize(std::move(dm.value()));
  if (!pm_res.ok()) return pm_res.error();

  auto pm = std::make_unique<PageManager>(std::move(pm_res.value()));
  auto wal_res = std::filesystem::exists(wal_path)
                     ? WalManager::Open(wal_path, pm->Disk().DbIdentity())
                     : WalManager::Create(wal_path, pm->Disk().DbIdentity(), true);
  if (!wal_res.ok()) return wal_res.error();
  auto wal = std::move(wal_res.value());
  auto bpm = std::make_unique<BufferPoolManager>(*pm, buffer_pool_pages, 2);
  pm->SetWalManager(wal.get());
  bpm->SetWalManager(wal.get());

  auto cat_res = Catalog::Initialize(*bpm);
  if (!cat_res.ok()) return cat_res.error();
  auto cat = std::make_unique<Catalog>(std::move(cat_res.value()));
  if (const Status vs = RecoveryManager::VerifyIntegrity(*bpm, *cat); !vs.ok()) {
    return vs.error();
  }

  return std::unique_ptr<StorageEngine>(
      new StorageEngine(std::move(pm), std::move(bpm), std::move(cat), std::move(wal)));
}

StorageEngine::~StorageEngine() {
  if (!skip_flush_on_destroy_ && bpm_ != nullptr && pm_ != nullptr && pm_->Disk().IsOpen()) {
    (void)bpm_->FlushAllPages();
  }
  if (wal_ != nullptr) {
    (void)wal_->Close();
  }
}

Result<TableMetadata> StorageEngine::CreateTable(std::string_view name, Schema schema) {
  return catalog_->CreateTable(name, std::move(schema));
}

Status StorageEngine::DropTable(std::string_view name) {
  const auto tmeta = catalog_->GetTable(name);
  if (!tmeta.ok()) return Status(tmeta.error());

  const auto indexes = catalog_->ListIndexesForTable(tmeta.value().id);
  for (const auto& imeta : indexes) {
    if (const Status s = DropIndex(imeta.name); !s.ok()) return s;
  }
  return catalog_->DropTable(name);
}

Result<IndexMetadata> StorageEngine::CreateIndex(std::string_view index_name,
                                                 std::string_view table_name,
                                                 std::string_view column_name,
                                                 bool unique,
                                                 bool is_primary_key) {
  const auto tmeta = catalog_->GetTable(table_name);
  if (!tmeta.ok()) return tmeta.error();
  const auto col_idx_opt = tmeta.value().schema.FindColumn(column_name);
  if (!col_idx_opt.has_value()) {
    return Result<IndexMetadata>::Err(ErrorCode::kNotFound, "indexed column not found in table");
  }
  const std::size_t col_idx = *col_idx_opt;
  const Column& col = tmeta.value().schema.Columns()[col_idx];
  if (!BTreeIndex::IsSupportedKeyType(col.type)) {
    return Result<IndexMetadata>::Err(
        ErrorCode::kInvalidArgument,
        "B+ tree index only supports INT32 and INT64 columns");
  }

  auto table_res = HeapTable::Open(*bpm_, tmeta.value().first_page_id);
  if (!table_res.ok()) return table_res.error();
  HeapTable table = std::move(table_res.value());

  auto bt_res = BTreeIndex::Create(*bpm_);
  if (!bt_res.ok()) return bt_res.error();
  BTreeIndex bt = std::move(bt_res.value());

  Status build_err = Status::Ok();
  const Status scan_s = table.Scan([&](RecordId rid, std::span<const std::byte> bytes) {
    auto row = tmeta.value().schema.DecodeTuple(bytes);
    if (!row.ok()) {
      build_err = Status(row.error());
      return false;
    }
    const auto key = BTreeIndex::ExtractKey(row.value()[col_idx]);
    if (!key.ok()) {
      build_err = Status(key.error());
      return false;
    }
    const Status ins = bt.Insert(key.value(), rid);
    if (!ins.ok()) {
      build_err = ins;
      return false;
    }
    return true;
  });
  if (!scan_s.ok()) {
    (void)bt.Drop();
    return scan_s.error();
  }
  if (!build_err.ok()) {
    (void)bt.Drop();
    return build_err.error();
  }

  auto imeta = catalog_->CreateIndex(index_name, table_name, column_name, bt.RootPageId(), unique,
                                     is_primary_key);
  if (!imeta.ok()) {
    (void)bt.Drop();
    return imeta.error();
  }
  return imeta;
}

Status StorageEngine::DropIndex(std::string_view index_name) {
  const auto imeta = catalog_->GetIndex(index_name);
  if (!imeta.ok()) return Status(imeta.error());

  auto bt_res = BTreeIndex::Open(*bpm_, imeta.value().root_page_id);
  if (bt_res.ok()) {
    if (const Status s = bt_res.value().Drop(); !s.ok()) return s;
  }
  return catalog_->DropIndex(index_name);
}

Result<RecordId> StorageEngine::InsertRow(std::string_view table_name,
                                          std::span<const Value> values) {
  const auto tmeta_res = catalog_->GetTable(table_name);
  if (!tmeta_res.ok()) return tmeta_res.error();
  const TableMetadata& tmeta = tmeta_res.value();

  const auto encoded = tmeta.schema.EncodeTuple(values);
  if (!encoded.ok()) return encoded.error();

  const auto indexes = catalog_->ListIndexesForTable(tmeta.id);
  struct PendingIndexInsert {
    IndexMetadata meta;
    std::int64_t key;
  };
  std::vector<PendingIndexInsert> pending;
  pending.reserve(indexes.size());

  // Pre-validate all indexed keys and check for duplicates before mutating heap/indexes.
  for (const auto& imeta : indexes) {
    const auto col_idx = tmeta.schema.FindColumn(imeta.column_name);
    if (!col_idx.has_value()) {
      return Result<RecordId>::Err(ErrorCode::kInternalError, "indexed column missing from schema");
    }
    const auto key_res = BTreeIndex::ExtractKey(values[*col_idx]);
    if (!key_res.ok()) return key_res.error();

    auto bt_res = BTreeIndex::Open(*bpm_, imeta.root_page_id);
    if (!bt_res.ok()) return bt_res.error();
    if (bt_res.value().Get(key_res.value()).ok()) {
      return Result<RecordId>::Err(ErrorCode::kAlreadyExists,
                                   "duplicate key violates unique index constraint");
    }
    pending.push_back(PendingIndexInsert{imeta, key_res.value()});
  }

  auto table_res = HeapTable::Open(*bpm_, tmeta.first_page_id);
  if (!table_res.ok()) return table_res.error();
  const auto rid_res = table_res.value().Insert(encoded.value());
  if (!rid_res.ok()) return rid_res.error();
  const RecordId rid = rid_res.value();

  std::size_t applied = 0;
  for (const auto& p : pending) {
    auto bt_res = BTreeIndex::Open(*bpm_, p.meta.root_page_id);
    if (!bt_res.ok()) {
      // Compensate previous index inserts and heap insert.
      for (std::size_t j = 0; j < applied; ++j) {
        auto rollback_bt = BTreeIndex::Open(*bpm_, pending[j].meta.root_page_id);
        if (rollback_bt.ok()) {
          (void)rollback_bt.value().Remove(pending[j].key);
          (void)catalog_->UpdateIndexRoot(pending[j].meta.id, rollback_bt.value().RootPageId());
        }
      }
      (void)table_res.value().Delete(rid);
      return bt_res.error();
    }
    const Status ins = bt_res.value().Insert(p.key, rid);
    if (!ins.ok()) {
      for (std::size_t j = 0; j < applied; ++j) {
        auto rollback_bt = BTreeIndex::Open(*bpm_, pending[j].meta.root_page_id);
        if (rollback_bt.ok()) {
          (void)rollback_bt.value().Remove(pending[j].key);
          (void)catalog_->UpdateIndexRoot(pending[j].meta.id, rollback_bt.value().RootPageId());
        }
      }
      (void)table_res.value().Delete(rid);
      return ins.error();
    }
    if (bt_res.value().RootPageId() != p.meta.root_page_id) {
      if (const Status s = catalog_->UpdateIndexRoot(p.meta.id, bt_res.value().RootPageId());
          !s.ok()) {
        return s.error();
      }
    }
    ++applied;
  }

  return rid;
}

Result<RecordId> StorageEngine::UpdateRow(std::string_view table_name,
                                          RecordId rid,
                                          std::span<const Value> new_values) {
  const auto tmeta_res = catalog_->GetTable(table_name);
  if (!tmeta_res.ok()) return tmeta_res.error();
  const TableMetadata& tmeta = tmeta_res.value();

  const auto new_encoded = tmeta.schema.EncodeTuple(new_values);
  if (!new_encoded.ok()) return new_encoded.error();

  auto table_res = HeapTable::Open(*bpm_, tmeta.first_page_id);
  if (!table_res.ok()) return table_res.error();
  HeapTable table = std::move(table_res.value());

  const auto old_raw = table.Get(rid);
  if (!old_raw.ok()) return old_raw.error();
  const auto old_values_res = tmeta.schema.DecodeTuple(old_raw.value());
  if (!old_values_res.ok()) return old_values_res.error();
  const auto& old_values = old_values_res.value();

  const auto indexes = catalog_->ListIndexesForTable(tmeta.id);
  struct IndexDelta {
    IndexMetadata meta;
    std::int64_t old_key;
    std::int64_t new_key;
  };
  std::vector<IndexDelta> deltas;
  deltas.reserve(indexes.size());

  for (const auto& imeta : indexes) {
    const auto col_idx = tmeta.schema.FindColumn(imeta.column_name);
    if (!col_idx.has_value()) {
      return Result<RecordId>::Err(ErrorCode::kInternalError, "indexed column missing from schema");
    }
    const auto old_key = BTreeIndex::ExtractKey(old_values[*col_idx]);
    const auto new_key = BTreeIndex::ExtractKey(new_values[*col_idx]);
    if (!old_key.ok()) return old_key.error();
    if (!new_key.ok()) return new_key.error();

    if (old_key.value() != new_key.value()) {
      auto bt_res = BTreeIndex::Open(*bpm_, imeta.root_page_id);
      if (!bt_res.ok()) return bt_res.error();
      if (bt_res.value().Get(new_key.value()).ok()) {
        return Result<RecordId>::Err(ErrorCode::kAlreadyExists,
                                     "duplicate key violates unique index constraint");
      }
    }
    deltas.push_back(IndexDelta{imeta, old_key.value(), new_key.value()});
  }

  const auto new_rid_res = table.Update(rid, new_encoded.value());
  if (!new_rid_res.ok()) return new_rid_res.error();
  const RecordId new_rid = new_rid_res.value();

  for (const auto& d : deltas) {
    if (d.old_key == d.new_key && new_rid == rid) {
      continue;
    }
    auto bt_res = BTreeIndex::Open(*bpm_, d.meta.root_page_id);
    if (!bt_res.ok()) return bt_res.error();
    if (const Status s = bt_res.value().Remove(d.old_key); !s.ok()) return s.error();
    if (const Status s = bt_res.value().Insert(d.new_key, new_rid); !s.ok()) return s.error();
    if (bt_res.value().RootPageId() != d.meta.root_page_id) {
      if (const Status s = catalog_->UpdateIndexRoot(d.meta.id, bt_res.value().RootPageId());
          !s.ok()) {
        return s.error();
      }
    }
  }

  return new_rid;
}

Status StorageEngine::DeleteRow(std::string_view table_name, RecordId rid) {
  const auto tmeta_res = catalog_->GetTable(table_name);
  if (!tmeta_res.ok()) return Status(tmeta_res.error());
  const TableMetadata& tmeta = tmeta_res.value();

  auto table_res = HeapTable::Open(*bpm_, tmeta.first_page_id);
  if (!table_res.ok()) return Status(table_res.error());
  HeapTable table = std::move(table_res.value());

  const auto old_raw = table.Get(rid);
  if (!old_raw.ok()) return Status(old_raw.error());
  const auto old_values_res = tmeta.schema.DecodeTuple(old_raw.value());
  if (!old_values_res.ok()) return Status(old_values_res.error());
  const auto& old_values = old_values_res.value();

  const auto indexes = catalog_->ListIndexesForTable(tmeta.id);
  for (const auto& imeta : indexes) {
    const auto col_idx = tmeta.schema.FindColumn(imeta.column_name);
    if (!col_idx.has_value()) continue;
    const auto old_key = BTreeIndex::ExtractKey(old_values[*col_idx]);
    if (!old_key.ok()) return Status(old_key.error());

    auto bt_res = BTreeIndex::Open(*bpm_, imeta.root_page_id);
    if (!bt_res.ok()) return Status(bt_res.error());
    if (const Status s = bt_res.value().Remove(old_key.value()); !s.ok()) return s;
    if (bt_res.value().RootPageId() != imeta.root_page_id) {
      if (const Status s = catalog_->UpdateIndexRoot(imeta.id, bt_res.value().RootPageId());
          !s.ok()) {
        return s;
      }
    }
  }

  return table.Delete(rid);
}

Result<HeapTable> StorageEngine::OpenTable(std::string_view name) const {
  return catalog_->OpenTable(name);
}

Result<BTreeIndex> StorageEngine::OpenIndex(std::string_view index_name) const {
  const auto imeta = catalog_->GetIndex(index_name);
  if (!imeta.ok()) return imeta.error();
  return BTreeIndex::Open(*bpm_, imeta.value().root_page_id);
}

Status StorageEngine::Flush() { return bpm_->FlushAllPages(); }

Status StorageEngine::Close() {
  if (const Status s = bpm_->FlushAllPages(); !s.ok()) return s;
  if (const Status s = pm_->Close(); !s.ok()) return s;
  if (wal_ != nullptr) {
    if (const Status ws = wal_->Close(); !ws.ok()) return ws;
  }
  return Status::Ok();
}

Status StorageEngine::AbortClose() {
  skip_flush_on_destroy_ = true;
  Status first_err = Status::Ok();
  if (pm_ != nullptr) {
    if (const Status s = pm_->Close(); !s.ok() && first_err.ok()) first_err = s;
  }
  if (wal_ != nullptr) {
    if (const Status ws = wal_->Close(); !ws.ok() && first_err.ok()) first_err = ws;
  }
  return first_err;
}

}  // namespace reltran
