# Changelog

All notable changes to RelTran-DB are documented in this file.

## [0.1.1] - 2026-12-29

### Fixed
- Fixed `DatabaseServer::WorkerLoop` scheduling race by holding `worker_scheduled = true` across `ProcessSessionFrame` and enforcing strict `session->mu` -> `queue_mu_` lock ordering to prevent concurrent workers on the same `ClientSession` or lock inversions.
- Fixed `DatabaseServer::AuthorizeSession` to reset `sql_session` (rolling back active transactions and clearing prepared statements) and close the TCP connection on session expiration or user revocation.
- Added `ServerConfig::max_control_queue_size` and `max_control_queue_bytes` bounds in `TcpServer` and closed overloaded connections in `DatabaseServer::SendFrame` instead of silently dropping responses.
- Repaired relative `src/` links in `docs/PLACEMENT_READINESS.md`, removed reusable example passwords from `README.md`, and clarified deterministic mutational testing vs coverage-guided fuzzing in `SECURITY.md` and `docs/PLACEMENT_READINESS.md`.

## [0.1.0] - 2026-12-29

### Added (P7-M8)
- Added `docs/PLACEMENT_READINESS.md` with project summary, evidence-backed resume bullets, key trade-offs, code walkthrough, 5/10/20-minute demo outlines, and 42 grounded technical interview Q&As.
- Synchronized `v0.1.0` release metadata across CMake, CLI, server, SDK, `CHANGELOG.md`, and `docs/ROADMAP.md` (47/47 milestones complete).

### Added (P7-M7)
- Completed independent final release audit in `docs/RELEASE_AUDIT.md` (121/121 tests passing across Debug/Release/ASan+UBSan/TSan, 77.4% line / 84.8% function / 39.0% branch GCC 13 coverage, Docker/CMake-install/fuzz/crash-recovery verification, **GO** decision for `v0.1.0`).

### Added (P7-M6)
- Added multi-stage `Dockerfile` (non-root `reltran` user, persistent `/var/lib/reltran/data` volume, `HEALTHCHECK`, `SIGTERM` graceful shutdown, loopback-only default boundary) and `.dockerignore`.
- Added 17-step end-to-end demonstration script `examples/demo_e2e.sh` and rewrote `README.md` with Mermaid architecture diagram, quick start, SDK example, verified benchmarks, and security boundary documentation.

### Added (P7-M5)
- Added CMake `GNUInstallDirs` install rules for `reltran`, `reltran_server`, `reltran_client`, `libreltran_core.a`, `libreltran_client_sdk.a`, and `include/reltran/*.hpp`.
- Added `Linux Clang Build & Test (Release)` CI job in `.github/workflows/ci.yml` and documented platform support & SDK linkage in `docs/INSTALLATION.md`.

### Added (P7-M4)
- Added 6 deterministic mutational fuzz targets in `tests/fuzz_targets_test.cpp` (SQL parser, wire protocol decoders, WAL decoders, page/slotted-page/tuple deserializers, credential store parser, and backup manifest parser; 30,000 total fuzz executions per run under ASan+UBSan).
- Expanded `SECURITY.md` with threat model, trust boundaries, loopback-only transport boundary, fuzzing documentation, and vulnerability reporting guidance.

### Added (P7-M3)
- Added `benchmarks/comparative_bench.cpp` (`reltran_comparative_bench`) comparing embedded RelTran-DB against SQLite (`PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;`) across 1,000-row and 10,000-row datasets, exporting `benchmarks/results/comparative_results.csv` and `comparative_results.json` and updating `docs/BENCHMARKS.md`.

### Added (P7-M2)
- Implemented read-only transaction commit fast path (`VersionStore::HasAnyUncommittedWrites`, `TransactionManager::CommitReadOnly`, and `DatabaseImpl::CommitTransaction` bypass of `F_FULLFSYNC` and exclusive `index_read_mutex` for read-only transactions), improving embedded `ExecutePrepared` p50 from `5,101.62 us` to `12.42 us` (410x) and 32-client server point lookups from `182.5 ops/s` to `38,757.9 ops/s` (212x) while preserving full MVCC snapshot isolation and durable WAL commits for writes.

