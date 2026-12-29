# RelTran-DB — Placement & Technical Interview Readiness

## 1. Concise Project Summary

**RelTran-DB** (`v0.1.0`) is an original relational transactional database engine built from scratch in **Modern C++20** (no wrapper over SQLite, RocksDB, or PostgreSQL). It implements persistent 4096-byte CRC32C-checksummed pages, slotted heap tables, disk-backed B+ tree indexes, an LRU-K buffer pool with per-frame shared/exclusive latches, a SQL compiler/cost-based planner/Volcano executor, MVCC snapshot isolation with wait-for graph deadlock detection, physical Undo+Redo Write-Ahead Logging with `fork()`-tested crash recovery, and an event-driven loopback TCP server (`kqueue`/`epoll`) with OpenSSL PBKDF2-HMAC-SHA256 authentication, RBAC, prepared statements, and a C++20 client SDK.

## 2. Architecture & Technology Stack

- **Language & Build**: Modern C++20 (`-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror`), CMake 3.22+, Ninja, GoogleTest, OpenSSL `libcrypto`.
- **Storage & Buffer Layer**: `FileHandle` (POSIX `pread`/`pwrite`/`fsync`/`F_FULLFSYNC`/`flock`), `DiskManager`, `PageManager` (free-list + Free-Space Map), `SlottedPage`, `HeapTable`, `Catalog`, `BTreeIndex`, `BufferPoolManager` (`LruKReplacer`, `ReadPageGuard`/`WritePageGuard`).
- **SQL Engine**: `sql_lexer`, `sql_parser` (recursive-descent + precedence climbing), `sql_binder` (3-valued logic), `query_planner` (constant folding, predicate pushdown, index/hash-join selection), `query_executor` (Volcano `Init`/`Next`/`Close`).
- **Transactions & Durability**: `TransactionManager`, `VersionStore` (stable `RowId`, MVCC chains), `LockManager` (wait-for graph), `WalManager` (Undo+Redo), `RecoveryManager`, `BackupManager`.
- **Networking & Ecosystem**: `TcpServer` (`kqueue`/`epoll`), 20-byte big-endian `WireProtocol` v1, `DatabaseServer` (fair round-robin worker pool), `AuthManager` (PBKDF2-HMAC-SHA256), `reltran_client_sdk`, `reltran_client`, `reltran_server`, `reltran`.

## 3. Evidence-Backed Resume Bullets

- **Engineered a relational transactional database engine from scratch in Modern C++20** across 47 milestones (storage, B+ tree indexing, SQL engine, MVCC, WAL recovery, and TCP server), validated by **121 automated tests** across Debug, Release, ASan+UBSan, and TSan with **77.4% line / 84.8% function** GCC 13 coverage.
- **Designed MVCC snapshot isolation with wait-for graph deadlock detection and Undo+Redo WAL**, verified via `fork()` child-process crash matrices, fault injection, and differential testing against SQLite (`sqlite3`).
- **Identified and eliminated a 94%–96% `F_FULLFSYNC` bottleneck on read-only autocommit queries** via macOS `sample` profiling, implementing a read-only commit fast path that improved embedded prepared-lookup p50 latency **410x** (`5,101.62 us` to `12.42 us`) and 32-client TCP server throughput **212x** (`182.5` to `38,757.9 ops/s`).
- **Built an event-driven `kqueue`/`epoll` TCP server, binary wire protocol, and C++20 SDK** with OpenSSL PBKDF2-HMAC-SHA256 (`0600` atomic store), bound-AST RBAC, reconnect-resistant auth throttling, `?` prepared statements, and **30,000** deterministic ASan+UBSan mutational test executions across 6 parser/decoder targets.

## 4. Key Design Decisions & Trade-Offs

