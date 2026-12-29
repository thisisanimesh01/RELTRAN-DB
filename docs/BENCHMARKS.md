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

## Client-Server & Networking Benchmarks (Phase 6 Release Build)

Executable: `./build/release/reltran_server_bench` (loopback `127.0.0.1`, 4 worker threads, `max_connections=64`, 1,000-row table, PBKDF2-HMAC-SHA256 auth, macOS `F_FULLFSYNC` on durable writes, Apple Silicon M1).

| Workload | Clients | Attempted | Succeeded | Errors | Throughput | p50 | p95 | p99 | Max |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| `Connect+PBKDF2Auth` | 1 | 10 | 10 | 0 | 72.4 ops/s | 12.584ms | 15.832ms | 15.832ms | 20.557ms |
| `PointLookup (Ordinary SQL)` | 1 | 200 | 200 | 0 | 246.5 ops/s | 4.005ms | 5.413ms | 6.983ms | 8.088ms |
| `PointLookup (Prepared)` | 1 | 200 | 200 | 0 | 256.4 ops/s | 3.985ms | 5.018ms | 6.396ms | 7.599ms |
| `PointLookup (Prepared)` | 2 | 400 | 400 | 0 | 253.5 ops/s | 7.936ms | 12.957ms | 19.615ms | 25.822ms |
| `PointLookup (Prepared)` | 4 | 800 | 800 | 0 | 251.8 ops/s | 16.049ms | 26.042ms | 29.224ms | 38.081ms |
| `PointLookup (Prepared)` | 8 | 800 | 800 | 0 | 261.9 ops/s | 31.002ms | 43.319ms | 48.075ms | 56.636ms |
| `PointLookup (Prepared)` | 16 | 1600 | 1600 | 0 | 248.1 ops/s | 63.808ms | 82.543ms | 104.737ms | 116.011ms |
| `PointLookup (Prepared)` | 32 | 3200 | 3200 | 0 | 238.7 ops/s | 129.334ms | 178.948ms | 221.839ms | 372.977ms |
| `SeqScan COUNT(*)` | 4 | 80 | 80 | 0 | 243.0 ops/s | 16.079ms | 21.994ms | 23.310ms | 24.022ms |
| `DurableWrite (Disjoint UPDATE)` | 4 | 160 | 160 | 0 | 113.9 ops/s | 34.696ms | 46.980ms | 53.858ms | 67.873ms |
| `Mixed 80R/20W` | 4 | 200 | 200 | 0 | 191.8 ops/s | 18.060ms | 33.271ms | 91.853ms | 105.311ms |
| `LongLivedSession (1000 ops)` | 1 | 1000 | 1000 | 0 | 235.2 ops/s | 4.044ms | 6.002ms | 8.089ms | 11.532ms |

- Server totals: `9,088` completed requests, `0` failed requests, `171,019` buffer pool hits, `18` buffer pool misses, `328,544` WAL bytes, `9,788` committed transactions, `0` write conflicts.
- Process resources: `max_rss = 7.83 MiB`, `user_cpu = 4.42s`, `sys_cpu = 4.67s`.