### Added (P7-M1)
- Added `benchmarks/profile_bench.cpp` (`reltran_profile_bench`) and `docs/PERFORMANCE_ANALYSIS.md` with embedded stage breakdowns, wire serialization timings, `/usr/bin/time -l` resource metrics, standalone `reltran_server` RSS (`4,912 KiB`), and macOS `sample` call-graph evidence identifying read-only autocommit `F_FULLFSYNC` + `index_read_mutex` serialization as the root cause of the ~250 ops/s plateau.

### Added (P6-M7)
- Extended `BufferPoolManager` with atomic `HitCount()`/`MissCount()` counters and `DatabaseServer` with uptime, request latency tracking (`total_latency_us`, `max_latency_us`), configurable `slow_query_threshold` logging (omitting parameter values and credentials), WAL/transaction/buffer-pool metrics, and admin-only `kAdminStatsReq`/`kAdminStatsResp` JSON endpoint.
- Added `ClientConnection::AdminStats()` to `reltran_client_sdk` and `.stats` interactive command to `reltran_client`.
- Added `benchmarks/server_bench.cpp` (`reltran_server_bench`) and `tests/observability_soak_test.cpp` (admin stats RBAC, multi-client soak + restart persistence, and 12-step end-to-end demo).

### Added (P6-M6)
- Implemented parameterized prepared statements (`?` placeholder) across `sql_lexer`, `sql_ast` (`ParamExpr`), `sql_parser`, `sql_binder` (`BoundParam` + `BindPreparedParams` type/NULL validation without string concatenation), and `Session::Prepare`/`ExecutePrepared`/`ClosePrepared` with bounded cache (`64`) and `Catalog::SchemaVersion()` schema-change invalidation.
- Wired `kPrepareReq`/`kPrepareResp`/`kExecuteReq`/`kCloseStmtReq`/`kCloseStmtResp` in `DatabaseServer` (enforcing execution-time RBAC authorization) and `ClientPreparedStatement` in `reltran_client_sdk`.
- Added `tests/prepared_statement_test.cpp`.

### Added (P6-M5)
- Implemented `reltran_client_sdk` (`client_sdk.hpp`, `client_sdk.cpp`) with RAII `ClientConnection`, `ClientConfig`, and `ClientTransaction`.
- Implemented standalone `reltran_client` CLI (`src/client_main.cpp`) with `--host`, `--port` (default `7432`), `--user`, no-echo password input / `RELTRAN_PASSWORD`, `-c`/`-f`/REPL, table and `--json` output, and non-interactive exit codes.
- Added `examples/client_sdk_example.cpp`, `tests/client_sdk_test.cpp`, and `docs/CLIENT_SDK.md`.

### Added (P6-M4)
- Implemented `AuthManager` (`auth.hpp`, `auth.cpp`) using OpenSSL `libcrypto` PBKDF2-HMAC-SHA256 (`100,000` iterations), 16-byte CSPRNG salts, `CRYPTO_memcmp` constant-time verification, `0600` atomic credential persistence, brute-force throttling, and `admin`/`read_write`/`read_only` roles.
- Enforced centralized bound-AST authorization (`AuthorizeBoundStatement` via `Session::ExecuteScriptAuthorized`), session lifetime expiration, and strict loopback-only binding in `ServerConfig::Validate()`.
- Added `--users` and `--init-admin` to `reltran_server`, `tests/auth_test.cpp`, `docs/AUTHENTICATION.md`, and `SECURITY.md`.

### Added (P6-M3)
- Implemented `DatabaseServer` (`db_server.hpp`, `db_server.cpp`) integrating `TcpServer` and `WireProtocol` with `sql::Database` via independent per-connection `sql::Session`s, per-connection request serialization, bounded worker thread pool, bounded work queue, disconnect transaction rollback/lock cleanup, and race-free `ServerMetricsSnapshot`.
- Wired `reltran_server` (`src/server_main.cpp`) to `DatabaseServer` and added `tests/db_server_test.cpp`.

### Added (P6-M2)
- Implemented original versioned binary wire protocol (`wire_protocol.hpp`, `wire_protocol.cpp`) with 20-byte big-endian frame headers, incremental `FrameDecoder` (pre-allocation length bounds), typed `Value`/`NULL` encoding, sanitized error responses, and reserved prepared-statement/cancellation/admin message types.
- Added `tests/wire_protocol_test.cpp` (round-trips, coalesced/split frames, malformed-input fuzzing, and real TCP socket framing) and `docs/WIRE_PROTOCOL.md`.

