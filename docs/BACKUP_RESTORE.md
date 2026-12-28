# RelTran-DB Backup & Restoration

## Overview

`BackupManager` (`include/reltran/backup.hpp`, `src/backup.cpp`) provides consistent quiesced/checkpointed backups with CRC32C integrity verification and atomic staging.

## Backup Format

A backup directory contains:
- `data.db`: Consistent checkpointed database file copy.
- `data.db.wal`: Matching rotated WAL file copy.
- `backup.manifest`: Versioned (`RELTRAN_BACKUP_V1`) metadata manifest containing `db_identity`, `page_size`, `num_pages`, `checkpoint_lsn`, `db_file_size`, `db_crc32c`, `wal_file_size`, `wal_crc32c`, and a trailing `manifest_crc32c`.

## Safety Guarantees

- **Quiesced Consistency**: `Database::Backup(dir)` acquires exclusive `ddl_mutex` + `index_read_mutex`, flushes all dirty pages, syncs the database file, and performs a checkpoint + WAL rotation before copying.
- **Atomic Staging**: Files are streamed in 64 KiB chunks into `<dir>.tmp`, synced, and published via `std::filesystem::rename` + parent-directory sync.
- **Path & Destination Safety**: Rejects empty paths, `..` path-traversal components, symlink targets, and already-existing backup or restore destinations (`ErrorCode::kAlreadyExists`).
- **Verification Before Restore**: `Database::Restore(backup_dir, dest_db)` runs `BackupManager::VerifyBackup(backup_dir)` (checking manifest CRC32C, file sizes, file CRC32C checksums, and WAL/DB identity) before staging `<dest_db>.restore_tmp` and publishing atomically.

## Usage

### C++ API
```cpp
ASSERT_TRUE(db->Backup("/path/to/backup_dir").ok());
ASSERT_TRUE(reltran::sql::Database::Restore("/path/to/backup_dir", "/path/to/restored.db").ok());
```

### CLI
```bash
# Offline / CLI-driven backup & restore
./reltran --backup my.db /path/to/backup_dir
./reltran --restore /path/to/backup_dir /path/to/restored.db

# Interactive dot-command
reltran> .backup /path/to/backup_dir
```

## Limitations

- Backups are quiesced/checkpointed full copies, not online incremental/streaming WAL-archiving backups.
