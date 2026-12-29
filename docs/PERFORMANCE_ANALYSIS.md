# RelTran-DB — Phase 7 Performance Analysis (P7-M1)

## 1. Environment & Methodology

- **Hardware**: Apple Silicon MacBook Air M1, 8 GB unified memory
- **OS & Compiler**: macOS ARM64, Apple Clang (`-std=c++20 -O3 -DNDEBUG`)
- **Tools Actually Executed**:
  - `./build/release/reltran_profile_bench` (`benchmarks/profile_bench.cpp`)
  - `./build/release/reltran_server_bench` (`benchmarks/server_bench.cpp`)
  - `/usr/bin/time -l ./build/release/reltran_server_bench`
  - macOS `/usr/bin/sample` on standalone `reltran_server` under `SELECT` workload
  - `ps -o rss=` on standalone `reltran_server`

## 2. Measured Embedded Breakdown (1,000-row table, 500 iterations)

| Stage | Avg (us) | p50 (us) | p95 (us) | p99 (us) |
| --- | --- | --- | --- | --- |
| Lex + Parse | 254.72 | 24.54 | 390.00 | 4,031.92 |
| Semantic Bind | 173.69 | 14.12 | 177.50 | 566.96 |
| Query Plan | 427.19 | 55.75 | 972.75 | 8,608.75 |
| Physical Exec (no txn) | 90.51 | 24.38 | 265.88 | 1,626.29 |
| `Database::Execute()` (autocommit) | 9,092.13 | 5,008.17 | 22,503.42 | 75,188.17 |
| `Database::ExecutePrepared()` (autocommit) | 8,982.84 | 5,101.62 | 19,856.75 | 81,170.50 |

## 3. Wire Serialization & Loopback Network Breakdown

| Operation | Avg (us) | p50 (us) | p95 (us) | p99 (us) |
| --- | --- | --- | --- | --- |
| `EncodeFrame` + `EncodeQueryResult` | 2.73 | 1.08 | 1.21 | 1.88 |
| `DecodeOne` + `DecodeQueryResult` | 0.98 | 0.50 | 0.58 | 0.67 |
| Client `Ping` RTT (`TCP_NODELAY` enabled) | 146.07 | 102.58 | 307.92 | 885.29 |
| Client Ordinary SQL RTT | 15,999.97 | 7,959.96 | 66,334.17 | 109,135.67 |
| Client Prepared SQL RTT | 8,911.23 | 5,821.29 | 22,322.79 | 65,821.79 |

- Server-side average execution latency across 400 queries: `10,426.51 us`.

## 4. Standalone Server Resource & `sample` Profile

- Standalone `reltran_server` RSS under `SELECT` load: `4,912 KiB` (`4.80 MiB`).
- `/usr/bin/time -l ./build/release/reltran_server_bench` (combined process):
  - `70.89s` real, `4.18s` user, `4.44s` sys
  - `7,045,120` bytes maximum resident set size (`7,799,192` bytes peak memory footprint)
  - `46,943` voluntary context switches, `134,714` involuntary context switches
- macOS `sample` call-graph on standalone `reltran_server` running `SELECT v FROM t WHERE id = 1;`:
  - Worker threads spent **94%–96%** of sampled frames inside `WalManager::CommitWalTxn` -> `fcntl` (`F_FULLFSYNC`):
    - `125 / 133` samples in `__fcntl`
    - `115 / 120` samples in `__fcntl`
    - `138 / 146` samples in `__fcntl`
  - Only `~2%` of samples were in `DatabaseImpl::ExecuteStatementInTxn`.

## 5. Root Cause of the ~250 ops/s Server Plateau

1. **Primary Bottleneck (Read-Only Autocommit WAL Sync + Exclusive Lock)**:
   `DatabaseImpl::CommitTransaction` acquires `std::unique_lock<std::shared_mutex> idx_lk(index_read_mutex)` and executes `wal->BeginWalTxn()` + `wal->CommitWalTxn()` (`F_FULLFSYNC`) even when a transaction has **zero staged mutations** (e.g., autocommit `SELECT`). On macOS APFS, `F_FULLFSYNC` takes ~4–5 ms and serializes all 1–32 concurrent client threads behind a single disk barrier, capping both embedded and server `SELECT` throughput at ~180–255 ops/s.
2. **Secondary Bottleneck (Prepared Plan Rebinding & Execution Overhead)**:
   Once the ~5 ms `F_FULLFSYNC` is eliminated for read-only transactions, SQL lex/parse (`24.54 us`), bind (`14.12 us`), and query plan (`55.75 us`) account for ~94.4 us vs ~24.4 us for physical execution, and `ClientConnection` + `kqueue` Ping RTT is `102.58 us` (`~9,700` RTTs/s). Reusing `PhysicalPlan` or skipping redundant work for read-only transactions will be evaluated in **P7-M2**.
3. **Authentication KDF**:
   `Connect+PBKDF2Auth` runs `61.6 ops/s` (`p50=13.143ms`) due to intentional `100,000`-iteration PBKDF2-HMAC-SHA256 per new TCP connection; long-lived pooled connections amortize this completely.

## 6. P7-M2 Optimization & Before/After Measurements

**Optimization**: Read-only transaction fast path (`VersionStore::HasAnyUncommittedWrites`, `TransactionManager::CommitReadOnly`, and `DatabaseImpl::CommitTransaction`). Transactions with zero uncommitted writes skip `index_read_mutex` exclusive locking and `WalManager::BeginWalTxn`/`CommitWalTxn` (`F_FULLFSYNC`), while preserving full MVCC snapshot isolation and lock release. Write transactions continue through the full durable WAL + `F_FULLFSYNC` commit path.

| Metric | Before (P7-M1) | After (P7-M2) | Improvement |
| --- | --- | --- | --- |
| Embedded `Execute()` p50 | `5,008.17 us` | `14.50 us` | **345x lower latency** |
| Embedded `ExecutePrepared()` p50 | `5,101.62 us` | `12.42 us` | **410x lower latency** |
| Client Prepared SQL RTT p50 | `5,821.29 us` | `47.42 us` | **122x lower latency** |
| Server `PointLookup (Prepared)` 1 client | `178.9 ops/s` (`p50=4.589ms`) | `7,997.4 ops/s` (`p50=0.095ms`) | **44.7x throughput** |
| Server `PointLookup (Prepared)` 4 clients | `118.2 ops/s` (`p50=21.339ms`) | `30,600.0 ops/s` (`p50=0.093ms`) | **258.9x throughput** |
| Server `PointLookup (Prepared)` 8 clients | `244.6 ops/s` (`p50=32.124ms`) | `35,671.4 ops/s` (`p50=0.183ms`) | **145.8x throughput** |
| Server `PointLookup (Prepared)` 32 clients | `182.5 ops/s` (`p50=143.959ms`) | `38,757.9 ops/s` (`p50=0.747ms`) | **212.4x throughput** |
| Server `SeqScan COUNT(*)` (4 clients) | `236.8 ops/s` | `13,240.6 ops/s` | **55.9x throughput** |
| Server `LongLivedSession` (1000 ops) | `177.8 ops/s` | `10,633.1 ops/s` | **59.8x throughput** |
| Server `Mixed 80R/20W` (4 clients) | `162.1 ops/s` (`p50=22.028ms`) | `422.6 ops/s` (`p50=0.567ms`) | **2.6x throughput** |
| Server `DurableWrite (Disjoint UPDATE)` | `100.3 ops/s` | `87.7 ops/s` | Unchanged (`F_FULLFSYNC` preserved) |
