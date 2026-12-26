# RelTran-DB Storage Format Specification

## Design Principles

- **Explicit Endianness**: All multi-byte integers are encoded in little-endian byte order.
- **No Raw Struct Serialization**: Native C++ structs are never written directly to disk; all headers and records use explicit field-by-field serialization with bounds checking.
- **Fixed Page Size**: Default page size is 4096 bytes (configurable power of two in `[512, 65536]`).
- **Integrity Verification**: Both the database file header and every individual page carry CRC32C (Castagnoli) checksums.

## Database File Format (`*.reltran`)

A database file consists of a `page_size`-byte file header at offset `0`, followed by `num_pages` contiguous `page_size`-byte pages:

```text
Offset 0                       .. page_size           : Database File Header (zero-padded)
Offset (1 + i) * page_size     .. (2 + i) * page_size : Page i (PageId = i)
```

### Database File Header (28 bytes serialized, zero-padded to `page_size`)

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| `0` | 4 | `magic` | ASCII `"RTDB"` |
| `4` | 2 | `major_version` | Format major version (`1`) |
| `6` | 2 | `minor_version` | Format minor version (`0`) |
| `8` | 4 | `flags` | Reserved flags (`0`) |
| `12` | 4 | `metadata_crc32c` | CRC32C over bytes `[0..12)` |
| `16` | 4 | `page_size` | Page size in bytes (power of two) |
| `20` | 4 | `num_pages` | Number of allocated pages |
| `24` | 4 | `header_crc32c` | CRC32C over bytes `[0..24)` |

## Page Format (`page_size` bytes)

### Page Header (24 bytes)

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| `0` | 4 | `page_id` | 0-based `PageId` |
| `4` | 8 | `lsn` | Log sequence number (`0` in Phase 1) |
| `12` | 1 | `page_type` | `0=Invalid`, `1=Raw`, `2=Heap`, `3=BTreeInternal`, `4=BTreeLeaf`, `5=FreeList` |
| `13` | 1 | `flags` | Page flags |
| `14` | 2 | `free_space_offset` | Byte offset to free space (`>= 24`) |
| `16` | 4 | `reserved` | Reserved (`0`) |
| `20` | 4 | `checksum` | CRC32C over `[0..20)` concatenated with `[24..page_size)` |

### Page Payload

Bytes `[24 .. page_size)` (`4072` bytes for default `4096`-byte pages).
