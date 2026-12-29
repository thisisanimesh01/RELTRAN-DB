#include "reltran/catalog.hpp"

#include "reltran/config.hpp"
#include "reltran/serialization.hpp"

namespace reltran {

namespace {

Result<std::vector<std::byte>> EncodeTableMetadata(const TableMetadata& meta) {
  const auto schema_bytes = meta.schema.Serialize();
  if (!schema_bytes.ok()) return schema_bytes.error();

  BinaryWriter w;
  w.WriteU32(meta.id.value());
  if (const Status s = w.WriteString(meta.name); !s.ok()) return s.error();
  w.WriteU32(meta.first_page_id.value());
  if (const Status s = w.WriteBytes(schema_bytes.value()); !s.ok()) return s.error();
  return w.TakeBuffer();
}

Result<TableMetadata> DecodeTableMetadata(std::span<const std::byte> bytes) {
  BinaryReader r(bytes);
  const auto id = r.ReadU32();
  if (!id.ok()) return id.error();
  const auto name = r.ReadString(256);
  if (!name.ok()) return name.error();
  const auto first_page = r.ReadU32();
  if (!first_page.ok()) return first_page.error();
  const auto schema_bytes = r.ReadBytes();
  if (!schema_bytes.ok()) return schema_bytes.error();

  const auto schema = Schema::Deserialize(schema_bytes.value());
  if (!schema.ok()) return schema.error();

  return TableMetadata{TableId(id.value()), name.value(), PageId(first_page.value()),
                       schema.value()};
}

Result<std::vector<std::byte>> EncodeIndexMetadata(const IndexMetadata& meta) {
  BinaryWriter w;
  w.WriteU32(meta.id.value());
  if (const Status s = w.WriteString(meta.name); !s.ok()) return s.error();
  w.WriteU32(meta.table_id.value());
  if (const Status s = w.WriteString(meta.column_name); !s.ok()) return s.error();
  w.WriteU32(meta.root_page_id.value());
  w.WriteU8(meta.unique ? 1U : 0U);
  w.WriteU8(meta.is_primary_key ? 1U : 0U);
  return w.TakeBuffer();
}

Result<IndexMetadata> DecodeIndexMetadata(std::span<const std::byte> bytes) {
  BinaryReader r(bytes);
  const auto id = r.ReadU32();
  if (!id.ok()) return id.error();
  const auto name = r.ReadString(256);
  if (!name.ok()) return name.error();
  const auto table_id = r.ReadU32();
  if (!table_id.ok()) return table_id.error();
  const auto col_name = r.ReadString(256);
  if (!col_name.ok()) return col_name.error();
  const auto root_page = r.ReadU32();
  if (!root_page.ok()) return root_page.error();

  bool unique = true;
  bool is_pk = false;
  if (r.Remaining() >= 2) {
    const auto u = r.ReadU8();
    const auto pk = r.ReadU8();
    if (!u.ok() || !pk.ok()) {
      return Result<IndexMetadata>::Err(ErrorCode::kCorruptedData,
                                        "truncated index flags in catalog");
    }
    unique = (u.value() != 0U);
    is_pk = (pk.value() != 0U);
  }

  return IndexMetadata{IndexId(id.value()),
                       name.value(),
                       TableId(table_id.value()),
                       col_name.value(),
                       PageId(root_page.value()),
                       unique,
                       is_pk};
}

}  // namespace

Result<Catalog> Catalog::Initialize(BufferPoolManager& bpm) {
  PageManager& pm = bpm.PageMgr();
  if (!pm.CatalogRootPage().IsValid()) {
    PageId hdr_pid = PageId::Invalid();
    {
      auto guard_res = bpm.NewPage(PageType::kRaw);
      if (!guard_res.ok()) return guard_res.error();
      hdr_pid = guard_res.value().Id();
    }

    auto t_heap = HeapTable::Create(bpm);
    if (!t_heap.ok()) return t_heap.error();
    auto i_heap = HeapTable::Create(bpm);
    if (!i_heap.ok()) return i_heap.error();

    Catalog cat(bpm, hdr_pid, 1, 1, std::move(t_heap.value()), std::move(i_heap.value()));
    if (const Status s = cat.PersistHeader(); !s.ok()) return s.error();
    if (const Status s = pm.SetCatalogRootPage(hdr_pid); !s.ok()) return s.error();
    return cat;
  }

  const PageId hdr_pid = pm.CatalogRootPage();
  std::uint32_t next_tid = 1;
  std::uint32_t next_iid = 1;
  PageId t_root = PageId::Invalid();
  PageId i_root = PageId::Invalid();
  {
    auto guard_res = bpm.FetchPage(hdr_pid);
    if (!guard_res.ok()) return guard_res.error();
    BinaryReader r(guard_res.value().GetPage().Payload());
    const auto nt = r.ReadU32();
    const auto ni = r.ReadU32();
    const auto tr = r.ReadU32();
    const auto ir = r.ReadU32();
    if (!nt.ok() || !ni.ok() || !tr.ok() || !ir.ok()) {
      return Result<Catalog>::Err(ErrorCode::kCorruptedData, "truncated catalog header page");
    }
    next_tid = nt.value();
    next_iid = ni.value();
    t_root = PageId(tr.value());
    i_root = PageId(ir.value());
  }

  auto t_heap = HeapTable::Open(bpm, t_root);
  if (!t_heap.ok()) return t_heap.error();
  auto i_heap = HeapTable::Open(bpm, i_root);
  if (!i_heap.ok()) return i_heap.error();

  Catalog cat(bpm, hdr_pid, next_tid, next_iid, std::move(t_heap.value()),
              std::move(i_heap.value()));
  if (const Status s = cat.LoadEntries(); !s.ok()) return s.error();
  return cat;
}

Status Catalog::PersistHeader() {
  ++schema_version_;
  auto guard_res = bpm_->FetchPage(header_page_id_);
  if (!guard_res.ok()) return Status(guard_res.error());
  PageGuard guard = std::move(guard_res.value());

  Page& hdr_page = guard.GetPage();
  hdr_page.Reset(header_page_id_, PageType::kRaw);
  SpanWriter w(hdr_page.Payload());
  if (const Status s = w.WriteU32(next_table_id_); !s.ok()) return s;
  if (const Status s = w.WriteU32(next_index_id_); !s.ok()) return s;
  if (const Status s = w.WriteU32(tables_heap_.FirstPageId().value()); !s.ok()) return s;
  if (const Status s = w.WriteU32(indexes_heap_.FirstPageId().value()); !s.ok()) return s;
  guard.MarkDirty();
  return Status::Ok();
}

Status Catalog::LoadEntries() {
  tables_by_id_.clear();
  table_ids_by_name_.clear();
  indexes_by_id_.clear();
  index_ids_by_name_.clear();

  Status scan_err = Status::Ok();
  const Status ts = tables_heap_.Scan([&](RecordId rid, std::span<const std::byte> data) {
    auto meta = DecodeTableMetadata(data);
    if (!meta.ok()) {
      scan_err = Status(meta.error());
      return false;
    }
    const std::uint32_t id = meta.value().id.value();
    table_ids_by_name_[meta.value().name] = id;
    tables_by_id_.emplace(id, TableEntry{std::move(meta.value()), rid});
    return true;
  });
  if (!ts.ok()) return ts;
  if (!scan_err.ok()) return scan_err;

  const Status is = indexes_heap_.Scan([&](RecordId rid, std::span<const std::byte> data) {
    auto meta = DecodeIndexMetadata(data);
    if (!meta.ok()) {
      scan_err = Status(meta.error());
      return false;
    }
    const std::uint32_t id = meta.value().id.value();
    index_ids_by_name_[meta.value().name] = id;
    indexes_by_id_.emplace(id, IndexEntry{std::move(meta.value()), rid});
    return true;
  });
  if (!is.ok()) return is;
  return scan_err;
}

Result<TableMetadata> Catalog::CreateTable(std::string_view name, Schema schema) {
  std::unique_lock<std::shared_mutex> lock(*mutex_);
  if (const Status s = ValidateIdentifier(name); !s.ok()) return s.error();
  if (const Status s = schema.Validate(); !s.ok()) return s.error();
  if (table_ids_by_name_.contains(std::string(name))) {
    return Result<TableMetadata>::Err(ErrorCode::kAlreadyExists, "table already exists");
  }

  auto table_heap = HeapTable::Create(*bpm_);
  if (!table_heap.ok()) return table_heap.error();

  const TableId tid(next_table_id_++);
  TableMetadata meta{tid, std::string(name), table_heap.value().FirstPageId(), std::move(schema)};

  const auto encoded = EncodeTableMetadata(meta);
  if (!encoded.ok()) return encoded.error();
  const auto rid = tables_heap_.Insert(encoded.value());
  if (!rid.ok()) return rid.error();

  if (const Status s = PersistHeader(); !s.ok()) return s.error();

  table_ids_by_name_[meta.name] = tid.value();
  tables_by_id_.emplace(tid.value(), TableEntry{meta, rid.value()});
  return meta;
}

Status Catalog::DropTable(std::string_view name) {
  std::unique_lock<std::shared_mutex> lock(*mutex_);
  const auto it = table_ids_by_name_.find(std::string(name));
  if (it == table_ids_by_name_.end()) {
    return Status::Err(ErrorCode::kNotFound, "table not found");
  }
  const std::uint32_t tid = it->second;
  auto entry_it = tables_by_id_.find(tid);
  if (entry_it == tables_by_id_.end()) {
    return Status::Err(ErrorCode::kInternalError, "catalog table map inconsistent");
  }

  auto table_heap = HeapTable::Open(*bpm_, entry_it->second.meta.first_page_id);
  if (table_heap.ok()) {
    if (const Status s = table_heap.value().Drop(); !s.ok()) return s;
  }
  if (const Status s = tables_heap_.Delete(entry_it->second.catalog_rid); !s.ok()) return s;

  table_ids_by_name_.erase(it);
  tables_by_id_.erase(entry_it);
  ++schema_version_;
  return Status::Ok();
}

Result<TableMetadata> Catalog::GetTableUnlocked(std::string_view name) const {
  const auto it = table_ids_by_name_.find(std::string(name));
  if (it == table_ids_by_name_.end()) {
    return Result<TableMetadata>::Err(ErrorCode::kNotFound, "table not found");
  }
  return GetTableUnlocked(TableId(it->second));
}

Result<TableMetadata> Catalog::GetTableUnlocked(TableId id) const {
  const auto it = tables_by_id_.find(id.value());
  if (it == tables_by_id_.end()) {
    return Result<TableMetadata>::Err(ErrorCode::kNotFound, "table not found");
  }
  return it->second.meta;
}

Result<TableMetadata> Catalog::GetTable(std::string_view name) const {
  std::shared_lock<std::shared_mutex> lock(*mutex_);
  return GetTableUnlocked(name);
}

Result<TableMetadata> Catalog::GetTable(TableId id) const {
  std::shared_lock<std::shared_mutex> lock(*mutex_);
  return GetTableUnlocked(id);
}

std::vector<TableMetadata> Catalog::ListTables() const {
  std::shared_lock<std::shared_mutex> lock(*mutex_);
  std::vector<TableMetadata> out;
  out.reserve(tables_by_id_.size());
  for (const auto& [_, entry] : tables_by_id_) {
    out.push_back(entry.meta);
  }
  return out;
}

Result<HeapTable> Catalog::OpenTable(std::string_view name) const {
  const auto meta = GetTable(name);
  if (!meta.ok()) return meta.error();
  return HeapTable::Open(*bpm_, meta.value().first_page_id);
}

Result<IndexMetadata> Catalog::CreateIndex(std::string_view name,
                                           std::string_view table_name,
                                           std::string_view column_name,
                                           PageId root_page_id,
                                           bool unique,
                                           bool is_primary_key) {
  std::unique_lock<std::shared_mutex> lock(*mutex_);
  if (const Status s = ValidateIdentifier(name); !s.ok()) return s.error();
  if (index_ids_by_name_.contains(std::string(name))) {
    return Result<IndexMetadata>::Err(ErrorCode::kAlreadyExists, "index already exists");
  }
  const auto tmeta = GetTableUnlocked(table_name);
  if (!tmeta.ok()) return tmeta.error();
  if (!tmeta.value().schema.FindColumn(column_name).has_value()) {
    return Result<IndexMetadata>::Err(ErrorCode::kNotFound, "indexed column not found in table");
  }

  const IndexId iid(next_index_id_++);
  IndexMetadata meta{iid,          std::string(name), tmeta.value().id, std::string(column_name),
                     root_page_id, unique,            is_primary_key};
  const auto encoded = EncodeIndexMetadata(meta);
  if (!encoded.ok()) return encoded.error();
  const auto rid = indexes_heap_.Insert(encoded.value());
  if (!rid.ok()) return rid.error();

  if (const Status s = PersistHeader(); !s.ok()) return s.error();

  index_ids_by_name_[meta.name] = iid.value();
  indexes_by_id_.emplace(iid.value(), IndexEntry{meta, rid.value()});
  return meta;
}

Status Catalog::UpdateIndexRoot(IndexId id, PageId new_root_page_id) {
  std::unique_lock<std::shared_mutex> lock(*mutex_);
  auto it = indexes_by_id_.find(id.value());
  if (it == indexes_by_id_.end()) {
    return Status::Err(ErrorCode::kNotFound, "index not found");
  }
  it->second.meta.root_page_id = new_root_page_id;
  const auto encoded = EncodeIndexMetadata(it->second.meta);
  if (!encoded.ok()) return Status(encoded.error());
  const auto new_rid = indexes_heap_.Update(it->second.catalog_rid, encoded.value());
  if (!new_rid.ok()) return Status(new_rid.error());
  it->second.catalog_rid = new_rid.value();
  return Status::Ok();
}

Status Catalog::DropIndex(std::string_view name) {
  std::unique_lock<std::shared_mutex> lock(*mutex_);
  const auto it = index_ids_by_name_.find(std::string(name));
  if (it == index_ids_by_name_.end()) {
    return Status::Err(ErrorCode::kNotFound, "index not found");
  }
  auto entry_it = indexes_by_id_.find(it->second);
  if (entry_it == indexes_by_id_.end()) {
    return Status::Err(ErrorCode::kInternalError, "catalog index map inconsistent");
  }
  if (const Status s = indexes_heap_.Delete(entry_it->second.catalog_rid); !s.ok()) return s;
  index_ids_by_name_.erase(it);
  indexes_by_id_.erase(entry_it);
  ++schema_version_;
  return Status::Ok();
}

std::uint64_t Catalog::SchemaVersion() const {
  std::shared_lock<std::shared_mutex> lock(*mutex_);
  return schema_version_;
}

Result<IndexMetadata> Catalog::GetIndex(std::string_view name) const {
  std::shared_lock<std::shared_mutex> lock(*mutex_);
  const auto it = index_ids_by_name_.find(std::string(name));
  if (it == index_ids_by_name_.end()) {
    return Result<IndexMetadata>::Err(ErrorCode::kNotFound, "index not found");
  }
  const auto entry_it = indexes_by_id_.find(it->second);
  if (entry_it == indexes_by_id_.end()) {
    return Result<IndexMetadata>::Err(ErrorCode::kNotFound, "index not found");
  }
  return entry_it->second.meta;
}

std::vector<IndexMetadata> Catalog::ListIndexesForTable(TableId table_id) const {
  std::shared_lock<std::shared_mutex> lock(*mutex_);
  std::vector<IndexMetadata> out;
  for (const auto& [_, entry] : indexes_by_id_) {
    if (entry.meta.table_id == table_id) {
      out.push_back(entry.meta);
    }
  }
  return out;
}

}  // namespace reltran