| Decision | Chosen Approach | Trade-Off / Rationale |
| --- | --- | --- |
| Page latching | Per-frame `std::shared_mutex` (`ReadPageGuard`/`WritePageGuard`) | Separates buffer-pool metadata lock from page payload latches; prevents holding `mutex_` during disk I/O. |
| MVCC identity | Logical `RowId` mapped to physical `RecordId` | Heap updates relocate tuples; `RowId` prevents stale `RecordId` aliasing across version chains. |
| Snapshot index safety | `CanUseCurrentIndexes` checks `snapshot_ts` + uncommitted writes | Current `BTreeIndex` is single-version; older snapshots safely fall back to `SeqScan` over `VersionStore` to never miss historical rows. |
| WAL strategy | Physical Undo+Redo (`kBegin`, `kPageUndo`, `kPageRedo`, `kFileAlloc`, `kCommit`, `kAbort`) | Simpler and provably idempotent recovery across crashes during recovery itself, at the cost of larger WAL records vs physiological logging. |
| Transport security | Strictly loopback-only (`127.0.0.1`, `::1`) without TLS in `v0.1.0` | Refuses plaintext credential exposure over untrusted networks rather than shipping unverified TLS. |

## 5. Important Source Files & Code Walkthrough

- Storage & Buffer Pool: [src/storage_engine.cpp](../src/storage_engine.cpp), [src/buffer_pool.cpp](../src/buffer_pool.cpp), [src/btree_index.cpp](../src/btree_index.cpp), [src/slotted_page.cpp](../src/slotted_page.cpp)
- SQL & Optimizer: [src/sql_parser.cpp](../src/sql_parser.cpp), [src/sql_binder.cpp](../src/sql_binder.cpp), [src/query_planner.cpp](../src/query_planner.cpp), [src/query_executor.cpp](../src/query_executor.cpp)
- MVCC & Recovery: [src/transaction_manager.cpp](../src/transaction_manager.cpp), [src/version_store.cpp](../src/version_store.cpp), [src/lock_manager.cpp](../src/lock_manager.cpp), [src/wal.cpp](../src/wal.cpp), [src/recovery_manager.cpp](../src/recovery_manager.cpp)
- Server, Auth & SDK: [src/tcp_server.cpp](../src/tcp_server.cpp), [src/db_server.cpp](../src/db_server.cpp), [src/auth.cpp](../src/auth.cpp), [src/wire_protocol.cpp](../src/wire_protocol.cpp), [src/client_sdk.cpp](../src/client_sdk.cpp)

## 6. Interview Demonstration Outlines

- **5-Minute Demo**: Run `./examples/demo_e2e.sh ./build/release` (shows server startup, auth, DDL/DML, join+aggregation, `EXPLAIN ANALYZE`, commit/rollback, `.stats`, restart persistence, backup/restore).
- **10-Minute Demo**: 5-minute demo + walk through `docs/PERFORMANCE_ANALYSIS.md` (`sample` `F_FULLFSYNC` finding -> 410x/212x P7-M2 speedup) and `docs/BENCHMARKS.md` (vs SQLite).
- **20-Minute Deep Dive**: 10-minute demo + live code walkthrough of `DatabaseImpl::CommitTransaction` (read-only fast path vs WAL Undo+Redo), `VersionStore` + `CanUseCurrentIndexes`, and `DatabaseServer::WorkerLoop` fair scheduling.

## 7. Grounded Technical Interview Q&A (42 Questions)

