#include "reltran/backup.hpp"

#include "reltran/checksum.hpp"
#include "reltran/file_io.hpp"
#include "reltran/wal.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace reltran {

namespace {

constexpr std::size_t kCopyChunkSize = 65536;
constexpr const char* kManifestMagic = "RELTRAN_BACKUP_V1";

Status ValidateSafeBackupPath(const std::filesystem::path& p, const char* label) {
  if (p.empty()) {
    return Status::Err(ErrorCode::kInvalidArgument, std::string(label) + " path is empty");
  }
  for (const auto& part : p) {
    if (part == "..") {
      return Status::Err(ErrorCode::kInvalidArgument,
                         std::string(label) + " path must not contain '..' traversal");
    }
  }
  std::error_code ec;
  if (std::filesystem::is_symlink(p, ec)) {
    return Status::Err(ErrorCode::kInvalidArgument,
                       std::string(label) + " path must not be a symlink");
  }
  return Status::Ok();
}

struct CopyStats {
  std::uint64_t bytes{0};
  std::uint32_t crc{0};
};

Result<CopyStats> CopyFileWithCrc(const std::filesystem::path& src,
                                  const std::filesystem::path& dst) {
  auto in_res = FileHandle::Open(src, true);
  if (!in_res.ok()) return in_res.error();
  auto out_res = FileHandle::Create(dst, true);
  if (!out_res.ok()) return out_res.error();

  FileHandle& in = in_res.value();
  FileHandle& out = out_res.value();

  const auto size_res = in.Size();
  if (!size_res.ok()) return size_res.error();
  const std::uint64_t total_size = size_res.value();

  std::vector<std::byte> buf(kCopyChunkSize);
  CopyStats stats;
  std::uint64_t offset = 0;
  while (offset < total_size) {
    const std::size_t to_read =
        static_cast<std::size_t>(std::min<std::uint64_t>(kCopyChunkSize, total_size - offset));
    auto span = std::span<std::byte>(buf).subspan(0, to_read);
    if (const Status rs = in.ReadExact(FileOffset(offset), span); !rs.ok()) {
      return rs.error();
    }
    if (const Status ws = out.WriteExact(FileOffset(offset), span); !ws.ok()) {
      return ws.error();
    }
    stats.crc = (offset == 0) ? Crc32c(span) : Crc32cExtend(stats.crc, span);
    offset += to_read;
  }
  stats.bytes = offset;
  if (const Status ss = out.Sync(); !ss.ok()) return ss.error();
  if (const Status cs = out.Close(); !cs.ok()) return cs.error();
  return stats;
}

Result<CopyStats> ComputeFileCrc(const std::filesystem::path& p) {
  auto in_res = FileHandle::Open(p, true);
  if (!in_res.ok()) return in_res.error();
  FileHandle& in = in_res.value();

  const auto size_res = in.Size();
  if (!size_res.ok()) return size_res.error();
  const std::uint64_t total_size = size_res.value();

  std::vector<std::byte> buf(kCopyChunkSize);
  CopyStats stats;
  std::uint64_t offset = 0;
  while (offset < total_size) {
    const std::size_t to_read =
        static_cast<std::size_t>(std::min<std::uint64_t>(kCopyChunkSize, total_size - offset));
    auto span = std::span<std::byte>(buf).subspan(0, to_read);
    if (const Status rs = in.ReadExact(FileOffset(offset), span); !rs.ok()) {
      return rs.error();
    }
    stats.crc = (offset == 0) ? Crc32c(span) : Crc32cExtend(stats.crc, span);
    offset += to_read;
  }
  stats.bytes = offset;
  return stats;
}

std::string SerializeManifestBody(const BackupManifest& m) {
  std::ostringstream oss;
  oss << "magic=" << kManifestMagic << "\n"
      << "format_version=" << m.format_version << "\n"
      << "db_identity=" << m.db_identity << "\n"
      << "page_size=" << m.page_size << "\n"
      << "num_pages=" << m.num_pages << "\n"
      << "checkpoint_lsn=" << m.checkpoint_lsn.value() << "\n"
      << "db_file_size=" << m.db_file_size << "\n"
      << "db_crc32c=" << m.db_crc32c << "\n"
      << "wal_file_size=" << m.wal_file_size << "\n"
      << "wal_crc32c=" << m.wal_crc32c << "\n";
  return oss.str();
}

Result<BackupManifest> ParseAndVerifyManifest(const std::filesystem::path& manifest_path) {
  std::ifstream ifs(manifest_path, std::ios::binary);
  if (!ifs.is_open()) {
    return Result<BackupManifest>::Err(ErrorCode::kNotFound, "backup.manifest not found");
  }
  std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
  const std::string crc_prefix = "manifest_crc32c=";
  const std::size_t crc_pos = content.rfind(crc_prefix);
  if (crc_pos == std::string::npos) {
    return Result<BackupManifest>::Err(ErrorCode::kCorruptedData,
                                       "backup.manifest missing checksum");
  }
  const std::string body = content.substr(0, crc_pos);
  const std::string crc_line = content.substr(crc_pos + crc_prefix.size());
  std::uint64_t expected_crc = 0;
  try {
    expected_crc = std::stoull(crc_line);
  } catch (...) {
    return Result<BackupManifest>::Err(ErrorCode::kCorruptedData,
                                       "invalid manifest_crc32c in backup.manifest");
  }
  const auto body_bytes = std::as_bytes(std::span<const char>(body.data(), body.size()));
  const std::uint32_t actual_crc = Crc32c(body_bytes);
  if (actual_crc != static_cast<std::uint32_t>(expected_crc)) {
    return Result<BackupManifest>::Err(ErrorCode::kChecksumMismatch,
                                       "backup.manifest checksum mismatch");
  }

  BackupManifest m;
  std::istringstream iss(body);
  std::string line;
  std::string magic;
  while (std::getline(iss, line)) {
    const std::size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = line.substr(0, eq);
    const std::string val = line.substr(eq + 1);
    try {
      if (key == "magic") {
        magic = val;
      } else if (key == "format_version") {
        m.format_version = static_cast<std::uint32_t>(std::stoul(val));
      } else if (key == "db_identity") {
        m.db_identity = std::stoull(val);
      } else if (key == "page_size") {
        m.page_size = static_cast<std::uint32_t>(std::stoul(val));
      } else if (key == "num_pages") {
        m.num_pages = static_cast<std::uint32_t>(std::stoul(val));
      } else if (key == "checkpoint_lsn") {
        m.checkpoint_lsn = Lsn(std::stoull(val));
      } else if (key == "db_file_size") {
        m.db_file_size = std::stoull(val);
      } else if (key == "db_crc32c") {
        m.db_crc32c = static_cast<std::uint32_t>(std::stoul(val));
      } else if (key == "wal_file_size") {
        m.wal_file_size = std::stoull(val);
      } else if (key == "wal_crc32c") {
        m.wal_crc32c = static_cast<std::uint32_t>(std::stoul(val));
      }
    } catch (...) {
      return Result<BackupManifest>::Err(ErrorCode::kCorruptedData,
                                         "malformed field in backup.manifest: " + key);
    }
  }
  if (magic != kManifestMagic || m.format_version != BackupManifest::kFormatVersion) {
    return Result<BackupManifest>::Err(ErrorCode::kCorruptedData,
                                       "unsupported backup manifest version or magic");
  }
  return m;
}

}  // namespace