### Added (P6-M1)
- Implemented standalone `reltran_server` executable and event-driven nonblocking `TcpServer` (`net_socket.hpp/.cpp`, `tcp_server.hpp/.cpp`) using `kqueue` on macOS and `epoll` on Linux.
- Added RAII `SocketHandle`, IPv4/IPv6 loopback-only default listener with ephemeral port support, bounded per-connection input/output buffers, connection limits, idle & handshake timeouts, graceful `SIGINT`/`SIGTERM` shutdown, `tests/tcp_server_test.cpp`, and `docs/SERVER_GUIDE.md`.

### Added (P5-M7)
- Added `benchmarks/durability_bench.cpp` (`reltran_durability_bench`) measuring durable commit throughput/latency (1, 2, 4, 8 threads), WAL bytes/txn, checkpoint, backup, restore, and crash recovery latency.
- Added end-to-end ACID, `fork()` crash recovery, checkpoint, and backup/restore validation in `tests/acid_validation_test.cpp`.
- Added `docs/RECOVERY.md` and `docs/BACKUP_RESTORE.md`, and updated `README.md`, `docs/ROADMAP.md`, and `docs/BENCHMARKS.md`.

### Added (P5-M6)
- Added deterministic fault injection and corruption detection test suite (`tests/fault_injection_test.cpp`) covering torn writes, corrupted page/free-list/index headers, mid-log WAL corruption, `WalManager::FaultPoint` I/O hooks, interrupted backup staging, and a multi-table/multi-index child-process crash matrix validated against a reference model.

### Added (P5-M5)
- Implemented quiesced/checkpointed `BackupManager` (`backup.hpp`, `backup.cpp`), `Database::Backup()`, and `Database::Restore()` with CRC32C-verified `backup.manifest`, atomic temporary-directory staging, path-traversal/symlink rejection, and existing-destination protection.
- Added CLI `--backup`, `--restore`, and interactive `.backup` commands in `src/main.cpp`, plus `tests/backup_restore_test.cpp`.

### Added (P5-M4)
- Implemented idempotent `RecoveryManager` (`recovery_manager.hpp`, `recovery_manager.cpp`) running automatically on `StorageEngine::Open` / `Database::Open`: validates DB/WAL identity, handles incomplete WAL tails, replays REDOs for committed transactions in forward LSN order, undoes uncommitted physical changes in reverse LSN order, verifies heap/B+ tree structural integrity, and resets WAL cleanly.
- Added POSIX `flock(LOCK_EX | LOCK_NB)` exclusive database ownership in `FileHandle::TryLockExclusive()` and `DiskManager::Create`/`Open`.
- Added real `fork()` child-process crash recovery and exclusive-lock tests in `tests/crash_recovery_test.cpp`.

### Added (P5-M3)
- Implemented synchronized checkpointing (`Database::Checkpoint()`, SQL `CHECKPOINT;` statement, and `WalManager::CheckpointAndRotate()`) with dirty-page flushing, database sync, `kCheckpoint` record publication, atomic `.ckpt_tmp` WAL rotation, and parent-directory synchronization (`FileHandle::SyncParentDirectory()`).
- Added configurable auto-checkpoint threshold (`Database::SetAutoCheckpointThreshold()`, default 4 MiB) and `tests/checkpoint_test.cpp`.

### Added (P5-M2)
- Integrated `WalManager` with `StorageEngine`, `BufferPoolManager`, `PageManager`, and `DatabaseImpl` for durable commit ordering (`kBegin`, `kPageUndo`, `kPageRedo`, `kFileAlloc`, `kCommit`, `kAbort`) and WAL-before-data LSN enforcement (`wal_->FlushTo(page.PageLsn())` before any page write or eviction).
- Added 64-bit `db_identity_` to `DiskManager` header page (`[28..40)`), `EnsurePageCount`/`TruncatePages` helpers, WAL-protected autocommit DDL execution, and fail-closed state on post-sync I/O failures.
- Added durable commit ordering and fault-hook tests in `tests/durable_commit_test.cpp`.

### Added (P5-M1)
- Persistent Write-Ahead Logging (WAL) subsystem (`wal.hpp`, `wal.cpp`) with `WalHeader`, `WalRecord`, `WalWriter`, `WalReader`, and `WalManager` supporting monotonic LSNs, CRC32C checksums, little-endian serialization, database identity validation, and incomplete-tail vs. mid-log corruption detection.
- Documented binary WAL layout in `docs/WAL_FORMAT.md` and added WAL tests in `tests/wal_test.cpp`.