### Modern C++20, RAII, Smart Pointers & STL
1. **Why use `std::unique_ptr` for AST/Executor nodes and `std::shared_ptr` for `TransactionContext`/`ClientSession`?** `BoundExpr` and `Operator` trees have strict single-owner lifecycles (`unique_ptr`), whereas `TransactionContext` and `ClientSession` are shared across session state, `TransactionManager`'s active registry, and worker queues (`shared_ptr`), with `std::weak_ptr<DatabaseImpl>` in `Session` preventing dangling access after `Database::Close()`.
2. **How does `PageGuard` prevent pin leaks?** `PageGuard` is move-only RAII (`~PageGuard()` calls `Drop()` -> `BufferPoolManager::UnpinPage`). Moving transfers `bpm_`/`page_` and nulls the source.
3. **Why `std::variant` for `AST` and `Value`?** `Expr::Node`, `Statement::Node`, and `Value::Storage` use `std::variant` for closed, type-safe sum types without virtual dispatch overhead or heap slicing.
4. **How do you prevent integer overflow in offset/size math?** `include/reltran/checked_math.hpp` provides `CheckedAdd`, `CheckedSub`, `CheckedMul`, and `CheckedCast`, compiled under `-Wconversion -Wsign-conversion -Werror`.
5. **Why `std::span` in serialization and wire decoding?** `std::span<const std::byte>` provides zero-copy, bounds-aware views over page payloads and network buffers without raw pointer+length pairs.
6. **How is `Database` lifetime protected when a `Session` outlives it?** `Session` holds `std::weak_ptr<detail::DatabaseImpl>` and locks it at operation entry; `TransactionLifecycleTest.SessionOutlivingDatabaseFailsSafelyWithoutUaf` verifies safe rejection without UAF.

### Storage, Slotted Pages, B+ Trees & Buffer Pool
7. **How does `SlottedPage` handle variable-length record updates?** If the new record fits in-place, it overwrites; otherwise it appends at `free_space_ptr`, or compacts live slots to reclaim `dead_space` while preserving existing `SlotId`s.
8. **Why does `StorageEngine` coordinate `HeapTable` and `BTreeIndex`?** A heap `UpdateRow` can relocate a tuple to a new `RecordId`. `StorageEngine` atomically updates all affected B+ tree entries with the new `RecordId` and enforces `PRIMARY KEY`/`UNIQUE` before mutation.
9. **How does `LruKReplacer` avoid sequential-scan cache pollution?** It tracks the last `K=2` access timestamps per frame; pages accessed only once (e.g., during a sequential scan) have infinite backward K-distance and are evicted before hot pages.
10. **What is the lock order in `BufferPoolManager`?** Acquire/release `BufferPoolManager::mutex_` first, then acquire `frame_latches_[fid]` (`std::shared_mutex` via `ReadPageGuard`/`WritePageGuard`). Never hold `mutex_` during disk I/O or while waiting on a frame latch.
11. **How does `BufferPoolManager` enforce WAL-before-data?** Before evicting or flushing a dirty page whose `PageLsn() > 0`, `BufferPoolManager` calls `wal_->FlushTo(page.PageLsn())`.
12. **How are `BTreeIndex` node splits and merges kept consistent?** Splits/merges update sibling pointers and parent keys through `WritePageGuard`s and are covered by `BTreeIndex::VerifyInvariants()` and randomized oracle tests against `std::map`.

### SQL Parsing, Binding, Optimization & Execution
13. **How does the SQL parser handle operator precedence and recursion limits?** Recursive descent for statements + precedence climbing for expressions, bounded by `LexerLimits` and `ParserLimits` (`max_recursion_depth=64`, `max_ast_nodes=2048`).
14. **How is SQL three-valued logic implemented?** `SqlLogic` (`TRUE`, `FALSE`, `UNKNOWN`) propagates `UNKNOWN` through `=`, `<`, `AND`, `OR`, `NOT`, while `WHERE` treats `UNKNOWN` as false and `IS [NOT] NULL` always returns `TRUE` or `FALSE`.
15. **Why is predicate pushdown restricted across `LEFT JOIN`?** Pushing a `WHERE` filter referencing the nullable right side below a `LEFT JOIN` would convert unmatched `NULL`-extended rows into filtered-out rows, changing outer-join semantics.
16. **How do prepared statements prevent SQL injection?** `?` placeholders bind to `BoundParam` nodes; `BindPreparedParams` substitutes typed `Value`s directly into `BoundLiteral` AST nodes without string concatenation or re-lexing.
17. **How are cached prepared statements invalidated on DDL?** `Catalog` maintains a monotonic `SchemaVersion()`; `Session::ExecutePrepared` checks `entry.schema_version != catalog.SchemaVersion()` and rebinds from the AST if the schema changed.
18. **How does `HashJoinExecutor` handle memory bounds and `NULL` keys?** It skips `NULL` build keys for equality matching (preserving unmatched `LEFT OUTER` rows) and enforces `QueryLimits::max_materialized_rows`.

