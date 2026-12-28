# RelTran-DB Transactions and MVCC Architecture

## Transaction Lifecycle

`TransactionManager` (`include/reltran/transaction_manager.hpp`) manages transaction IDs (`TxnId`), monotonic commit timestamps (`Timestamp`), and state transitions:

- `ACTIVE` -> `COMMITTED` (via `CommitWithPublisher`)
- `ACTIVE` -> `ABORTED` (via `Abort` / `ROLLBACK` / error / session close)

Invalid transitions (e.g., committing an aborted or already-committed transaction, nested `BEGIN`, or `COMMIT`/`ROLLBACK` without an active transaction) are explicitly rejected.

## Sessions and Autocommit

`Database` owns a shared `StorageEngine`, `TransactionManager`, `VersionStore`, and `LockManager`. Multiple independent `Session` objects (`db.CreateSession()`) share one `Database` instance:

- **Explicit transactions**: `BEGIN` / `BEGIN TRANSACTION`, `COMMIT`, `ROLLBACK`.
- **Autocommit**: Statements executed outside an explicit transaction run in an implicit single-statement transaction that commits on success or aborts on failure.
- **DDL concurrency**: Transactional DDL is unsupported; DDL acquires an exclusive `ddl_mutex_` and is rejected while other transactions are active.
- **Error & disconnect safety**: Failed DML/queries inside an explicit transaction abort the transaction (requiring `ROLLBACK`); `Session::~Session()` and `Database::Close()` abort remaining active transactions.

## MVCC Version Representation and Snapshot Isolation

`VersionStore` (`include/reltran/version_store.hpp`) assigns each logical row a stable monotonic `RowId` (`uint64_t`) mapped to physical `RecordId`s, preventing `SlotId` reuse or `HeapTable` relocation aliasing.

Each `RowVersion` stores: `row_id`, `creator_txn`, `begin_ts`, `end_ts`, `deleted` tombstone flag, `tuple`, and `prev` pointer (newest to oldest).

Visibility for transaction `T` at `snapshot_ts`:
1. Uncommitted versions (`begin_ts == kUncommittedTimestamp`) are visible **only** if `creator_txn == T.id` (read-your-own-writes; no dirty reads).
2. Committed versions are visible if `begin_ts <= snapshot_ts && end_ts > snapshot_ts`.

**Isolation guarantees**: Snapshot Isolation prevents dirty reads, non-repeatable reads, and lost updates (first-committer-wins). It is **not** full serializability (e.g., write-skew on disjoint rows is permitted).

**Snapshot-aware indexes**: `BTreeIndex` indexes only the latest committed state. When `T.snapshot_ts < latest_commit_ts` or `T` has local uncommitted writes on the table, `QueryPlanner` falls back to MVCC `SeqScan` (reported in `EXPLAIN`), and index executors also verify `VersionStore` visibility.

## Garbage Collection & Limitations

`VersionStore::ReclaimVersions(oldest_active_snapshot)` reclaims historical versions no longer needed by any active snapshot (triggered periodically every 64 commits and via `Database::ReclaimObsoleteVersions()`).

> **Important**: In Phase 4, MVCC version history and lock state are process-local (in-memory). Committed base state persists in `StorageEngine`, while WAL crash recovery and durable ACID transactions are deferred to Phase 5.