### Added (P4-M7)
- Periodic and explicit MVCC garbage collection (`Database::ReclaimObsoleteVersions()`) and unified `DatabaseStats` (`GetStats()`) reporting active/committed/aborted transactions, write conflicts, deadlocks, lock waits, current/reclaimed versions, and oldest active snapshot.
- Added `RELTRAN_ENABLE_TSAN` CMake option, `tsan` preset in `CMakePresets.json`, and `Linux TSan` job in `.github/workflows/ci.yml`.
- Added snapshot-preservation GC tests and seeded 4-thread reference-model stress tests in `tests/version_reclamation_test.cpp`.
- Added `docs/TRANSACTIONS.md` and `docs/CONCURRENCY.md`, and updated `README.md`, `docs/ROADMAP.md`, and `docs/BENCHMARKS.md`.

### Added (P4-M6)
- Multi-threaded concurrent reader/writer tests (`tests/concurrent_execution_test.cpp`) covering the `accounts` demo, partitioned writers alongside a long-lived snapshot reader, and 8-worker mixed read/write balance transfer invariants.
- Multi-threaded concurrency benchmark (`benchmarks/concurrency_bench.cpp`, target `reltran_concurrency_bench`) measuring throughput and p50/p95/p99 latency across 1, 2, 4, and 8 worker threads.

### Added (P4-M5)
- Fail-closed database guard (`failed_closed_`) on unrecoverable storage/I/O errors during commit publication (`database.hpp`, `database.cpp`).
- Deterministic 2-transaction SQL deadlock, 3-transaction wait-for cycle, victim cleanup, and multi-statement rollback consistency tests in `tests/deadlock_rollback_test.cpp`.

### Added (P4-M4)
- `LockManager` (`lock_manager.hpp`, `lock_manager.cpp`) supporting shared/exclusive locks on logical `RowId`s and unique index keys, lock upgrades, bounded waiting, cancellation, and wait-for graph tracking.
- Integrated row/index-key locking and first-committer-wins write-write conflict detection into `Database::ExecuteStatementInTxn`.
- Lock compatibility, timeout, cancellation, write-conflict, and PK insert race tests in `tests/lock_manager_test.cpp`.

### Added (P4-M3)
- Full MVCC snapshot isolation integrated into `Database`, `Session`, `SeqScanExecutor`, `IndexPointScanExecutor`, `IndexRangeScanExecutor`, `QueryPlanner`, and `EXPLAIN`.
- Snapshot-aware index fallback: `QueryPlanner` falls back to MVCC `SeqScan` (and `EXPLAIN` reports it) when `snapshot_ts < latest_commit_ts` or local uncommitted writes exist, while `IndexPointScan`/`IndexRangeScan` also verify `VersionStore` visibility.
- Snapshot isolation, dirty-read prevention, repeatable reads, joins, rollback, and write-skew documentation tests in `tests/snapshot_isolation_test.cpp`.

### Added (P4-M2)
- `VersionStore` (`version_store.hpp`, `version_store.cpp`) implementing stable logical `RowId`s, MVCC `RowVersion` chains, transaction-local staged inserts/updates/deletes, read-your-own-writes, tombstones, old-version retention, and compensation on storage errors.
- Unit and integration tests in `tests/mvcc_versions_test.cpp`.

### Added (P4-M1)
- `TransactionManager` (`transaction_manager.hpp`, `transaction_manager.cpp`) with `ACTIVE`/`COMMITTED`/`ABORTED` state machine, monotonic `TxnId` and commit timestamps, and active transaction registry.
- Shared `Database` and independent `Session` model (`database.hpp`, `database.cpp`) supporting `BEGIN [TRANSACTION]`, `COMMIT`, `ROLLBACK`, autocommit, and serialized DDL concurrency guards.
- `ReadPageGuard` / `WritePageGuard` with per-frame `std::shared_mutex` latches in `BufferPoolManager`, plus thread-safe `PageManager` and `Catalog` synchronization.
- Lifecycle and concurrency guard tests in `tests/txn_lifecycle_test.cpp`.

