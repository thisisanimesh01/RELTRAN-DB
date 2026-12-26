# Changelog

All notable changes to RelTran-DB are documented in this file.

## [Unreleased]

### Added (P1-M2)
- Strongly typed identifiers (`PageId`, `SlotId`, `RecordId`, `TxnId`, `TableId`, `IndexId`, `Lsn`, `FileOffset`).
- Structured `ErrorCode`, `Error`, `Status`, and `Result<T>` error handling.
- Checked integer arithmetic (`CheckedAdd`, `CheckedSub`, `CheckedMul`, `CheckedCast`).
- `DatabaseConfig`, `ResourceLimits`, and input validation helpers.
- Thread-safe `Logger` with level filtering and custom sink support.

### Added (P1-M1)
- Initial repository structure (`include/reltran/`, `src/`, `tests/`, `docs/`, `.github/`).
- CMake + Ninja C++20 build system with `debug`, `release`, and `asan-ubsan` presets.
- GoogleTest integration and initial version unit tests.
- GitHub Actions CI workflow (Linux Debug/Release, macOS Debug/Release, Linux ASan/UBSan).
- Architecture, roadmap, storage format, and agent convention documentation.
