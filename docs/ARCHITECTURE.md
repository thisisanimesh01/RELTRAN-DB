# RelTran-DB Architecture

RelTran-DB is a relational transactional database engine built from scratch in Modern C++20.

## Module Responsibilities

| Module | Layer | Responsibility |
| --- | --- | --- |
| **Disk Manager** | Storage | Low-level binary file I/O, page-aligned reads/writes, fsync, and file header management. |
| **Page Manager** | Storage | Fixed-size (4096-byte) page layout, page headers, checksums, and free-space/allocation tracking. |
| **Buffer Pool** | Memory | In-memory frame cache, page pinning/unpinning, dirty tracking, and LRU-K replacement. |
| **Record Storage** | Storage | Slotted page organization for variable-length tuples and record IDs. |
| **Heap Tables** | Access | Unordered table storage built over slotted pages and page directories. |
| **B+ Tree Index** | Access | Disk-backed ordered index supporting point lookups, range scans, splits, and merges. |
| **System Catalog** | Metadata | Persistent metadata for tables, columns, types, constraints, and indexes. |
| **SQL Processing** | Frontend | Lexer, recursive-descent/Pratt parser, AST, and semantic binder/type checker. |
| **Query Planner** | Optimizer | Logical-to-physical plan translation, predicate pushdown, join ordering, and cost estimation. |
| **Query Executor** | Execution | Volcano/iterator physical operators (scans, filters, projections, joins, aggregates, sorts). |
| **Transaction Manager** | Concurrency | Transaction lifecycle, MVCC version chains, snapshot isolation, lock manager, deadlock detection. |
| **Recovery Manager** | Durability | Write-ahead logging (WAL), durable commit ordering, fuzzy checkpointing, ARIES-style crash recovery. |
| **Server** | Networking | Asynchronous TCP server, wire protocol framing, session management, worker thread pool, auth. |
| **Client** | Ecosystem | Interactive SQL CLI and C++ client SDK with prepared statement support. |

## Dependency Directions

Dependencies flow strictly downward from higher-level subsystems to lower-level primitives. Cyclic dependencies between modules are prohibited.

```text
Client ──▶ Network Protocol ──▶ Server / Sessions
                                      │
                                      ▼
SQL Processing ──▶ Query Planner ──▶ Query Executor
                                      │
          ┌───────────────────────────┼───────────────────────────┐
          ▼                           ▼                           ▼
   System Catalog             Heap Tables / B+ Tree       Transaction Manager
          │                           │                           │
          └───────────────┬───────────┘                           │
                          ▼                                       ▼
                    Record Storage                         Recovery Manager
                          │                                       │
                          ▼                                       │
                     Buffer Pool                                  │
                          │                                       │
                          ▼                                       │
                    Page Manager ◀────────────────────────────────┘
                          │
                          ▼
                    Disk Manager
                          │
                          ▼
           Core Types / Errors / Serialization / File I/O
```

## Current Implementation Status

Phases 1–6 (39/47 milestones) are implemented: storage engine, B+ tree indexing, buffer pool, SQL frontend/planner/executor, MVCC snapshot isolation & locking, WAL/checkpoint/recovery/backup, and loopback TCP server, binary wire protocol, authentication/RBAC, prepared statements, client SDK/CLI, and observability. Phase 7 (profiling, optimization, security audits, cross-platform/release readiness) is pending.
