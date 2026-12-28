# RelTran-DB Concurrency Control and Synchronization

## Lock Manager

`LockManager` (`include/reltran/lock_manager.hpp`) provides `kShared` and `kExclusive` locks on two resource granularities:
- `LockResource::Row(TableId, RowId)` for row-level `UPDATE`/`DELETE` mutations.
- `LockResource::IndexKey(IndexId, int64_t)` for unique/`PRIMARY KEY` insert and key-update protection.

Features include lock upgrades (`kShared -> kExclusive` when sole holder), bounded waiting (`std::condition_variable::wait_until`), transaction cancellation, and wait-for graph cycle detection.

## Deadlock Detection and Rollback

When a transaction blocks in `AcquireLock`, `LockManager` updates `wait_for_` edges and runs DFS cycle detection (`FindCycleLocked()`). Upon detecting a cycle, it deterministically selects the youngest transaction (highest `TxnId`) as the victim, cancels it, and wakes waiters. The victim aborts and releases all held locks (`ReleaseAll`), allowing surviving transactions to proceed.

Uncommitted writes are staged in `VersionStore` chains and never written to `HeapTable`/`BTreeIndex` until commit, making rollback of uncommitted transactions instant and non-destructive. At commit publication, `VersionStore::CommitTxn` applies mutations to `StorageEngine` with reverse compensation on ordinary errors, and `Database` enters a fail-closed state (`failed_closed_`) if an unrecoverable I/O/corruption error occurs.

## Lock Acquisition Ordering

To prevent internal latch deadlocks, locks are strictly acquired in the following order:
1. `Database::ddl_mutex_` (shared for DML/SELECT, unique for DDL)
2. `LockManager::mutex_` (never held while waiting on `cv_` or calling `VersionStore`/`StorageEngine`)
3. `TransactionManager::commit_mutex_`
4. `VersionStore::mutex_`
5. `Catalog::mutex_`
6. `BufferPoolManager::mutex_` (short metadata lookup, released before acquiring frame latch)
7. `BufferPoolManager::frame_latches_[fid]` (`ReadPageGuard` / `WritePageGuard`; unlocked before unpinning)
8. `BufferPoolManager::disk_io_mutex_` / `PageManager::mutex_`