### Added (P3-M7)
- `EXPLAIN` and `EXPLAIN ANALYZE` execution for `SELECT` statements in `Database::ExecuteBound` (`src/database.cpp`) with operator names, estimated cardinality/cost, actual row counts, and operator/total execution timings.
- Local interactive and batch SQL CLI (`src/main.cpp`) supporting `-c`/`--command`, `-f`/`--file`, `.help`, `.tables`, `.flush`, `.version`, `.exit`/`.quit`, formatted table output, and `NULL` display.
- SQLite differential test suite and reproducible `departments`/`employees` demo in `tests/sql_differential_test.cpp`.
- End-to-end SQL point-lookup and `HashJoin`+`GROUP BY` benchmarks in `benchmarks/storage_bench.cpp` and `docs/BENCHMARKS.md`.
- Added `docs/SQL_REFERENCE.md` and `docs/QUERY_ENGINE.md`.

### Added (P3-M6)
- Logical and physical query planner (`query_planner.hpp`, `query_planner.cpp`) with table cardinality estimation and cost modeling.
- Optimization passes: constant folding, scan elimination for provably false `WHERE` predicates, predicate pushdown (respecting `LEFT JOIN` semantics), `IndexPointScan`/`IndexRangeScan` selection, `HashJoin` selection for equality joins, and cardinality-based inner-join ordering.
- Integrated `BuildQueryPlan` and `BuildPhysicalOperators` into `Database::Execute`.
- Equivalence and optimizer tests in `tests/sql_optimizer_test.cpp`.

### Added (P3-M5)
- `SortExecutor`, `HashAggregateExecutor` (`GROUP BY`, `HAVING`, `COUNT(*)`, `COUNT`, `SUM`, `AVG`, `MIN`, `MAX`), `NestedLoopJoinExecutor`, and `HashJoinExecutor` (`query_operators_ext.hpp`, `query_operators_ext.cpp`).
- Integrated multi-table `INNER`/`LEFT`/`CROSS` joins, `GROUP BY`, `HAVING`, and `ORDER BY` into `Database::Execute`.
- Tests in `tests/sql_joins_agg_test.cpp`.

### Added (P3-M4)
- Volcano/iterator physical execution engine (`query_executor.hpp`, `query_executor.cpp`) with `Values`, `SeqScan`, `IndexPointScan`, `IndexRangeScan`, `Filter`, `Projection`, `Offset`, `Limit`, and `Distinct` operators.
- End-to-end single-table `SELECT` execution in `Database::Execute`.
- Operator and query tests in `tests/query_executor_test.cpp`.

### Added (P3-M3)
- `Database` SQL session/execution facade (`database.hpp`, `database.cpp`) supporting `CREATE/DROP TABLE`, `CREATE/DROP INDEX`, `PRIMARY KEY` & `UNIQUE` enforcement, multi-row `INSERT`, conditional `UPDATE`, and conditional `DELETE`.
- DDL/DML persistence and constraint tests in `tests/sql_ddl_dml_test.cpp`.

### Added (P3-M2)
- SQL three-valued logic (`TriBool`), numeric coercion, checked arithmetic, division-by-zero/NaN handling, and value comparison (`sql_types.hpp`, `sql_types.cpp`).
- Semantic binder (`sql_binder.hpp`, `sql_binder.cpp`) resolving tables, aliases, wildcards, column types, aggregates, and `GROUP BY`/`ORDER BY` rules.
- Unit tests in `tests/sql_binder_test.cpp`.

### Added (P3-M1)
- Original SQL lexer (`sql_lexer.hpp`, `sql_lexer.cpp`) with source locations, comments, escaped quotes, and token/size limits.
- Strongly typed `std::unique_ptr`/`std::variant` SQL AST (`sql_ast.hpp`) and recursive-descent/precedence-climbing parser (`sql_parser.hpp`, `sql_parser.cpp`).
- Unit tests in `tests/sql_parser_test.cpp`.

### Added (P2-M6)
- End-to-end storage integration tests (`tests/storage_integration_test.cpp`) covering `Catalog` + `HeapTable` + `BTreeIndex` persistence, randomized B+ tree oracle stress testing, and `BufferPoolManager` corruption detection.
- Extended `benchmarks/storage_bench.cpp` with `HeapTable`, `BTreeIndex`, and `BufferPoolManager` benchmarks.

