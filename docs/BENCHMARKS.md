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
