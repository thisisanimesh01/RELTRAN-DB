#include "reltran/version_store.hpp"

#include "reltran/heap_table.hpp"

#include <algorithm>
#include <utility>

namespace reltran {

std::optional<std::vector<Value>> VersionStore::ResolveChain(const RowVersion* head,
                                                             TxnId reader_txn,
                                                             Timestamp snapshot_ts) {
  for (const RowVersion* cur = head; cur != nullptr; cur = cur->prev.get()) {
    if (cur->begin_ts == kUncommittedTimestamp) {
      if (cur->creator_txn == reader_txn) {
        if (cur->deleted) return std::nullopt;
        return cur->tuple;
      }
      continue;
    }
    if (cur->begin_ts <= snapshot_ts && cur->end_ts > snapshot_ts) {
      if (cur->deleted) return std::nullopt;
      return cur->tuple;
    }
  }
  return std::nullopt;
}

Status VersionStore::EnsureTableLoaded(TableId table_id,
                                       const std::string& table_name,
                                       StorageEngine& engine) {
  {
    std::shared_lock<std::shared_mutex> rlock(mutex_);
    const auto it = tables_.find(table_id.value());
    if (it != tables_.end() && it->second.loaded) {
      return Status::Ok();
    }
  }

  std::unique_lock<std::shared_mutex> wlock(mutex_);
  auto& state = tables_[table_id.value()];
  if (state.loaded) {
    return Status::Ok();
  }
  state.table_name = table_name;

  auto tmeta_res = engine.GetCatalog().GetTable(table_id);
  if (!tmeta_res.ok()) return Status(tmeta_res.error());
  auto heap_res = engine.OpenTable(tmeta_res.value().name);
  if (!heap_res.ok()) return Status(heap_res.error());

  Status decode_err = Status::Ok();
  const Status scan_s =
      heap_res.value().Scan([&](RecordId rid, std::span<const std::byte> bytes) {
        auto row_res = tmeta_res.value().schema.DecodeTuple(bytes);
        if (!row_res.ok()) {
          decode_err = Status(row_res.error());
          return false;
        }
        const RowId row_id = state.next_row_id++;
        auto ver = std::make_shared<RowVersion>();
        ver->row_id = row_id;
        ver->creator_txn = TxnId(0);
        ver->begin_ts = 0;
        ver->end_ts = kInfinityTimestamp;
        ver->deleted = false;
        ver->tuple = std::move(row_res.value());

        state.chains.emplace(row_id, std::move(ver));
        state.row_to_rid.emplace(row_id, rid);
        state.rid_to_row.emplace(PackRid(rid), row_id);
        current_versions_.fetch_add(1, std::memory_order_relaxed);
        return true;
      });
  if (!scan_s.ok()) return scan_s;
  if (!decode_err.ok()) return decode_err;

  state.loaded = true;
  return Status::Ok();
}

void VersionStore::DropTableState(TableId table_id) {
  std::unique_lock<std::shared_mutex> wlock(mutex_);
  const auto it = tables_.find(table_id.value());
  if (it == tables_.end()) return;

  std::size_t dropped_vers = 0;
  for (const auto& [_, head] : it->second.chains) {
    for (const RowVersion* c = head.get(); c != nullptr; c = c->prev.get()) {
      ++dropped_vers;
    }
  }
  if (dropped_vers > 0) {
    const std::size_t cur = current_versions_.load(std::memory_order_relaxed);
    current_versions_.store((cur >= dropped_vers) ? (cur - dropped_vers) : 0,
                            std::memory_order_relaxed);
  }
  tables_.erase(it);
}

Result<RowId> VersionStore::StageInsert(TableId table_id,
                                        TxnId txn_id,
                                        std::vector<Value> tuple) {
  std::unique_lock<std::shared_mutex> wlock(mutex_);
  if (current_versions_.load(std::memory_order_relaxed) >= max_versions_) {
    return Result<RowId>::Err(ErrorCode::kResourceExhausted,
                              "MVCC version limit exceeded");
  }
  auto& state = tables_[table_id.value()];
  const RowId row_id = state.next_row_id++;

  auto ver = std::make_shared<RowVersion>();
  ver->row_id = row_id;
  ver->creator_txn = txn_id;
  ver->begin_ts = kUncommittedTimestamp;
  ver->end_ts = kInfinityTimestamp;
  ver->deleted = false;
  ver->tuple = std::move(tuple);

  state.chains.emplace(row_id, std::move(ver));
  txn_writes_[txn_id.value()].push_back(PendingWrite{table_id, row_id, WriteOpKind::kInsert});
  current_versions_.fetch_add(1, std::memory_order_relaxed);
  return row_id;
}

Status VersionStore::StageUpdate(TableId table_id,
                                 RowId row_id,
                                 const TransactionContext& txn,
                                 std::vector<Value> new_tuple) {
  std::unique_lock<std::shared_mutex> wlock(mutex_);
  auto tit = tables_.find(table_id.value());
  if (tit == tables_.end()) {
    return Status::Err(ErrorCode::kNotFound, "table not loaded in VersionStore");
  }
  auto cit = tit->second.chains.find(row_id);
  if (cit == tit->second.chains.end() || cit->second == nullptr) {
    return Status::Err(ErrorCode::kNotFound, "row not found in VersionStore");
  }

  auto& head = cit->second;
  if (head->begin_ts == kUncommittedTimestamp) {
    if (head->creator_txn != txn.id) {
      return Status::Err(ErrorCode::kResourceExhausted,
                         "row is locked by another uncommitted transaction");
    }
    if (head->deleted) {
      return Status::Err(ErrorCode::kNotFound, "cannot update row deleted by same transaction");
    }
    head->tuple = std::move(new_tuple);
    return Status::Ok();
  }

  if (head->begin_ts > txn.snapshot_ts) {
    write_conflicts_.fetch_add(1, std::memory_order_relaxed);
    return Status::Err(ErrorCode::kInvalidArgument,
                       "write-write conflict: row modified after transaction snapshot");
  }
  if (head->deleted) {
    return Status::Err(ErrorCode::kNotFound, "cannot update deleted row");
  }
  if (current_versions_.load(std::memory_order_relaxed) >= max_versions_) {
    return Status::Err(ErrorCode::kResourceExhausted, "MVCC version limit exceeded");
  }

  auto ver = std::make_shared<RowVersion>();
  ver->row_id = row_id;
  ver->creator_txn = txn.id;
  ver->begin_ts = kUncommittedTimestamp;
  ver->end_ts = kInfinityTimestamp;
  ver->deleted = false;
  ver->tuple = std::move(new_tuple);
  ver->prev = head;
  head = std::move(ver);

  txn_writes_[txn.id.value()].push_back(PendingWrite{table_id, row_id, WriteOpKind::kUpdate});
  current_versions_.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

Status VersionStore::StageDelete(TableId table_id, RowId row_id, const TransactionContext& txn) {
  std::unique_lock<std::shared_mutex> wlock(mutex_);
  auto tit = tables_.find(table_id.value());
  if (tit == tables_.end()) {
    return Status::Err(ErrorCode::kNotFound, "table not loaded in VersionStore");
  }
  auto cit = tit->second.chains.find(row_id);
  if (cit == tit->second.chains.end() || cit->second == nullptr) {
    return Status::Err(ErrorCode::kNotFound, "row not found in VersionStore");
  }

  auto& head = cit->second;
  if (head->begin_ts == kUncommittedTimestamp) {
    if (head->creator_txn != txn.id) {
      return Status::Err(ErrorCode::kResourceExhausted,
                         "row is locked by another uncommitted transaction");
    }
    head->deleted = true;
    head->tuple.clear();
    return Status::Ok();
  }

  if (head->begin_ts > txn.snapshot_ts) {
    write_conflicts_.fetch_add(1, std::memory_order_relaxed);
    return Status::Err(ErrorCode::kInvalidArgument,
                       "write-write conflict: row modified after transaction snapshot");
  }
  if (head->deleted) {
    return Status::Err(ErrorCode::kNotFound, "row already deleted");
  }
  if (current_versions_.load(std::memory_order_relaxed) >= max_versions_) {
    return Status::Err(ErrorCode::kResourceExhausted, "MVCC version limit exceeded");
  }

  auto ver = std::make_shared<RowVersion>();
  ver->row_id = row_id;
  ver->creator_txn = txn.id;
  ver->begin_ts = kUncommittedTimestamp;
  ver->end_ts = kInfinityTimestamp;
  ver->deleted = true;
  ver->prev = head;
  head = std::move(ver);

  txn_writes_[txn.id.value()].push_back(PendingWrite{table_id, row_id, WriteOpKind::kDelete});
  current_versions_.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

std::optional<std::vector<Value>> VersionStore::ReadVisible(TableId table_id,
                                                            RowId row_id,
                                                            TxnId reader_txn,
                                                            Timestamp snapshot_ts) const {
  std::shared_lock<std::shared_mutex> rlock(mutex_);
  const auto tit = tables_.find(table_id.value());
  if (tit == tables_.end()) return std::nullopt;
  const auto cit = tit->second.chains.find(row_id);
  if (cit == tit->second.chains.end()) return std::nullopt;
  return ResolveChain(cit->second.get(), reader_txn, snapshot_ts);
}

std::vector<std::pair<RowId, std::vector<Value>>> VersionStore::ScanVisible(
    TableId table_id, TxnId reader_txn, Timestamp snapshot_ts) const {
  std::shared_lock<std::shared_mutex> rlock(mutex_);
  std::vector<std::pair<RowId, std::vector<Value>>> out;
  const auto tit = tables_.find(table_id.value());
  if (tit == tables_.end()) return out;

  out.reserve(tit->second.chains.size());
  for (const auto& [row_id, head] : tit->second.chains) {
    auto val = ResolveChain(head.get(), reader_txn, snapshot_ts);
    if (val.has_value()) {
      out.emplace_back(row_id, std::move(*val));
    }
  }
  return out;
}

std::optional<RowId> VersionStore::FindRowByRecordId(TableId table_id, RecordId rid) const {
  std::shared_lock<std::shared_mutex> rlock(mutex_);
  const auto tit = tables_.find(table_id.value());
  if (tit == tables_.end()) return std::nullopt;
  const auto rit = tit->second.rid_to_row.find(PackRid(rid));
  if (rit == tit->second.rid_to_row.end()) return std::nullopt;
  return rit->second;
}

bool VersionStore::HasUncommittedWrites(TableId table_id, TxnId txn_id) const {
  std::shared_lock<std::shared_mutex> rlock(mutex_);
  const auto it = txn_writes_.find(txn_id.value());
  if (it == txn_writes_.end()) return false;
  for (const auto& w : it->second) {
    if (w.table_id == table_id) return true;
  }
  return false;
}

bool VersionStore::HasAnyUncommittedWrites(TxnId txn_id) const {
  std::shared_lock<std::shared_mutex> rlock(mutex_);
  const auto it = txn_writes_.find(txn_id.value());
  return it != txn_writes_.end() && !it->second.empty();
}

Status VersionStore::CommitTxn(TxnId txn_id, Timestamp commit_ts, StorageEngine& engine) {
  std::unique_lock<std::shared_mutex> wlock(mutex_);
  const auto wit = txn_writes_.find(txn_id.value());
  if (wit == txn_writes_.end()) {
    return Status::Ok();
  }

  struct UndoStorageOp {
    std::string table_name;
    TableId table_id;
    RowId row_id;
    WriteOpKind kind;
    RecordId new_rid;
    RecordId old_rid;
    std::vector<Value> old_tuple;
  };
  std::vector<UndoStorageOp> applied;

  auto rollback_storage = [&]() {
    for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
      auto& state = tables_[it->table_id.value()];
      if (it->kind == WriteOpKind::kInsert) {
        (void)engine.DeleteRow(it->table_name, it->new_rid);
        state.row_to_rid.erase(it->row_id);
        state.rid_to_row.erase(PackRid(it->new_rid));
      } else if (it->kind == WriteOpKind::kUpdate) {
        auto res = engine.UpdateRow(it->table_name, it->new_rid, it->old_tuple);
        if (res.ok()) {
          state.rid_to_row.erase(PackRid(it->new_rid));
          state.row_to_rid[it->row_id] = res.value();
          state.rid_to_row[PackRid(res.value())] = it->row_id;
        }
      } else if (it->kind == WriteOpKind::kDelete) {
        auto res = engine.InsertRow(it->table_name, it->old_tuple);
        if (res.ok()) {
          state.row_to_rid[it->row_id] = res.value();
          state.rid_to_row[PackRid(res.value())] = it->row_id;
        }
      }
    }
  };

  for (const auto& pw : wit->second) {
    auto& state = tables_[pw.table_id.value()];
    auto cit = state.chains.find(pw.row_id);
    if (cit == state.chains.end() || cit->second == nullptr) continue;
    auto& head = cit->second;
    if (head->creator_txn != txn_id || head->begin_ts != kUncommittedTimestamp) continue;

    if (pw.kind == WriteOpKind::kInsert) {
      if (head->deleted) continue;  // Inserted and deleted in same txn: nothing to persist
      auto ins_res = engine.InsertRow(state.table_name, head->tuple);
      if (!ins_res.ok()) {
        rollback_storage();
        return Status(ins_res.error());
      }
      state.row_to_rid[pw.row_id] = ins_res.value();
      state.rid_to_row[PackRid(ins_res.value())] = pw.row_id;
      applied.push_back(UndoStorageOp{state.table_name, pw.table_id, pw.row_id,
                                      WriteOpKind::kInsert, ins_res.value(), RecordId{}, {}});
    } else if (pw.kind == WriteOpKind::kUpdate) {
      const RecordId old_rid = state.row_to_rid.at(pw.row_id);
      std::vector<Value> old_tuple = head->prev ? head->prev->tuple : std::vector<Value>{};
      if (head->deleted) {
        const Status ds = engine.DeleteRow(state.table_name, old_rid);
        if (!ds.ok()) {
          rollback_storage();
          return ds;
        }
        state.row_to_rid.erase(pw.row_id);
        state.rid_to_row.erase(PackRid(old_rid));
        applied.push_back(UndoStorageOp{state.table_name, pw.table_id, pw.row_id,
                                        WriteOpKind::kDelete, RecordId{}, old_rid,
                                        std::move(old_tuple)});
      } else {
        auto upd_res = engine.UpdateRow(state.table_name, old_rid, head->tuple);
        if (!upd_res.ok()) {
          rollback_storage();
          return Status(upd_res.error());
        }
        state.rid_to_row.erase(PackRid(old_rid));
        state.row_to_rid[pw.row_id] = upd_res.value();
        state.rid_to_row[PackRid(upd_res.value())] = pw.row_id;
        applied.push_back(UndoStorageOp{state.table_name, pw.table_id, pw.row_id,
                                        WriteOpKind::kUpdate, upd_res.value(), old_rid,
                                        std::move(old_tuple)});
      }
    } else if (pw.kind == WriteOpKind::kDelete) {
      const RecordId old_rid = state.row_to_rid.at(pw.row_id);
      std::vector<Value> old_tuple = head->prev ? head->prev->tuple : std::vector<Value>{};
      const Status ds = engine.DeleteRow(state.table_name, old_rid);
      if (!ds.ok()) {
        rollback_storage();
        return ds;
      }
      state.row_to_rid.erase(pw.row_id);
      state.rid_to_row.erase(PackRid(old_rid));
      applied.push_back(UndoStorageOp{state.table_name, pw.table_id, pw.row_id,
                                      WriteOpKind::kDelete, RecordId{}, old_rid,
                                      std::move(old_tuple)});
    }
  }

  // Publish all version timestamps atomically under wlock.
  for (const auto& pw : wit->second) {
    auto& state = tables_[pw.table_id.value()];
    auto cit = state.chains.find(pw.row_id);
    if (cit == state.chains.end() || cit->second == nullptr) continue;
    auto& head = cit->second;
    if (head->creator_txn == txn_id && head->begin_ts == kUncommittedTimestamp) {
      head->begin_ts = commit_ts;
      if (head->prev != nullptr && head->prev->end_ts == kInfinityTimestamp) {
        head->prev->end_ts = commit_ts;
      }
    }
  }

  txn_writes_.erase(wit);
  return Status::Ok();
}

void VersionStore::AbortTxn(TxnId txn_id) {
  std::unique_lock<std::shared_mutex> wlock(mutex_);
  const auto wit = txn_writes_.find(txn_id.value());
  if (wit == txn_writes_.end()) return;

  for (const auto& pw : wit->second) {
    auto tit = tables_.find(pw.table_id.value());
    if (tit == tables_.end()) continue;
    auto cit = tit->second.chains.find(pw.row_id);
    if (cit == tit->second.chains.end() || cit->second == nullptr) continue;
    if (cit->second->creator_txn == txn_id &&
        cit->second->begin_ts == kUncommittedTimestamp) {
      cit->second = std::move(cit->second->prev);
      const std::size_t cur = current_versions_.load(std::memory_order_relaxed);
      if (cur > 0) {
        current_versions_.store(cur - 1, std::memory_order_relaxed);
      }
      if (cit->second == nullptr) {
        tit->second.chains.erase(cit);
      }
    }
  }
  txn_writes_.erase(wit);
}

std::size_t VersionStore::ReclaimVersions(Timestamp oldest_active_ts) {
  std::unique_lock<std::shared_mutex> wlock(mutex_);
  std::size_t reclaimed = 0;

  for (auto& [_, state] : tables_) {
    for (auto cit = state.chains.begin(); cit != state.chains.end();) {
      std::shared_ptr<RowVersion> cur = cit->second;
      // Skip uncommitted head if present, keep versions needed by oldest_active_ts.
      std::shared_ptr<RowVersion> keep_tail = nullptr;
      for (auto node = cur; node != nullptr; node = node->prev) {
        if (node->begin_ts != kUncommittedTimestamp && node->begin_ts <= oldest_active_ts) {
          // This node is the newest committed version visible at oldest_active_ts.
          // Everything older than `node` (node->prev) can never be seen by any active txn.
          keep_tail = node;
          break;
        }
      }

      if (keep_tail != nullptr && keep_tail->prev != nullptr) {
        std::size_t count_dropped = 0;
        for (auto d = keep_tail->prev; d != nullptr; d = d->prev) {
          ++count_dropped;
        }
        keep_tail->prev.reset();
        reclaimed += count_dropped;
      }

      // If the entire chain is a single committed tombstone at or before oldest_active_ts, drop it.
      if (cit->second != nullptr && cit->second->begin_ts != kUncommittedTimestamp &&
          cit->second->begin_ts <= oldest_active_ts && cit->second->deleted &&
          cit->second->prev == nullptr) {
        ++reclaimed;
        cit = state.chains.erase(cit);
      } else {
        ++cit;
      }
    }
  }

  if (reclaimed > 0) {
    reclaimed_versions_.fetch_add(reclaimed, std::memory_order_relaxed);
    const std::size_t cur = current_versions_.load(std::memory_order_relaxed);
    current_versions_.store((cur >= reclaimed) ? (cur - reclaimed) : 0,
                            std::memory_order_relaxed);
  }
  return reclaimed;
}

VersionStoreStats VersionStore::GetStats() const {
  std::shared_lock<std::shared_mutex> rlock(mutex_);
  VersionStoreStats s;
  for (const auto& [_, state] : tables_) {
    s.total_rows += state.chains.size();
  }
  s.current_versions = current_versions_.load(std::memory_order_relaxed);
  s.reclaimed_versions = reclaimed_versions_.load(std::memory_order_relaxed);
  s.write_conflicts = write_conflicts_.load(std::memory_order_relaxed);
  return s;
}

}  // namespace reltran
