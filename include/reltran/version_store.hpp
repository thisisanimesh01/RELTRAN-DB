#pragma once

#include "reltran/error.hpp"
#include "reltran/schema.hpp"
#include "reltran/storage_engine.hpp"
#include "reltran/transaction_manager.hpp"
#include "reltran/types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace reltran {

using RowId = std::uint64_t;
inline constexpr RowId kInvalidRowId = 0;

/// Single MVCC version node in a logical row's version chain (newest -> oldest).
struct RowVersion {
  RowId row_id{kInvalidRowId};
  TxnId creator_txn{TxnId::Invalid()};
  Timestamp begin_ts{kUncommittedTimestamp};
  Timestamp end_ts{kInfinityTimestamp};
  bool deleted{false};
  std::vector<Value> tuple;
  std::shared_ptr<RowVersion> prev;
};

struct VersionStoreStats {
  std::size_t total_rows{0};
  std::size_t current_versions{0};
  std::uint64_t reclaimed_versions{0};
  std::uint64_t write_conflicts{0};
};

/// Process-local MVCC version store managing stable logical RowIds, version chains,
/// transaction-local staged writes, snapshot visibility, commit publication, and GC.
/// Note: MVCC version history is in-memory during Phase 4; committed base state persists
/// in StorageEngine (WAL crash recovery is deferred to Phase 5).
class VersionStore {
 public:
  explicit VersionStore(std::size_t max_versions = 1000000U) noexcept
      : max_versions_(max_versions) {}

  /// Ensures existing committed rows from StorageEngine are loaded with stable RowIds.
  Status EnsureTableLoaded(TableId table_id,
                           const std::string& table_name,
                           StorageEngine& engine);

  /// Removes in-memory version state for a dropped table.
  void DropTableState(TableId table_id);

  /// Stages a new row insert for txn_id and returns its stable RowId.
  [[nodiscard]] Result<RowId> StageInsert(TableId table_id,
                                          TxnId txn_id,
                                          std::vector<Value> tuple);

  /// Stages an update to an existing logical row under snapshot isolation.
  Status StageUpdate(TableId table_id,
                     RowId row_id,
                     const TransactionContext& txn,
                     std::vector<Value> new_tuple);

  /// Stages a delete tombstone on an existing logical row under snapshot isolation.
  Status StageDelete(TableId table_id, RowId row_id, const TransactionContext& txn);

  /// Resolves the version of row_id visible to reader_txn at snapshot_ts.
  [[nodiscard]] std::optional<std::vector<Value>> ReadVisible(TableId table_id,
                                                              RowId row_id,
                                                              TxnId reader_txn,
                                                              Timestamp snapshot_ts) const;

  /// Scans all logical rows in table_id visible to reader_txn at snapshot_ts.
  [[nodiscard]] std::vector<std::pair<RowId, std::vector<Value>>> ScanVisible(
      TableId table_id, TxnId reader_txn, Timestamp snapshot_ts) const;

  /// Looks up the stable RowId currently mapped to a physical RecordId.
  [[nodiscard]] std::optional<RowId> FindRowByRecordId(TableId table_id, RecordId rid) const;

  /// Returns true if txn_id has any uncommitted writes on table_id.
  [[nodiscard]] bool HasUncommittedWrites(TableId table_id, TxnId txn_id) const;
  /// Returns true if txn_id has any uncommitted writes across any table.
  [[nodiscard]] bool HasAnyUncommittedWrites(TxnId txn_id) const;

  /// Publishes all staged writes for txn_id to StorageEngine and sets commit_ts.
  Status CommitTxn(TxnId txn_id, Timestamp commit_ts, StorageEngine& engine);

  /// Discards all uncommitted versions staged by txn_id.
  void AbortTxn(TxnId txn_id);

  /// Reclaims historical versions no longer needed by any active snapshot <= oldest_active_ts.
  std::size_t ReclaimVersions(Timestamp oldest_active_ts);

  [[nodiscard]] VersionStoreStats GetStats() const;

 private:
  struct TableVersionState {
    std::string table_name;
    bool loaded{false};
    RowId next_row_id{1};
    std::unordered_map<RowId, std::shared_ptr<RowVersion>> chains;
    std::unordered_map<RowId, RecordId> row_to_rid;
    std::unordered_map<std::uint64_t, RowId> rid_to_row;
  };

  enum class WriteOpKind : std::uint8_t { kInsert, kUpdate, kDelete };
  struct PendingWrite {
    TableId table_id;
    RowId row_id;
    WriteOpKind kind;
  };

  static std::uint64_t PackRid(RecordId rid) noexcept {
    return (static_cast<std::uint64_t>(rid.page_id.value()) << 16) |
           static_cast<std::uint64_t>(rid.slot_id.value());
  }

  static std::optional<std::vector<Value>> ResolveChain(const RowVersion* head,
                                                        TxnId reader_txn,
                                                        Timestamp snapshot_ts);

  mutable std::shared_mutex mutex_;
  std::size_t max_versions_;
  std::unordered_map<std::uint32_t, TableVersionState> tables_;
  std::unordered_map<std::uint64_t, std::vector<PendingWrite>> txn_writes_;
  std::atomic<std::size_t> current_versions_{0};
  std::atomic<std::uint64_t> reclaimed_versions_{0};
  std::atomic<std::uint64_t> write_conflicts_{0};
};

}  // namespace reltran
