#pragma once

#include "reltran/error.hpp"
#include "reltran/file_io.hpp"
#include "reltran/types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace reltran {

inline constexpr std::uint32_t kWalMagic = 0x5254574CU;  // "RTWL"
inline constexpr std::uint16_t kWalFormatVersion = 1U;
inline constexpr std::size_t kWalHeaderSize = 32U;
inline constexpr std::size_t kWalRecordOverhead = 44U;
inline constexpr std::size_t kMaxWalRecordBytes = 1024U * 1024U;  // 1 MiB

enum class WalRecordType : std::uint8_t {
  kInvalid = 0,
  kBegin = 1,
  kPageRedo = 2,
  kPageUndo = 3,
  kFileAlloc = 4,
  kCommit = 5,
  kAbort = 6,
  kCheckpoint = 7,
};

[[nodiscard]] bool IsValidWalRecordType(std::uint8_t raw) noexcept;
[[nodiscard]] std::string_view WalRecordTypeName(WalRecordType type) noexcept;

struct WalHeader {
  std::uint32_t magic{kWalMagic};
  std::uint16_t format_version{kWalFormatVersion};
  std::uint16_t reserved{0};
  std::uint64_t db_identity{0};
  Lsn checkpoint_lsn{Lsn(0)};
};

struct WalRecord {
  Lsn lsn{Lsn(0)};
  Lsn prev_lsn{Lsn(0)};
  TxnId txn_id{TxnId::Invalid()};
  WalRecordType type{WalRecordType::kInvalid};
  std::uint8_t flags{0};
  PageId page_id{PageId::Invalid()};
  std::vector<std::byte> payload;
};

struct WalScanResult {
  WalHeader header;
  std::vector<WalRecord> records;
  std::uint64_t valid_end_offset{kWalHeaderSize};
  bool had_incomplete_tail{false};
};

/// Encodes and decodes WalHeader / WalRecord with explicit little-endian layout and CRC32C.
[[nodiscard]] std::vector<std::byte> EncodeWalHeader(const WalHeader& hdr);
[[nodiscard]] Result<WalHeader> DecodeWalHeader(std::span<const std::byte> bytes);
[[nodiscard]] Result<std::vector<std::byte>> EncodeWalRecord(const WalRecord& rec);
[[nodiscard]] Result<WalRecord> DecodeWalRecord(std::span<const std::byte> bytes);

/// RAII sequential WAL file writer.
class WalWriter {
 public:
  [[nodiscard]] static Result<WalWriter> Create(const std::filesystem::path& path,
                                                std::uint64_t db_identity,
                                                bool truncate = true);
  [[nodiscard]] static Result<WalWriter> Open(const std::filesystem::path& path,
                                              std::uint64_t append_offset,
                                              WalHeader header);

  WalWriter(WalWriter&&) noexcept = default;
  WalWriter& operator=(WalWriter&&) noexcept = default;

  [[nodiscard]] Status Append(const WalRecord& rec);
  Status UpdateHeader(const WalHeader& hdr);
  Status Sync();
  Status TruncateTo(std::uint64_t new_size);
  Status Close();

  [[nodiscard]] std::uint64_t WriteOffset() const noexcept { return write_offset_; }
  [[nodiscard]] const WalHeader& Header() const noexcept { return header_; }
  [[nodiscard]] const std::filesystem::path& Path() const noexcept { return path_; }

 private:
  WalWriter(std::filesystem::path path,
            FileHandle file,
            WalHeader header,
            std::uint64_t write_offset)
      : path_(std::move(path)),
        file_(std::move(file)),
        header_(header),
        write_offset_(write_offset) {}

  std::filesystem::path path_;
  FileHandle file_;
  WalHeader header_;
  std::uint64_t write_offset_{kWalHeaderSize};
};

/// RAII WAL file reader with incomplete-tail vs mid-log corruption detection.
class WalReader {
 public:
  [[nodiscard]] static Result<WalScanResult> ScanFile(const std::filesystem::path& path,
                                                      std::uint64_t expected_db_identity = 0,
                                                      bool validate_db_identity = false,
                                                      bool allow_incomplete_tail = true);
};

/// Thread-safe Write-Ahead Log coordinator managing monotonic LSNs and durable sync.
class WalManager {
 public:
  enum class FaultPoint {
    kBeforeWalAppend,
    kBeforeCommitAppend,
    kAfterCommitAppendBeforeSync,
    kDuringWalSync,
    kAfterWalSyncBeforeData,
    kDuringDataWrite,
    kBeforeCheckpointSync,
    kBeforeCheckpointRotate,
  };
  using FaultHook = std::function<Status(FaultPoint)>;

