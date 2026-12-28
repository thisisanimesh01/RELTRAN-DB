#pragma once

#include "reltran/error.hpp"
#include "reltran/types.hpp"

#include <cstdint>
#include <filesystem>

namespace reltran {

struct BackupManifest {
  static constexpr std::uint32_t kFormatVersion = 1;

  std::uint32_t format_version{kFormatVersion};
  std::uint64_t db_identity{0};
  std::uint32_t page_size{0};
  std::uint32_t num_pages{0};
  Lsn checkpoint_lsn{0};
  std::uint64_t db_file_size{0};
  std::uint32_t db_crc32c{0};
  std::uint64_t wal_file_size{0};
  std::uint32_t wal_crc32c{0};
};

/// Consistent quiesced/checkpointed offline/quiesced backup & restore manager.
/// Stages backups in a temporary directory, writes a CRC32C-verified manifest,
/// and atomically publishes via directory rename.
class BackupManager {
 public:
  static Status CreateBackup(const std::filesystem::path& db_path,
                             const std::filesystem::path& wal_path,
                             std::uint64_t db_identity,
                             std::uint32_t page_size,
                             std::uint32_t num_pages,
                             Lsn checkpoint_lsn,
                             const std::filesystem::path& backup_dir);

  [[nodiscard]] static Result<BackupManifest> VerifyBackup(
      const std::filesystem::path& backup_dir);

  static Status RestoreBackup(const std::filesystem::path& backup_dir,
                              const std::filesystem::path& dest_db_path);
};

}  // namespace reltran
