#include "reltran/recovery_manager.hpp"

#include "reltran/btree_index.hpp"
#include "reltran/heap_table.hpp"
#include "reltran/page.hpp"
#include "reltran/serialization.hpp"
#include "reltran/wal.hpp"

#include <algorithm>
#include <cstring>
#include <unordered_set>

namespace reltran {

namespace {

Result<Page> DecodeAndValidatePageImage(PageId expected_id,
                                        std::uint32_t page_size,
                                        std::span<const std::byte> raw) {
  if (raw.size() != page_size) {
    return Result<Page>::Err(ErrorCode::kCorruptedData,
                             "WAL page image size mismatch with database page size");
  }
  Page page(page_size);
  std::memcpy(page.RawData().data(), raw.data(), page_size);
  if (const Status s = page.ValidateAndLoadHeader(expected_id); !s.ok()) {
    return s.error();
  }
  return page;
}

}  // namespace

Result<RecoveryReport> RecoveryManager::Recover(DiskManager& disk,
                                                const std::filesystem::path& wal_path) {
  RecoveryReport report;
  if (!std::filesystem::exists(wal_path)) {
    return report;
  }
  report.wal_present = true;

  auto scan_res = WalReader::ScanFile(wal_path, disk.DbIdentity(), true, true);
  if (!scan_res.ok()) {
    return scan_res.error();
  }
  const WalScanResult& scan = scan_res.value();
  report.had_incomplete_tail = scan.had_incomplete_tail;

  if (scan.records.empty() && !scan.had_incomplete_tail) {
    return report;
  }

  // Analysis pass: identify committed vs uncommitted transactions.
  std::unordered_set<std::uint64_t> committed_txns;
  std::unordered_set<std::uint64_t> uncommitted_txns;
  for (const auto& rec : scan.records) {
    if (rec.txn_id.value() == 0ULL) continue;
    if (rec.type == WalRecordType::kCommit) {
      committed_txns.insert(rec.txn_id.value());
      uncommitted_txns.erase(rec.txn_id.value());
    } else if (!committed_txns.contains(rec.txn_id.value())) {
      uncommitted_txns.insert(rec.txn_id.value());
    }
  }
  report.committed_txns_replayed = committed_txns.size();
  report.uncommitted_txns_undone = uncommitted_txns.size();

  // REDO pass (forward LSN order) for committed transactions.
  for (const auto& rec : scan.records) {
    if (rec.txn_id.value() == 0ULL || !committed_txns.contains(rec.txn_id.value())) {
      continue;
    }
    if (rec.type == WalRecordType::kFileAlloc) {
      if (rec.payload.size() != 8U) {
        return Result<RecoveryReport>::Err(ErrorCode::kCorruptedData,
                                           "invalid kFileAlloc WAL payload size");
      }
      BinaryReader r(rec.payload);
      const auto old_np = r.ReadU32();
      const auto new_np = r.ReadU32();
      if (!old_np.ok() || !new_np.ok()) {
        return Result<RecoveryReport>::Err(ErrorCode::kCorruptedData,
                                           "truncated kFileAlloc WAL payload");
      }
      if (disk.NumPages() < new_np.value()) {
        if (const Status s = disk.EnsurePageCount(new_np.value()); !s.ok()) {
          return s.error();
        }
        ++report.redo_records_applied;
      }
    } else if (rec.type == WalRecordType::kPageRedo) {
      auto page_res = DecodeAndValidatePageImage(rec.page_id, disk.PageSize(), rec.payload);
      if (!page_res.ok()) return page_res.error();

      if (disk.NumPages() <= rec.page_id.value()) {
        if (const Status s = disk.EnsurePageCount(rec.page_id.value() + 1U); !s.ok()) {
          return s.error();
        }
      }
      Page existing(disk.PageSize());
      bool needs_write = true;
      if (disk.ReadPage(rec.page_id, existing).ok()) {
        if (existing.PageLsn().value() >= rec.lsn.value()) {
          needs_write = false;
        }
      }
      if (needs_write) {
        if (const Status s = disk.WritePage(page_res.value()); !s.ok()) {
          return s.error();
        }
        ++report.redo_records_applied;
      }
    }
  }

  // UNDO pass (reverse LSN order) for uncommitted/aborted transactions.
  for (std::size_t idx = scan.records.size(); idx > 0; --idx) {
    const auto& rec = scan.records[idx - 1];
    if (rec.txn_id.value() == 0ULL || committed_txns.contains(rec.txn_id.value())) {
      continue;
    }
    if (rec.type == WalRecordType::kPageUndo) {
      if (rec.page_id.value() < disk.NumPages()) {
        auto page_res = DecodeAndValidatePageImage(rec.page_id, disk.PageSize(), rec.payload);
        if (!page_res.ok()) return page_res.error();
        if (const Status s = disk.WritePage(page_res.value()); !s.ok()) {
          return s.error();
        }
        ++report.undo_records_applied;
      }
    } else if (rec.type == WalRecordType::kFileAlloc) {
      if (rec.payload.size() != 8U) {
        return Result<RecoveryReport>::Err(ErrorCode::kCorruptedData,
                                           "invalid kFileAlloc WAL payload size during undo");
      }
      BinaryReader r(rec.payload);
      const auto old_np = r.ReadU32();
      const auto new_np = r.ReadU32();
      if (!old_np.ok() || !new_np.ok()) {
        return Result<RecoveryReport>::Err(ErrorCode::kCorruptedData,
                                           "truncated kFileAlloc WAL payload during undo");
      }
      if (disk.NumPages() > old_np.value()) {
        if (const Status s = disk.TruncatePages(old_np.value()); !s.ok()) {
          return s.error();
        }
        ++report.undo_records_applied;
      }
    }
  }

  // Durably sync recovered database before resetting WAL.
  if (const Status s = disk.Sync(); !s.ok()) {
    return s.error();
  }

  // Atomically replace WAL with clean checkpoint header so recovery is crash-safe and idempotent.
  const Lsn last_lsn =
      scan.records.empty() ? scan.header.checkpoint_lsn : scan.records.back().lsn;
  auto wal_res = WalManager::Open(wal_path, disk.DbIdentity());
  if (!wal_res.ok()) {
    return wal_res.error();
  }
  if (const Status s = wal_res.value()->ResetViaAtomicReplace(last_lsn); !s.ok()) {
    return s.error();
  }
  if (const Status s = wal_res.value()->Close(); !s.ok()) {
    return s.error();
  }

  return report;
}

Status RecoveryManager::VerifyIntegrity(BufferPoolManager& bpm, const Catalog& catalog) {
  for (const auto& tmeta : catalog.ListTables()) {
    auto tbl = HeapTable::Open(bpm, tmeta.first_page_id);
    if (!tbl.ok()) return Status(tbl.error());
    for (const auto& imeta : catalog.ListIndexesForTable(tmeta.id)) {
      auto idx = BTreeIndex::Open(bpm, imeta.root_page_id);
      if (!idx.ok()) return Status(idx.error());
    }
  }
  return Status::Ok();
}

}  // namespace reltran
