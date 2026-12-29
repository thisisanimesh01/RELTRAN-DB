# RelTran-DB

**RelTran-DB** (Relational Transactional Database) is an original relational transactional database engine built from scratch in Modern C++20 — featuring disk-backed B+ tree indexing, LRU-K buffer pool management, a custom SQL compiler/optimizer/Volcano executor, MVCC snapshot isolation with deadlock detection, physical Undo+Redo Write-Ahead Logging, and a loopback TCP server with PBKDF2-HMAC-SHA256 authentication and a C++20 client SDK.

## Release & CI Status

- **Version**: `v0.1.0` (47-milestone roadmap: Phases 1–7)
- **Storage Format**: `v1` (4096-byte CRC32C-checksummed pages + WAL v1)
- **Wire Protocol**: `v1` (20-byte big-endian binary framing)
- **CI Matrix**: Linux x86-64 (GCC Debug/Release, Clang Release, ASan+UBSan, TSan, GCC 13 Coverage), macOS ARM64 (AppleClang Debug/Release)

## Architecture

```mermaid
flowchart TB
    Client["reltran_client / reltran_client_sdk"] -->|Binary Wire Protocol v1| Server["DatabaseServer + TcpServer (kqueue / epoll)"]
    Auth["AuthManager (PBKDF2-HMAC-SHA256 + RBAC)"] --> Server
    CLI["Embedded reltran CLI"] --> DB["Database / Session"]
    Server --> DB
    DB --> SQL["SQL Lexer -> Parser -> Binder -> Cost Planner -> Volcano Executor"]
    DB --> Txn["TransactionManager + MVCC VersionStore + LockManager (WFG)"]
    SQL --> Storage["StorageEngine (HeapTable + BTreeIndex + Catalog)"]
    Txn --> Storage
    Storage --> BPM["BufferPoolManager (LRU-K + Read/Write PageGuard)"]
    BPM --> WAL["WalManager (Undo+Redo) + RecoveryManager + BackupManager"]
    BPM --> Disk["PageManager + DiskManager + FileHandle (CRC32C, flock, fsync)"]
```

## Key Implemented Internals

- **Storage & Buffer Pool**: 4096-byte CRC32C-protected pages, `SlottedPage` variable-length records, persistent `FreeSpaceMap`, disk-backed `BTreeIndex` (`INT32`/`INT64` unique keys with split/merge/root-collapse), persistent `Catalog`, and `BufferPoolManager` with scan-resistant `LruKReplacer` and per-frame `ReadPageGuard`/`WritePageGuard`.
- **SQL Engine**: Recursive-descent + precedence-climbing parser, 3-valued logic (`TRUE`/`FALSE`/`UNKNOWN`) semantic binder, constant folding, outer-join-safe predicate pushdown, `IndexPointScan`/`IndexRangeScan`, `HashJoin`, `NestedLoopJoin`, `HashAggregate`, `Sort`, `EXPLAIN` / `EXPLAIN ANALYZE`, and `?` prepared statements.
- **Transactions & MVCC**: `TransactionManager`, `VersionStore` with stable logical `RowId`s, Snapshot Isolation, `LockManager` with wait-for graph deadlock detection, first-committer-wins write conflict detection, read-only commit fast path, and obsolete version reclamation.
- **Durability & Recovery**: Physical Undo+Redo WAL (`kBegin`, `kPageUndo`, `kPageRedo`, `kFileAlloc`, `kCommit`, `kAbort`, `kCheckpoint`), `F_FULLFSYNC`/`fsync` commit ordering, atomic `.ckpt_tmp` checkpointing, idempotent `RecoveryManager`, POSIX `flock`, and CRC32C-verified `BackupManager`.
- **Networking & Security**: Nonblocking `kqueue`/`epoll` `TcpServer`, bounded worker pool with fair round-robin scheduling, OpenSSL PBKDF2-HMAC-SHA256 (`0600` atomic store), `admin`/`read_write`/`read_only` RBAC, reconnect-resistant auth throttling, and `kAdminStatsReq` observability.

## Quick Start

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

Run the embedded SQL CLI:

```bash
./build/release/reltran demo.rtdb -c "
CREATE TABLE users (id BIGINT PRIMARY KEY, name VARCHAR(64) NOT NULL);
INSERT INTO users VALUES (1, 'Alice'), (2, 'Bob');
SELECT * FROM users ORDER BY id ASC;
"
```