### MVCC, Snapshot Isolation, Locks & Deadlocks
19. **Why not use physical `RecordId` as the MVCC row identity?** Because `SlottedPage` compaction and `HeapTable` updates relocate tuples and reuse slots. `VersionStore` assigns a monotonic logical `RowId` and maps `RowId <-> RecordId`.
20. **How does Snapshot Isolation visibility work?** A version is visible to `(reader_txn, snapshot_ts)` if `creator_txn == reader_txn` (read-your-own-writes) or `begin_ts != kUncommittedTimestamp && begin_ts <= snapshot_ts && snapshot_ts < end_ts`.
21. **Why does `CanUseCurrentIndexes` fall back to `SeqScan`?** `BTreeIndex` stores only current committed keys. If `txn->snapshot_ts < latest_commit_ts` or `txn` has uncommitted writes on that table, index lookups could miss older versions, so RelTran-DB falls back to `VersionStore::ScanVisible`.
22. **Does Snapshot Isolation prevent write-skew?** No; Snapshot Isolation prevents dirty reads, non-repeatable reads, and lost updates (first-committer-wins), but permits write-skew across disjoint rows (documented and tested).
23. **How does `LockManager` detect deadlocks?** On lock contention, it builds a wait-for graph of `TxnId -> holding TxnId` edges and runs cycle detection, deterministically selecting a victim and waking waiters.
24. **What made the P7-M2 read-only commit fast path safe?** Read-only transactions (`!version_store->HasAnyUncommittedWrites(txn->id)`) produce zero physical mutations, so `CommitReadOnly` skips `index_read_mutex` and WAL `F_FULLFSYNC` while preserving snapshot visibility and lock release.

### WAL, Checkpointing, Crash Recovery & Backup
25. **Why does `PageManager::AllocatePage` log `kFileAlloc` before calling `DiskManager::AllocatePage`?** If a crash occurs after `DiskManager` extends the file but before `kFileAlloc` is durable, recovery needs the WAL record to know the allocation/undo boundary.
26. **How does `WalManager` distinguish an incomplete tail from mid-log corruption?** `WalReader::Scan` expects at most one truncated/incomplete trailing record at EOF (from a mid-write crash) and truncates it cleanly, whereas a bad CRC or length in the middle of the log fails closed.
27. **How is checkpoint WAL rotation made crash-safe?** `WalManager::ResetViaAtomicReplace` writes the new header to `.ckpt_tmp`, `fsync`s it, atomically renames over `.wal`, and calls `FileHandle::SyncParentDirectory`.
28. **How is `RecoveryManager` tested against real crashes?** Using POSIX `fork()` + `kill(SIGKILL)` child-process crash matrices (`AcidValidationTest`, `CrashRecoveryTest`, `FaultInjectionTest`), including crashes during recovery itself.
29. **How does `Database` handle partial physical mutation failures?** If a failure occurs after WAL commit or partial storage mutation (`had_physical_mutations`), `DatabaseImpl` sets `failed_closed = true` and `StorageEngine::AbortClose()` skips flushing dirty buffer-pool pages until recovery runs on reopen.
30. **How does `BackupManager` protect against path traversal and corruption?** It rejects symlinks and `..` traversal, computes CRC32C over both the `.rtdb` and `.wal` files into `backup.manifest`, and publishes via atomic directory rename.