  [[nodiscard]] static Result<std::unique_ptr<WalManager>> Create(
      const std::filesystem::path& wal_path,
      std::uint64_t db_identity,
      bool truncate = true);

  [[nodiscard]] static Result<std::unique_ptr<WalManager>> Open(
      const std::filesystem::path& wal_path,
      std::uint64_t expected_db_identity);

  [[nodiscard]] Result<Lsn> AppendRecord(WalRecord rec);
  Status FlushTo(Lsn target_lsn);
  Status Sync();
  Status SetCheckpointLsn(Lsn checkpoint_lsn);
  Status ResetForCheckpoint(Lsn new_checkpoint_lsn);
  /// Atomically replaces the WAL file with a clean header carrying new_checkpoint_lsn.
  Status ResetViaAtomicReplace(Lsn new_checkpoint_lsn);
  /// Appends a kCheckpoint record, syncs WAL, and atomically rotates the WAL file.
  [[nodiscard]] Result<Lsn> CheckpointAndRotate(std::uint32_t db_num_pages);
  Status Close();

  [[nodiscard]] bool IsHealthy() const noexcept {
    return writer_healthy_.load(std::memory_order_acquire);
  }
  [[nodiscard]] bool HasActiveTxnMutations() const noexcept {
    return active_txn_has_mutations_.load(std::memory_order_acquire);
  }

  // Transaction-scoped physical logging helpers
  Status BeginWalTxn(TxnId txn_id);
  [[nodiscard]] bool HasActiveWalTxn() const noexcept {
    return active_txn_id_.load(std::memory_order_acquire) != 0ULL;
  }
  [[nodiscard]] TxnId ActiveWalTxnId() const noexcept {
    return TxnId(active_txn_id_.load(std::memory_order_acquire));
  }
  Status LogPageUndoIfNeeded(TxnId txn_id, PageId page_id, std::span<const std::byte> before_raw);
  [[nodiscard]] Result<Lsn> LogPageRedo(TxnId txn_id,
                                        PageId page_id,
                                        std::span<const std::byte> after_raw);
  [[nodiscard]] Result<Lsn> LogFileAlloc(TxnId txn_id,
                                         std::uint32_t old_num_pages,
                                         std::uint32_t new_num_pages);
  Status CommitWalTxn(TxnId txn_id);
  Status AbortWalTxn(TxnId txn_id);

  void SetFaultHook(FaultHook hook) {
    std::lock_guard<std::mutex> lk(mutex_);
    fault_hook_ = std::move(hook);
  }
  Status CheckFault(FaultPoint pt) {
    std::lock_guard<std::mutex> lk(mutex_);
    return fault_hook_ ? fault_hook_(pt) : Status::Ok();
  }

  [[nodiscard]] Lsn NextLsn() const noexcept {
    return Lsn(next_lsn_.load(std::memory_order_acquire));
  }
  [[nodiscard]] Lsn FlushedLsn() const noexcept {
    return Lsn(flushed_lsn_.load(std::memory_order_acquire));
  }
  [[nodiscard]] Lsn DurableLsn() const noexcept {
    return Lsn(durable_lsn_.load(std::memory_order_acquire));
  }
  [[nodiscard]] std::uint64_t DbIdentity() const noexcept { return header_.db_identity; }
  [[nodiscard]] Lsn CheckpointLsn() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return header_.checkpoint_lsn;
  }
  [[nodiscard]] const std::filesystem::path& Path() const noexcept { return writer_.Path(); }
  [[nodiscard]] std::uint64_t FileSizeBytes() const noexcept {
    return file_size_bytes_.load(std::memory_order_acquire);
  }

 private:
  WalManager(WalWriter writer, WalHeader header, Lsn next_lsn, Lsn durable_lsn)
      : writer_(std::move(writer)),
        header_(header),
        next_lsn_(next_lsn.value()),
        flushed_lsn_(durable_lsn.value()),
        durable_lsn_(durable_lsn.value()),
        file_size_bytes_(writer_.WriteOffset()) {}

  mutable std::mutex mutex_;
  WalWriter writer_;
  WalHeader header_;
  std::atomic<std::uint64_t> next_lsn_{1};
  std::atomic<std::uint64_t> flushed_lsn_{0};
  std::atomic<std::uint64_t> durable_lsn_{0};
  std::atomic<std::uint64_t> file_size_bytes_{kWalHeaderSize};
  std::atomic<std::uint64_t> active_txn_id_{0};
  std::atomic<bool> active_txn_has_mutations_{false};
  std::atomic<bool> writer_healthy_{true};
  Lsn active_prev_lsn_{Lsn(0)};
  std::unordered_set<std::uint32_t> undo_logged_pages_;
  FaultHook fault_hook_;
};

}  // namespace reltran