### Added (P2-M5)
- `LruKReplacer` (default K=2) with scan-resistant backward K-distance eviction (`lru_k_replacer.hpp`, `lru_k_replacer.cpp`).
- Thread-safe `BufferPoolManager` and RAII `PageGuard` with pinning, dirty-page tracking, eviction, flushing, and page deletion (`buffer_pool.hpp`, `buffer_pool.cpp`).
- Unit and multithreaded buffer pool tests in `tests/buffer_pool_test.cpp`.

### Added (P2-M4)
- Disk-backed `BTreeIndex` (`btree_index.hpp`, `btree_index.cpp`) over `PageManager` with `Get`, `RangeScan`, `Insert` (leaf/internal splitting), `Remove` (sibling borrow, merge, root collapse), and `VerifyInvariants()`.
- Multi-level split, persistence, and deletion/collapse tests in `tests/btree_index_test.cpp`.

### Added (P2-M3)
- `ColumnType`, `Column`, `Value`, and `Schema` with null-bitmap tuple encoding/decoding and schema serialization (`schema.hpp`, `schema.cpp`).
- `HeapTable` over `PageManager` and `SlottedPage` supporting insert, get, update (with relocation), delete, scan, and drop (`heap_table.hpp`, `heap_table.cpp`).
- Persistent `Catalog` storing table and index metadata across database restarts (`catalog.hpp`, `catalog.cpp`).
- Unit and persistence tests in `tests/heap_catalog_test.cpp`.

### Added (P2-M2)
- `SlottedPage` variable-length record manager over `Page::Payload()` with slot directory, insert, get, atomic update, delete, and automatic dead-space compaction (`slotted_page.hpp`, `slotted_page.cpp`).
- Unit tests in `tests/slotted_page_test.cpp`.

### Added (P2-M1)
- `PageManager` with persistent LIFO free-page list, page allocation/deallocation/reuse, catalog root pointer, and persistent Free-Space Map (FSM) (`page_manager.hpp`, `page_manager.cpp`).
- Unit and persistence tests in `tests/page_manager_test.cpp`.

### Added (P1-M5)
- Phase 1 engineering audit: added strict `PageType` validation in `Page::ValidateAndLoadHeader`.
- Added regression tests for invalid `PageType` and directory-open error handling.
- Added lightweight storage and serialization benchmark (`benchmarks/storage_bench.cpp`, `reltran_bench`).

### Added (P1-M4)
- 4096-byte `Page` abstraction with 24-byte little-endian header and CRC32C checksums (`page.hpp`, `page.cpp`).
- `DiskManager` with database file header, checked `PageId`-to-offset mapping, page allocation, reading, writing, synchronization, reopening, and corruption/truncation detection (`disk_manager.hpp`, `disk_manager.cpp`).
- Documented database file and page formats in `docs/STORAGE_FORMAT.md`.
- Unit and cross-process persistence tests in `tests/disk_manager_test.cpp`.

### Added (P1-M3)
- CRC32C (Castagnoli) checksum implementation (`checksum.hpp`, `checksum.cpp`).
- Portable little-endian `BinaryWriter`, `SpanWriter`, `BinaryReader`, and `FileMetadata` (`serialization.hpp`, `serialization.cpp`).
- RAII `FileHandle` with POSIX `pread`/`pwrite`, `EINTR` & partial I/O handling, `fsync`/`F_FULLFSYNC`, and structured errno mapping (`file_io.hpp`, `file_io.cpp`).
- Unit tests in `tests/serialization_io_test.cpp`.

### Added (P1-M2)
- Strongly typed identifiers (`PageId`, `SlotId`, `RecordId`, `TxnId`, `TableId`, `IndexId`, `Lsn`, `FileOffset`).
- Structured `ErrorCode`, `Error`, `Status`, and `Result<T>` error handling.
- Checked integer arithmetic (`CheckedAdd`, `CheckedSub`, `CheckedMul`, `CheckedCast`).
- `DatabaseConfig`, `ResourceLimits`, and input validation helpers.
- Thread-safe `Logger` with level filtering and custom sink support.

### Added (P1-M1)
- Initial repository structure (`include/reltran/`, `src/`, `tests/`, `docs/`, `.github/`).
- CMake + Ninja C++20 build system with `debug`, `release`, and `asan-ubsan` presets.
- GoogleTest integration and initial version unit tests.
- GitHub Actions CI workflow (Linux Debug/Release, macOS Debug/Release, Linux ASan/UBSan).
- Architecture, roadmap, storage format, and agent convention documentation.
