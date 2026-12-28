# RelTran-DB Write-Ahead Log (WAL) Format

## Overview

RelTran-DB uses a persistent binary Write-Ahead Log (`<db>.wal`) with explicit little-endian encoding, monotonic 64-bit Log Sequence Numbers (`Lsn`), and per-header/per-record CRC32C checksums.

## WAL File Header (32 bytes, offset 0)

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| 0 | 4 | `magic` | `0x5254574C` (`"RTWL"`) |
| 4 | 2 | `format_version` | `1` |
| 6 | 2 | `reserved` | `0` |
| 8 | 8 | `db_identity` | 64-bit database identity |
| 16 | 8 | `checkpoint_lsn` | Latest durable checkpoint LSN (`0` if none) |
| 24 | 4 | `header_crc32c` | CRC32C of bytes `[0..24)` |
| 28 | 4 | `padding` | `0` |

## WAL Record Layout (44-byte overhead + payload)

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| 0 | 4 | `total_length` | Total record bytes (`44 <= total_length <= 1 MiB`) |
| 4 | 8 | `lsn` | Strictly monotonic `Lsn` (`>= 1`) |
| 12 | 8 | `prev_lsn` | Previous `Lsn` for this transaction (`0` if first) |
| 20 | 8 | `txn_id` | Transaction ID |
| 28 | 1 | `record_type` | `1=BEGIN`, `2=PAGE_REDO`, `3=PAGE_UNDO`, `4=FILE_ALLOC`, `5=COMMIT`, `6=ABORT`, `7=CHECKPOINT` |
| 29 | 1 | `flags` | Record flags |
| 30 | 2 | `reserved` | `0` |
| 32 | 4 | `page_id` | Target `PageId` (`PageId::Invalid()` if none) |
| 36 | 4 | `payload_length` | `total_length - 44` |
| 40 | N | `payload` | Record payload bytes |
| 40+N | 4 | `crc32c` | CRC32C of bytes `[0..40+N)` |

## Tail vs. Corruption Handling

- **Incomplete tail**: Partial header/body bytes or a torn-write checksum mismatch at the exact end of the WAL are treated as an incomplete tail (`had_incomplete_tail = true`), allowing `WalManager::Open` to truncate cleanly to `valid_end_offset`.
- **Mid-log corruption**: Invalid magic, unsupported version, `db_identity` mismatch, invalid record length/type, non-monotonic LSN, or checksum mismatch before EOF are rejected with `kCorruptedData`, `kUnsupportedVersion`, or `kChecksumMismatch`.
