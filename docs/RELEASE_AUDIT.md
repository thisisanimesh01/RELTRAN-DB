# RelTran-DB v0.1.0 — Independent Final Release Audit (P7-M7)

## 1. Audit Scope & Baseline

- **Target Release**: `RelTran-DB v0.1.0`
- **Audited `main` Commit**: `f5d1ebc22ea6e84fd9ab72c9ac1f51532111a318`
- **Subsystems Reviewed**:
  - Core types, checked arithmetic, CRC32C, little-endian serialization, POSIX `FileHandle`
  - `DiskManager`, `PageManager`, `SlottedPage`, `HeapTable`, `Catalog`, `BTreeIndex`, `BufferPoolManager` (`LruKReplacer`, `ReadPageGuard`/`WritePageGuard`)
  - SQL lexer, recursive-descent/precedence-climbing parser, 3VL semantic binder, cost/rule optimizer, Volcano executor, `?` prepared statements
  - `TransactionManager`, `VersionStore` MVCC, `LockManager` (wait-for graph deadlock detection), read-only commit fast path
  - `WalManager` (Undo+Redo), `Checkpoint`, `RecoveryManager`, `BackupManager`, POSIX `flock`
  - `TcpServer` (`kqueue`/`epoll`), `WireProtocol` v1, `DatabaseServer` (fair round-robin worker pool), `AuthManager` (PBKDF2-HMAC-SHA256 + RBAC), `ClientConnection` / `ClientTransaction` / `ClientPreparedStatement`, `AdminStats`

## 2. Confirmed Phase 6–7 Defects & Fixes

- **Phase 6 Hardening** (`577927a`, Issue `#88` / PR `#89`):
  - Enforced `request_id` and `protocol_version` correlation + connection invalidation on transport/protocol desync in `ClientConnection::SendAndReceive`.
  - Added resolved peer loopback check (`SocketHandle::IsPeerLoopback`) in `ClientConnection::Connect` before sending credentials.
  - Hardened `AuthManager::Load` and `PersistLocked` against symlinks, duplicate usernames, out-of-bounds PBKDF2 iterations, invalid salt/hash lengths, `O_EXCL | O_NOFOLLOW`, `EINTR` writes, unchecked `fchmod`/`fsync`/`close`/`chmod`, and in-memory rollback on persist failure.
  - Replaced connection-ID auth throttling with reconnect-resistant account + peer throttling bounded to `4,096` entries.
  - Unified `DatabaseServer::AuthorizeSession`, rejected reauthentication on active sessions, and switched `WorkerLoop` to fair 1-frame-per-dequeue scheduling.
- **P7-M2 Optimization** (`81b39ef`, Issue `#92` / PR `#93`):
  - Eliminated unnecessary WAL `F_FULLFSYNC` and exclusive `index_read_mutex` locking on read-only transactions (`VersionStore::HasAnyUncommittedWrites` + `TransactionManager::CommitReadOnly`).

## 3. Verification Evidence

- **Local Test Suites (Apple Silicon M1, AppleClang C++20)**:
  - `debug`: **121/121 passed** (0 failed)
  - `release`: **121/121 passed** (0 failed)
  - `asan-ubsan`: **121/121 passed** (0 failed)
  - `tsan`: **121/121 passed** (0 failed)
- **Specialized Test Coverage**:
  - SQLite differential oracle (`SqlDifferentialTest`)
  - Randomized B+ tree oracle (`RandomizedBTreeOracleStressTest`)
  - `fork()` child-process crash recovery & fault injection (`AcidValidationTest`, `CrashRecoveryTest`, `FaultInjectionTest`)
  - 6 mutational fuzz targets (`FuzzTargetsTest`, 30,000 total executions per run under ASan+UBSan)
  - Real loopback TCP socket, auth/RBAC, prepared statement, and multi-client soak tests (`ObservabilitySoakTest`, `ClientSdkTest`, `AuthTest`)
  - CMake `install` + external SDK linkage (`docs/INSTALLATION.md`)
  - 17-step end-to-end demo (`examples/demo_e2e.sh`) and multi-stage Ubuntu 24.04 Docker container build & run
- **Code Coverage (GCC 13 `gcovr`, CI Run `52492371042`)**:
  - Lines: **77.4%** (`10,250 / 13,247`)
  - Functions: **84.8%** (`1,345 / 1,587`)
  - Branches: **39.0%** (`9,970 / 25,551`)

## 4. Compatibility & Format Versions

- **Software Version**: `0.1.0`
- **Storage / WAL Format**: `v1` (`4096`-byte CRC32C pages, `WalHeader` v1)
- **Wire Protocol**: `v1` (`kWireMagic = 0x52544442`, 20-byte big-endian header)

## 5. Remaining Limitations

- Loopback-only TCP transport (`127.0.0.1`, `::1`, `localhost`); TLS for remote untrusted networks is not implemented in `v0.1.0`.
- `BTreeIndex` indexes `INT32` and `INT64` unique keys only.
- Snapshot Isolation is the supported isolation level (permits write-skew; not full serializability).
- SQL subset excludes subqueries, CTEs, `UNION`, `RIGHT`/`FULL` joins, `LIKE`, `IN`, `BETWEEN`, `CASE`, and window functions.
- Native Windows is unsupported.

## 6. Release Decision

- **Release-Critical Blockers**: None.
- **Final Decision**: **GO** for **RelTran-DB v0.1.0**.