### Networking, Security, Benchmarking & Testing
31. **How does `TcpServer` decouple socket I/O from query execution?** A single nonblocking `kqueue`/`epoll` I/O thread reads/writes bounded socket buffers and pushes complete `WireFrame`s to `DatabaseServer`'s bounded worker thread pool, waking the I/O loop via a self-pipe when responses are ready.
32. **How does `DatabaseServer::WorkerLoop` prevent one pipelined client from starving others?** Each dequeue processes at most 1 frame for a `ClientSession` and re-enqueues the session to the back of `work_queue_` if more frames remain.
33. **How does `ClientConnection::SendAndReceive` prevent response mix-ups?** It verifies `header.request_id == req_id` and `header.protocol_version == kWireProtocolVersion`, and closes/invalidates the socket and `rx_buf_` on any timeout, partial write, or protocol error.
34. **Why is TCP restricted to loopback-only in `v0.1.0`?** Both `ServerConfig::Validate()` and `ClientConnection::Connect()` (`SocketHandle::IsPeerLoopback()`) reject non-loopback addresses because TLS transport encryption is not yet implemented.
35. **How does `AuthManager` prevent reconnect-based brute-force bypasses?** It throttles by both `acct:<username>` and `peer:<ip>` inside a bounded `4,096`-entry map, using OpenSSL `PBKDF2-HMAC-SHA256` (`100,000` iters), `16`-byte `RAND_bytes` salts, and `CRYPTO_memcmp`.
36. **How is credential-store persistence hardened?** `Load()` and `PersistLocked()` reject symlinks, validate username/iteration/salt/hash bounds, reject duplicate usernames, write with `O_CREAT | O_WRONLY | O_EXCL | O_NOFOLLOW`, check `fchmod(0600)`/`fsync`/`close`/`rename`/`chmod` + parent-dir sync, and roll back in-memory state on error.
37. **How is authorization enforced for prepared statements?** `AuthorizeBoundStatement` runs at execution time on the bound `BoundStatement` AST (not SQL keyword matching), and `AuthorizeSession` re-checks `AuthManager::GetUserRole` so dropped/demoted users are rejected immediately.
38. **What caused the ~250 ops/s plateau in Phase 6 and how did you prove it?** `reltran_profile_bench` showed PhysicalExec was `24.38 us` and Ping RTT was `102.58 us`, while autocommit `Execute()` was `5,008 us`. macOS `sample` on `reltran_server` showed 94%–96% of worker samples inside `WalManager::CommitWalTxn` -> `__fcntl` (`F_FULLFSYNC`).
39. **Why is `DurableUpdate` in `reltran_comparative_bench` slower than SQLite `WAL` + `synchronous=FULL`?** RelTran-DB performs `F_FULLFSYNC` on every write commit, whereas SQLite in WAL mode with `synchronous=FULL` only syncs on WAL checkpoint (requiring `synchronous=EXTRA`/`fullfsync` for per-commit `F_FULLFSYNC` on macOS).
40. **What did the 6 deterministic mutational test targets cover?** 5,000 seeded mutations each (30,000 total per run under ASan+UBSan) across SQL parser, wire decoders, WAL decoders, page/slotted-page/tuple deserializers, credential store parser, and backup manifest parser (deterministic PRNG mutation rather than coverage-guided libFuzzer).
41. **What sanitizers and static/dynamic checks are in CI?** Linux GCC Debug/Release, Linux Clang Release, Linux ASan+UBSan (+LSan), Linux TSan, macOS AppleClang Debug/Release, and GCC 13 `gcovr` coverage.
42. **What is the difference between `RelTran-DB 0.1.0`, Storage `v1`, and Wire `v1`?** `0.1.0` is the software release version (`CMakeLists.txt`/`version.hpp`); Storage `v1` is the on-disk page/WAL format; Wire `v1` is the 20-byte big-endian network protocol.
