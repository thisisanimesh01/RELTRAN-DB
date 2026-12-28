# RelTran-DB

**RelTran-DB** (Relational Transactional Database) is an original relational transactional database engine built from scratch in Modern C++20.

## Implemented Features

- **Transactions, MVCC & Concurrency Control (Phase 4)**:
  - `TransactionManager` (`BEGIN [TRANSACTION]`, `COMMIT`, `ROLLBACK`, autocommit) and multi-session shared `Database` (`Session`).
  - `VersionStore` with stable logical `RowId`s, MVCC `RowVersion` chains, snapshot isolation, read-your-own-writes, snapshot-safe index fallback, and periodic/explicit garbage collection (`ReclaimObsoleteVersions`).
  - `LockManager` (shared/exclusive row & index-key locks, bounded wait, cancellation, wait-for graph deadlock detection) and first-committer-wins write-write conflict detection.
  - Per-frame `ReadPageGuard`/`WritePageGuard` latches in `BufferPoolManager`, plus thread-safe `PageManager` and `Catalog`.
- **EXPLAIN, SQL CLI & Differential Validation (P3-M7)**:
  - `EXPLAIN` and `EXPLAIN ANALYZE` for `SELECT` queries showing physical operators, estimated rows/cost, actual rows, and timings.
  - Local SQL CLI (`reltran`) supporting interactive REPL, batch `-f`/`-c` execution, formatted tables, `NULL` display, and dot-commands.
  - Differential test suite against SQLite (`tests/sql_differential_test.cpp`) and SQL benchmarks (`docs/BENCHMARKS.md`).
- **Query Planning & Optimization (P3-M6)**:
  - Logical/physical planner with table cardinality estimation, cost estimation, constant folding, scan elimination, outer-join-safe predicate pushdown, `IndexPointScan`/`IndexRangeScan` selection, `HashJoin` selection, and inner-join ordering.
- **Aggregation, Sorting & Joins (P3-M5)**:
  - `SortExecutor` (multi-column `ASC`/`DESC`, deterministic `NULL` ordering).
  - `HashAggregateExecutor` (`GROUP BY`, `HAVING`, `COUNT(*)`, `COUNT`, `SUM`, `AVG`, `MIN`, `MAX`).
  - `NestedLoopJoinExecutor` and `HashJoinExecutor` (`INNER`, `LEFT OUTER`, `CROSS`).
- **Physical Query Execution Operators (P3-M4)**:
  - Volcano/iterator (`Init`/`Next`/`Close`) execution engine with `Values`, `SeqScan`, `IndexPointScan`, `IndexRangeScan`, `Filter`, `Projection`, `Offset`, `Limit`, and `Distinct`.
- **DDL & DML Operations (P3-M3)**:
  - `Database` session facade executing `CREATE/DROP TABLE`, `CREATE/DROP INDEX`, `INSERT`, `UPDATE`, `DELETE` with `PRIMARY KEY`/`UNIQUE` index maintenance.
- **Semantic Binding & Type Checking (P3-M2)**:
  - SQL three-valued logic (`TRUE`, `FALSE`, `UNKNOWN`), numeric coercion, checked arithmetic, and `NaN`/division-by-zero guards.
  - Semantic binder for table/column resolution, wildcard expansion, aggregate placement, and `GROUP BY` validation.
- **SQL Lexer, Parser & AST (P3-M1)**:
  - Original SQL lexer with source locations, comments, escaped quotes, and explicit token/byte limits.
  - Recursive-descent & precedence-climbing parser producing an ownership-safe `std::unique_ptr`/`std::variant` AST.
- **Storage Integrity & Benchmarks (P2-M6)**:
  - End-to-end integration tests (`Catalog` + `HeapTable` + `BTreeIndex` + `BufferPoolManager`) and randomized B+ tree oracle stress tests.
  - Extended `reltran_bench` for `HeapTable`, `BTreeIndex`, and `BufferPoolManager`.