Status BackupManager::CreateBackup(const std::filesystem::path& db_path,
                                   const std::filesystem::path& wal_path,
                                   std::uint64_t db_identity,
                                   std::uint32_t page_size,
                                   std::uint32_t num_pages,
                                   Lsn checkpoint_lsn,
                                   const std::filesystem::path& backup_dir) {
  if (const Status s = ValidateSafeBackupPath(backup_dir, "backup destination"); !s.ok()) {
    return s;
  }
  std::error_code ec;
  if (std::filesystem::exists(backup_dir, ec)) {
    return Status::Err(ErrorCode::kAlreadyExists,
                       "backup destination already exists: " + backup_dir.string());
  }

  std::filesystem::path tmp_dir = backup_dir;
  tmp_dir += ".tmp";
  if (std::filesystem::is_symlink(tmp_dir, ec)) {
    return Status::Err(ErrorCode::kInvalidArgument, "temporary backup path is a symlink");
  }
  std::filesystem::remove_all(tmp_dir, ec);
  if (!std::filesystem::create_directories(tmp_dir, ec)) {
    return Status::Err(ErrorCode::kIoError,
                       "failed to create staging backup directory: " + ec.message());
  }

  auto cleanup_tmp = [&]() {
    std::error_code rm_ec;
    std::filesystem::remove_all(tmp_dir, rm_ec);
  };

  const std::filesystem::path dst_db = tmp_dir / "data.db";
  const std::filesystem::path dst_wal = tmp_dir / "data.db.wal";
  const std::filesystem::path dst_manifest = tmp_dir / "backup.manifest";

  auto db_stats = CopyFileWithCrc(db_path, dst_db);
  if (!db_stats.ok()) {
    cleanup_tmp();
    return Status(db_stats.error());
  }
  auto wal_stats = CopyFileWithCrc(wal_path, dst_wal);
  if (!wal_stats.ok()) {
    cleanup_tmp();
    return Status(wal_stats.error());
  }

  BackupManifest m;
  m.db_identity = db_identity;
  m.page_size = page_size;
  m.num_pages = num_pages;
  m.checkpoint_lsn = checkpoint_lsn;
  m.db_file_size = db_stats.value().bytes;
  m.db_crc32c = db_stats.value().crc;
  m.wal_file_size = wal_stats.value().bytes;
  m.wal_crc32c = wal_stats.value().crc;

  const std::string body = SerializeManifestBody(m);
  const std::uint32_t mcrc =
      Crc32c(std::as_bytes(std::span<const char>(body.data(), body.size())));
  const std::string full = body + "manifest_crc32c=" + std::to_string(mcrc) + "\n";

  {
    auto mf_res = FileHandle::Create(dst_manifest, true);
    if (!mf_res.ok()) {
      cleanup_tmp();
      return Status(mf_res.error());
    }
    const auto bytes = std::as_bytes(std::span<const char>(full.data(), full.size()));
    if (const Status ws = mf_res.value().WriteExact(FileOffset(0), bytes); !ws.ok()) {
      cleanup_tmp();
      return ws;
    }
    if (const Status ss = mf_res.value().Sync(); !ss.ok()) {
      cleanup_tmp();
      return ss;
    }
    if (const Status cs = mf_res.value().Close(); !cs.ok()) {
      cleanup_tmp();
      return cs;
    }
  }

  if (const Status ds = FileHandle::SyncParentDirectory(dst_manifest); !ds.ok()) {
    cleanup_tmp();
    return ds;
  }

  std::filesystem::rename(tmp_dir, backup_dir, ec);
  if (ec) {
    cleanup_tmp();
    return Status::Err(ErrorCode::kIoError,
                       "failed to publish backup directory: " + ec.message());
  }
  return FileHandle::SyncParentDirectory(backup_dir);
}

