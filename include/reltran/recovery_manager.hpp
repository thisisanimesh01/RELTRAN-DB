#pragma once

#include "reltran/buffer_pool.hpp"
#include "reltran/catalog.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/error.hpp"

#include <cstddef>
#include <filesystem>

namespace reltran {

struct RecoveryReport {
  bool wal_present{false};
  bool had_incomplete_tail{false};
  std::size_t committed_txns_replayed{0};
  std::size_t uncommitted_txns_undone{0};
  std::size_t redo_records_applied{0};
  std::size_t undo_records_applied{0};
};

/// Idempotent crash recovery engine for RelTran-DB.
/// Runs during StorageEngine::Open before PageManager/Catalog initialization:
///   1. Scans and validates WAL identity, version, and record CRC32C checksums.
///   2. Discards any incomplete trailing record while rejecting mid-log corruption.
///   3. Replays REDO records (kFileAlloc growth + kPageRedo) for committed txns in forward LSN order.
///   4. Replays UNDO records (kPageUndo + kFileAlloc truncation) for uncommitted txns in reverse LSN order.
///   5. Syncs the database file and resets the WAL cleanly.
class RecoveryManager {
 public:
  [[nodiscard]] static Result<RecoveryReport> Recover(DiskManager& disk,
                                                      const std::filesystem::path& wal_path);

  /// Verifies structural integrity of all tables and B+ tree indexes in the catalog.
  static Status VerifyIntegrity(BufferPoolManager& bpm, const Catalog& catalog);
};

}  // namespace reltran
