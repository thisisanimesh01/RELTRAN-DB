# RelTran-DB Storage Format Specification

## Status

The binary serialization primitives and on-disk page format are scheduled for **P1-M3** (Binary serialization and persistent file I/O) and **P1-M4** (Page abstraction and disk manager).

## Design Principles

- **Explicit Endianness**: All multi-byte integers are encoded in little-endian byte order, independent of host CPU architecture.
- **No Raw Struct Serialization**: Native C++ structs are never written directly to disk; all headers and records use explicit field-by-field serialization with bounds checking.
- **Fixed Page Size**: Default page size is 4096 bytes.
- **Integrity Verification**: Database file headers and individual pages carry checksums to detect silent corruption and truncated writes.