- **Buffer Pool & LRU-K Replacement (P2-M5)**:
  - `LruKReplacer` scan-resistant page replacement (K=2 default).
  - Thread-safe `BufferPoolManager` with RAII `PageGuard`, pinning, dirty tracking, eviction, and flushing.
- **B+ Tree Indexing (P2-M4)**:
  - Disk-backed `BTreeIndex` supporting point lookup, range scan, node splitting, sibling redistribution/merging, root collapse, and structural invariant verification.
- **Heap Tables, Schemas & Persistent Catalog (P2-M3)**:
  - `ColumnType`, `Value`, `Schema` with null-bitmap tuple encoding/decoding.
  - `HeapTable` multi-page slotted storage with insert, get, update/relocate, delete, scan, and drop.
  - Persistent `Catalog` for table and index metadata.
- **Slotted Pages & Variable-Length Records (P2-M2)**:
  - `SlottedPage` with slot directory, insert/get/update/delete, slot reuse, and automatic compaction.
- **Page Allocation & Free-Space Management (P2-M1)**:
  - `PageManager` with persistent free-page list, page reuse across restarts, and persistent Free-Space Map (FSM).
- **Engineering Validation & Benchmarks (P1-M5)**:
  - Audited for UB, leaks, integer overflow, bounds checks, and portability.
  - Added `reltran_bench` microbenchmark for CRC32C, serialization, and `DiskManager` page I/O.
- **Page Abstraction & Disk Manager (P1-M4)**:
  - 4096-byte `Page` abstraction with 24-byte header and CRC32C integrity checks.
  - `DiskManager` for database file creation/reopening, page allocation, read/write, sync, and corruption/truncation detection.
- **Binary Serialization & Persistent File I/O (P1-M3)**:
  - CRC32C (Castagnoli) checksums.
  - Portable little-endian `BinaryWriter`, `SpanWriter`, `BinaryReader`, and versioned `FileMetadata`.
  - RAII `FileHandle` with offset-based `pread`/`pwrite`, partial I/O handling, and `Sync()`.
- **Core Types, Errors & Configuration (P1-M2)**:
  - Strongly typed IDs (`PageId`, `SlotId`, `RecordId`, `TxnId`, `TableId`, `IndexId`, `Lsn`, `FileOffset`).
  - `ErrorCode`, `Error`, `Status`, and `Result<T>`.
  - Checked arithmetic (`CheckedAdd`, `CheckedSub`, `CheckedMul`, `CheckedCast`).
  - `DatabaseConfig`, `ResourceLimits`, input validation, and thread-safe `Logger`.
- **Build & Test Foundation (P1-M1)**:
  - C++20 CMake + Ninja build configuration with Debug, Release, and ASan/UBSan presets.
  - `reltran_core` static library and `reltran` CLI version-reporting binary (`reltran --version`).
  - GoogleTest unit test suite.
  - GitHub Actions CI for Linux (Debug/Release, ASan/UBSan) and macOS (Debug/Release).

## Architecture

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for module responsibilities and dependency boundaries, and [docs/ROADMAP.md](docs/ROADMAP.md) for the seven-phase development plan.

## Build Instructions

```bash
cmake --preset debug
cmake --build --preset debug
```

For Release or ASan/UBSan builds, substitute `release` or `asan-ubsan` for `debug`.

## Test Instructions

```bash
ctest --preset debug
```

Run the CLI binary:

```bash
./build/debug/reltran --version
```

## Development Status

- **Current Phase**: Phase 3 — SQL Processing and Query Execution
- **Active Milestone**: P3-M5 (Aggregation, sorting and joins)

## Known Limitations

- SQL processing, query planning/execution, MVCC transactions, WAL/crash recovery, and TCP networking are not yet implemented (scheduled for Phases 3–6).
- `BufferPoolManager` synchronizes pool metadata (pin counts, page table, eviction), not concurrent payload reads/writes on the same `PageId`; page-level latching is deferred to Phase 4.
- `BTreeIndex` currently indexes `INT32` and `INT64` columns with unique keys.
- RelTran-DB is not yet ACID-compliant or production-ready.

## License

MIT License — see [LICENSE](LICENSE).
