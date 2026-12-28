# RelTran-DB Crash Recovery & Durability Architecture

## 1. Recovery Design: Physical Undo+Redo with No-Steal MVCC Staging

RelTran-DB pairs in-memory MVCC transaction staging (`VersionStore`) with physical page-level Write-Ahead Logging (`WalManager`) and automatic startup recovery (`RecoveryManager`):

1. **No-Steal Uncommitted Staging**: Active transactions stage row inserts, updates, and deletes in `VersionStore`. Uncommitted row mutations never reach `BufferPoolManager` or disk pages.
2. **WAL-Before-Data Ordering**: During commit (`DatabaseImpl::CommitTransaction`) or autocommit DDL:
   - `WalManager::BeginWalTxn` appends `kBegin`.
   - Before any dirty page is written to disk or evicted from `BufferPoolManager` (or modified by `PageManager`), `kPageUndo` (first-touch before-image) and `kPageRedo` (finalized `Page::RawData()` after-image) are appended, and `Page::SetLsn` stamps the redo LSN.
   - `BufferPoolManager` and `PageManager` enforce `WalManager::FlushTo(page.PageLsn())` before any `DiskManager::WritePage` call.
   - `WalManager::CommitWalTxn` appends `kCommit` and durably syncs the WAL (`F_FULLFSYNC` on macOS, `fsync` on Linux).
3. **Failure Semantics**:
   - Failures before `kCommit` is durably synced abort the WAL transaction (`kAbort`) and leave the database recoverable to the pre-commit state.
   - Failures during or after durable WAL sync enter `failed_closed` mode (`Database::IsFailedClosed()`), rejecting further SQL statements until reopened and recovered.

## 2. Checkpointing (`Database::Checkpoint()` / `CHECKPOINT;`)

Under exclusive `ddl_mutex` + `index_read_mutex`:
1. Flush all dirty pages from `BufferPoolManager` (`FlushAllPages()`).
2. Durably sync the database file (`DiskManager::Sync()`).
3. Append a `kCheckpoint` record to the WAL and sync.
4. Stage a rotated WAL (`.ckpt_tmp`) with updated `checkpoint_lsn`, sync, atomically `rename()` over `<db>.wal`, and sync the parent directory (`FileHandle::SyncParentDirectory()`).

Auto-checkpoint triggers automatically after commits when WAL size exceeds `Database::SetAutoCheckpointThreshold` (default: 4 MiB).

## 3. Startup Crash Recovery (`RecoveryManager::Recover`)

`StorageEngine::Open` runs `RecoveryManager::Recover` before initializing `PageManager` or `Catalog`:
1. Acquires an exclusive advisory lock (`flock(LOCK_EX | LOCK_NB)`) on the database file to prevent concurrent multi-process access.
2. Scans `<db>.wal`, validating `kWalMagic`, `kWalFormatVersion`, `db_identity`, and record CRC32C checksums. Incomplete trailing records are safely truncated; mid-log corruption or identity mismatch fails closed.
3. **REDO Pass (Forward LSN)**: For committed transactions (`kCommit` present), ensures `DiskManager::EnsurePageCount` for `kFileAlloc` and applies `kPageRedo` images where `existing.PageLsn() < rec.lsn`.
4. **UNDO Pass (Reverse LSN)**: For uncommitted/aborted transactions, restores `kPageUndo` before-images and truncates `kFileAlloc` expansions via `DiskManager::TruncatePages`.
5. Durably syncs the database file, resets the WAL cleanly (making recovery idempotent), and verifies heap and B+ tree root integrity (`RecoveryManager::VerifyIntegrity`).

## 4. Scope & Limitations

- Single-node local storage durability only (no replication or distributed consensus).
- Snapshot Isolation is the supported isolation level (permits write-skew; not full serializability).
- Advisory `flock` prevents concurrent RelTran-DB processes from opening the same database read-write, but external processes ignoring `flock` are not blocked.
