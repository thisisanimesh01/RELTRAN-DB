# RelTran-DB Benchmarks

## Environment

- **Hardware**: Apple Silicon MacBook Air M1 (8 GB unified memory)
- **OS**: macOS (arm64)
- **Compiler**: Apple Clang (`-std=c++20 -O3 -DNDEBUG`)
- **Executable**: `./build/release/reltran_bench`

## Measured Results (Phase 3 Release Build)

| Benchmark | Workload | Elapsed | Measured Rate / Throughput |
| --- | --- | --- | --- |
| `CRC32C 4KiB` | 50,000 × 4 KiB buffers | 0.52s | 376.87 MiB/s |
| `Serialization RoundTrip` | 200,000 iterations | 0.01s | 33,829,733.93 ops/s |
| `HeapTable Insert` | 2,000 rows | 0.03s | 72,689.06 rows/s |
| `HeapTable Scan` | 2,000 rows | 0.00s | 197,530,864.20 rows/s |
| `BTreeIndex Insert` | 2,000 keys | 0.01s | 275,908.04 ops/s |
| `BTreeIndex Get` | 2,000 keys | 0.00s | 662,315.47 ops/s |
| `BufferPool HotHit` | 100,000 page fetches | 0.00s | 25,823,111.68 fetches/s |
| `SQL IndexPointLookup` | 500 `SELECT` PK point lookups (1,000-row table) | 0.01s | 86,582.59 q/s |
| `SQL HashJoin+GroupBy` | 50 `INNER JOIN` + `GROUP BY` + `ORDER BY` queries (1,000 × 10 rows) | 0.01s | 3,666.92 q/s |

## Concurrency Benchmarks (Phase 4 Release Build)

Executable: `./build/release/reltran_concurrency_bench` (1,000-row `bench_kv` table, Snapshot Isolation, in-memory MVCC, no WAL).

| Workload | Threads | Committed | Conflicts | Throughput (tps) | p50 | p95 | p99 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `ReadOnly` | 1 | 500 | 0 | 64,479.0 | 12.7us | 34.5us | 59.9us |
| `ReadOnly` | 2 | 1000 | 0 | 70,913.4 | 21.6us | 50.5us | 132.2us |
| `ReadOnly` | 4 | 2000 | 0 | 50,813.2 | 51.4us | 204.5us | 492.4us |
| `ReadOnly` | 8 | 4000 | 0 | 50,413.4 | 147.0us | 309.4us | 394.5us |
| `DisjointWrite` | 1 | 250 | 0 | 8,259.1 | 92.0us | 228.3us | 895.4us |
| `DisjointWrite` | 2 | 500 | 0 | 15,832.3 | 119.2us | 171.9us | 252.5us |
| `DisjointWrite` | 4 | 1000 | 0 | 16,252.3 | 225.5us | 305.7us | 445.1us |
| `DisjointWrite` | 8 | 2000 | 0 | 14,038.9 | 496.2us | 1026.8us | 2056.1us |
| `Mixed80R/20W` | 1 | 400 | 0 | 33,806.4 | 13.7us | 99.8us | 110.1us |
| `Mixed80R/20W` | 2 | 800 | 0 | 42,052.8 | 26.4us | 132.0us | 159.7us |
| `Mixed80R/20W` | 4 | 1600 | 0 | 43,927.6 | 70.2us | 212.2us | 291.2us |
| `Mixed80R/20W` | 8 | 3200 | 0 | 41,346.5 | 145.4us | 506.0us | 775.5us |

- `VersionReclamation`: reclaimed 4,990 obsolete versions in 391.1us (1,000 current versions remaining).

## Durability & Recovery Benchmarks (Phase 5 Release Build)

Executable: `./build/release/reltran_durability_bench` (macOS `F_FULLFSYNC` per durable commit, Apple Silicon M1).

| Workload | Threads | Txns | Throughput | p50 | p95 | p99 | WAL Bytes/Txn |
| --- | --- | --- | --- | --- | --- | --- | --- |
| `DurableCommit` | 1 | 25 | 116.18 txns/s | 8.90ms | 10.51ms | 10.99ms | 16,648 |
| `DurableCommit` | 2 | 50 | 127.89 txns/s | 15.06ms | 18.96ms | 21.05ms | 16,648 |
| `DurableCommit` | 4 | 100 | 128.70 txns/s | 30.17ms | 46.91ms | 51.93ms | 16,648 |
| `DurableCommit` | 8 | 200 | 121.09 txns/s | 58.08ms | 127.96ms | 158.79ms | 16,648 |

- `Checkpoint` (after 25 txns): 24.893 ms
- `Backup`: 31.066 ms
- `Restore`: 18.458 ms
- `Recovery+Open` (50 txns in WAL): 23.693 ms

## Client-Server & Networking Benchmarks (Phase 7 Optimized Release Build)

Executable: `./build/release/reltran_server_bench` (loopback `127.0.0.1`, 4 worker threads, `max_connections=64`, 1,000-row table, PBKDF2-HMAC-SHA256 auth, macOS `F_FULLFSYNC` on durable writes, Apple Silicon M1).