Run the authenticated loopback server + client:

```bash
RELTRAN_ADMIN_PASSWORD="StrongPassword#1" ./build/release/reltran_server \
  --db srv.rtdb --users srv.users --init-admin admin

RELTRAN_ADMIN_PASSWORD="StrongPassword#1" ./build/release/reltran_server \
  --host 127.0.0.1 --port 7432 --db srv.rtdb --users srv.users

RELTRAN_PASSWORD="StrongPassword#1" ./build/release/reltran_client \
  --host 127.0.0.1 --port 7432 --user admin
```

Run the full 17-step end-to-end demo:

```bash
./examples/demo_e2e.sh ./build/release
```

## C++20 Client SDK Example

```cpp
#include "reltran/client_sdk.hpp"

reltran::client::ClientConfig cfg;
cfg.host = "127.0.0.1";
cfg.port = 7432;
cfg.username = "admin";
cfg.password = "StrongPassword#1";

auto conn = reltran::client::ClientConnection::Connect(cfg);
auto stmt = reltran::client::ClientPreparedStatement::Prepare(
    conn.value(), "SELECT id, name FROM users WHERE id = ?;");
std::vector<reltran::Value> params = {reltran::Value::Int64(1)};
auto res = stmt.value().Execute(params);
```

See [examples/client_sdk_example.cpp](examples/client_sdk_example.cpp) and [docs/CLIENT_SDK.md](docs/CLIENT_SDK.md).

## Verified Performance Results (Apple Silicon M1, Release `-O3`)

| Workload | Mode | Throughput | p50 Latency | Notes |
| --- | --- | --- | --- | --- |
| `ExecutePrepared` Point Lookup | Embedded (1k rows) | `~83,843 ops/s` | `11.25 us` | Read-only MVCC fast path |
| `PointLookup (Prepared)` (32 clients) | Loopback TCP (4 workers) | `38,757.9 ops/s` | `0.747 ms` | 3,200/3,200 succeeded |
| `DurableWrite (Disjoint UPDATE)` (4 clients) | Loopback TCP | `87.7 ops/s` | `42.023 ms` | Full `F_FULLFSYNC` per commit |
| `GroupByOrderBy` (10k rows) | Embedded vs SQLite | `731.5 ops/s` | `1.25 ms` | SQLite WAL-FULL: `647.4 ops/s` |

See [docs/PERFORMANCE_ANALYSIS.md](docs/PERFORMANCE_ANALYSIS.md) and [docs/BENCHMARKS.md](docs/BENCHMARKS.md).

## Platform Support & Security Model

- **Verified**: macOS ARM64 (AppleClang), Linux x86-64 (GCC & Clang), Linux ARM64 (Docker). Native Windows is unsupported. See [docs/INSTALLATION.md](docs/INSTALLATION.md).
- **Security Boundary**: Unencrypted TCP is strictly enforced as **loopback-only** (`127.0.0.1`, `::1`, `localhost`) in both server and client SDK. See [SECURITY.md](SECURITY.md) and [docs/AUTHENTICATION.md](docs/AUTHENTICATION.md).

## Known Limitations

- Loopback-only TCP transport (no TLS for remote untrusted networks in v0.1.0).
- `BTreeIndex` indexes `INT32` and `INT64` unique keys only.
- Snapshot Isolation is the supported isolation level (permits write-skew; not full serializability).
- SQL subset excludes subqueries, CTEs, `UNION`, `RIGHT`/`FULL` joins, `LIKE`, `IN`, `BETWEEN`, `CASE`, and window functions.

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) | [docs/SQL_REFERENCE.md](docs/SQL_REFERENCE.md) | [docs/WIRE_PROTOCOL.md](docs/WIRE_PROTOCOL.md)
- [docs/SERVER_GUIDE.md](docs/SERVER_GUIDE.md) | [docs/WAL_FORMAT.md](docs/WAL_FORMAT.md) | [docs/RECOVERY.md](docs/RECOVERY.md) | [docs/BACKUP_RESTORE.md](docs/BACKUP_RESTORE.md)
- [docs/INSTALLATION.md](docs/INSTALLATION.md) | [docs/TESTING.md](docs/TESTING.md) | [docs/ROADMAP.md](docs/ROADMAP.md) | [CHANGELOG.md](CHANGELOG.md)

## License

MIT License — see [LICENSE](LICENSE).