Result<BackupManifest> BackupManager::VerifyBackup(const std::filesystem::path& backup_dir) {
  if (const Status s = ValidateSafeBackupPath(backup_dir, "backup directory"); !s.ok()) {
    return s.error();
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(backup_dir, ec)) {
    return Result<BackupManifest>::Err(ErrorCode::kNotFound, "backup directory does not exist");
  }

  const std::filesystem::path mf_path = backup_dir / "backup.manifest";
  const std::filesystem::path db_file = backup_dir / "data.db";
  const std::filesystem::path wal_file = backup_dir / "data.db.wal";
  if (std::filesystem::is_symlink(mf_path, ec) || std::filesystem::is_symlink(db_file, ec) ||
      std::filesystem::is_symlink(wal_file, ec)) {
    return Result<BackupManifest>::Err(ErrorCode::kInvalidArgument,
                                       "backup files must not be symlinks");
  }

  auto m_res = ParseAndVerifyManifest(mf_path);
  if (!m_res.ok()) return m_res.error();
  const BackupManifest& m = m_res.value();

  auto db_stats = ComputeFileCrc(db_file);
  if (!db_stats.ok()) return db_stats.error();
  if (db_stats.value().bytes != m.db_file_size || db_stats.value().crc != m.db_crc32c) {
    return Result<BackupManifest>::Err(ErrorCode::kChecksumMismatch,
                                       "backup data.db size or CRC32C mismatch");
  }

  auto wal_stats = ComputeFileCrc(wal_file);
  if (!wal_stats.ok()) return wal_stats.error();
  if (wal_stats.value().bytes != m.wal_file_size || wal_stats.value().crc != m.wal_crc32c) {
    return Result<BackupManifest>::Err(ErrorCode::kChecksumMismatch,
                                       "backup data.db.wal size or CRC32C mismatch");
  }

  auto wal_scan = WalReader::ScanFile(wal_file, m.db_identity, true, false);
  if (!wal_scan.ok()) {
    return wal_scan.error();
  }
  return m;
}

Status BackupManager::RestoreBackup(const std::filesystem::path& backup_dir,
                                    const std::filesystem::path& dest_db_path) {
  if (const Status s = ValidateSafeBackupPath(dest_db_path, "restore destination"); !s.ok()) {
    return s;
  }
  std::filesystem::path dest_wal_path = dest_db_path;
  dest_wal_path += ".wal";

  std::error_code ec;
  if (std::filesystem::exists(dest_db_path, ec) || std::filesystem::exists(dest_wal_path, ec)) {
    return Status::Err(ErrorCode::kAlreadyExists,
                       "restore destination already exists: " + dest_db_path.string());
  }

  auto verify_res = VerifyBackup(backup_dir);
  if (!verify_res.ok()) {
    return Status(verify_res.error());
  }

  if (dest_db_path.has_parent_path()) {
    std::filesystem::create_directories(dest_db_path.parent_path(), ec);
  }

  std::filesystem::path tmp_db = dest_db_path;
  tmp_db += ".restore_tmp";
  std::filesystem::path tmp_wal = dest_wal_path;
  tmp_wal += ".restore_tmp";

  auto cleanup = [&]() {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_db, rm_ec);
    std::filesystem::remove(tmp_wal, rm_ec);
  };

  auto c1 = CopyFileWithCrc(backup_dir / "data.db", tmp_db);
  if (!c1.ok()) {
    cleanup();
    return Status(c1.error());
  }
  auto c2 = CopyFileWithCrc(backup_dir / "data.db.wal", tmp_wal);
  if (!c2.ok()) {
    cleanup();
    return Status(c2.error());
  }

  std::filesystem::rename(tmp_db, dest_db_path, ec);
  if (ec) {
    cleanup();
    return Status::Err(ErrorCode::kIoError, "failed to publish restored db: " + ec.message());
  }
  std::filesystem::rename(tmp_wal, dest_wal_path, ec);
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(dest_db_path, rm_ec);
    cleanup();
    return Status::Err(ErrorCode::kIoError, "failed to publish restored wal: " + ec.message());
  }

  return FileHandle::SyncParentDirectory(dest_db_path);
}

}  // namespace reltran