| Workload | Clients | Attempted | Succeeded | Errors | Throughput | p50 | p95 | p99 | Max |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `Connect+PBKDF2Auth` | 1 | 10 | 10 | 0 | 39.6 ops/s | 18.345ms | 29.794ms | 29.794ms | 79.791ms |
| `PointLookup (Ordinary SQL)` | 1 | 200 | 200 | 0 | 5,744.2 ops/s | 0.128ms | 0.456ms | 0.807ms | 1.232ms |
| `PointLookup (Prepared)` | 1 | 200 | 200 | 0 | 7,997.4 ops/s | 0.095ms | 0.213ms | 0.340ms | 2.407ms |
| `PointLookup (Prepared)` | 2 | 400 | 400 | 0 | 9,674.2 ops/s | 0.103ms | 0.371ms | 2.644ms | 6.986ms |
| `PointLookup (Prepared)` | 4 | 800 | 800 | 0 | 30,600.0 ops/s | 0.093ms | 0.295ms | 0.669ms | 1.259ms |
| `PointLookup (Prepared)` | 8 | 800 | 800 | 0 | 35,671.4 ops/s | 0.183ms | 0.429ms | 0.641ms | 0.965ms |
| `PointLookup (Prepared)` | 16 | 1600 | 1600 | 0 | 12,854.1 ops/s | 0.471ms | 4.717ms | 11.161ms | 26.573ms |
| `PointLookup (Prepared)` | 32 | 3200 | 3200 | 0 | 38,757.9 ops/s | 0.747ms | 1.261ms | 2.131ms | 3.060ms |
| `SeqScan COUNT(*)` | 4 | 80 | 80 | 0 | 13,240.6 ops/s | 0.155ms | 0.463ms | 2.552ms | 2.635ms |
| `DurableWrite (Disjoint UPDATE)` | 4 | 160 | 160 | 0 | 87.7 ops/s | 42.023ms | 68.262ms | 120.388ms | 124.070ms |
| `Mixed 80R/20W` | 4 | 200 | 200 | 0 | 422.6 ops/s | 0.567ms | 34.816ms | 55.147ms | 80.251ms |
| `LongLivedSession (1000 ops)` | 1 | 1000 | 1000 | 0 | 10,633.1 ops/s | 0.067ms | 0.165ms | 0.312ms | 5.024ms |

- Server totals: `9,088` completed requests, `0` failed requests, `196,674` buffer pool hits, `18` buffer pool misses, `3,779,088` WAL bytes, `9,788` committed transactions, `0` write conflicts.
- Process resources: `max_rss = 6.75 MiB`, `user_cpu = 2.04s`, `sys_cpu = 1.41s`.

## Comparative Embedded Benchmarks: RelTran-DB vs SQLite (P7-M3)

Executable: `./build/release/reltran_comparative_bench`  
Raw outputs: [comparative_results.csv](../benchmarks/results/comparative_results.csv), [comparative_results.json](../benchmarks/results/comparative_results.json).

- **RelTran-DB**: Embedded `Database::Create` (4096B pages, 512-frame = 2 MiB buffer pool, full `F_FULLFSYNC` WAL sync per write commit).
- **SQLite**: Embedded `sqlite3` (`PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA cache_size=-2048;`). Note: in WAL mode with `synchronous=FULL`, SQLite does not `F_FULLFSYNC` every individual transaction commit on macOS (unlike `synchronous=EXTRA` / `fullfsync`), which accounts for the large difference on single-row `DurableUpdate`/`DurableDelete`.

### 1,000-Row & 10,000-Row Embedded Comparison

| Workload | Rows | RelTran-DB (ops/s) | RelTran p50 | SQLite-WAL-FULL (ops/s) | SQLite p50 |
| --- | --- | --- | --- | --- | --- |
| `PointLookup` | 1,000 | 83,843.4 | 11.25 us | 361,423.9 | 2.46 us |
| `RangeScan100` | 1,000 | 35,718.5 | 27.25 us | 131,586.2 | 7.38 us |
| `SeqScanCount` | 1,000 | 15,375.7 | 63.92 us | 393,183.8 | 2.46 us |
| `GroupByOrderBy` | 1,000 | 6,389.5 | 126.12 us | 6,469.3 | 149.71 us |
| `InnerJoinGroupBy` | 1,000 | 3,657.0 | 270.62 us | 4,849.4 | 208.04 us |
| `DurableUpdate` | 1,000 | 122.6 | 8,031.88 us | 18,060.9 | 52.92 us |
| `DurableDelete` | 1,000 | 109.2 | 8,930.54 us | 16,131.2 | 46.88 us |
| `ReopenOpen` | 1,000 | 32.7 | 30.56 ms | 1,781.2 | 0.56 ms |
| `PointLookup` | 10,000 | 12,304.8 | 72.50 us | 491,078.6 | 1.96 us |
| `RangeScan100` | 10,000 | 8,452.7 | 106.04 us | 164,835.1 | 6.00 us |
| `SeqScanCount` | 10,000 | 1,295.2 | 716.62 us | 211,752.2 | 4.67 us |
| `GroupByOrderBy` | 10,000 | 731.5 | 1,248.08 us | 647.4 | 1,429.88 us |
| `InnerJoinGroupBy` | 10,000 | 290.6 | 3,045.67 us | 402.2 | 2,264.67 us |
| `DurableUpdate` | 10,000 | 112.8 | 8,942.83 us | 15,832.8 | 60.67 us |
| `DurableDelete` | 10,000 | 109.2 | 9,219.38 us | 15,386.2 | 58.04 us |
| `ReopenOpen` | 10,000 | 34.7 | 28.80 ms | 1,567.1 | 0.64 ms |

```mermaid
xychart-beta
    title "Server PointLookup Throughput (ops/s): Before vs After P7-M2"
    x-axis ["1c", "2c", "4c", "8c", "16c", "32c"]
    y-axis "Throughput (ops/s)" 0 --> 40000
    bar [179, 205, 118, 245, 172, 183]
    bar [7997, 9674, 30600, 35671, 12854, 38758]
```
