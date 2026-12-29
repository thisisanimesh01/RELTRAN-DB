#include "reltran/wal.hpp"

#include "reltran/checked_math.hpp"
#include "reltran/checksum.hpp"
#include "reltran/serialization.hpp"

#include <cstring>

namespace reltran {

bool IsValidWalRecordType(std::uint8_t raw) noexcept {
  return raw >= static_cast<std::uint8_t>(WalRecordType::kBegin) &&
         raw <= static_cast<std::uint8_t>(WalRecordType::kCheckpoint);
}

std::string_view WalRecordTypeName(WalRecordType type) noexcept {
  switch (type) {
    case WalRecordType::kInvalid:
      return "INVALID";
    case WalRecordType::kBegin:
      return "BEGIN";
    case WalRecordType::kPageRedo:
      return "PAGE_REDO";
    case WalRecordType::kPageUndo:
      return "PAGE_UNDO";
    case WalRecordType::kFileAlloc:
      return "FILE_ALLOC";
    case WalRecordType::kCommit:
      return "COMMIT";
    case WalRecordType::kAbort:
      return "ABORT";
    case WalRecordType::kCheckpoint:
      return "CHECKPOINT";
  }
  return "UNKNOWN";
}

std::vector<std::byte> EncodeWalHeader(const WalHeader& hdr) {
  std::vector<std::byte> buf(kWalHeaderSize, std::byte{0});
  SpanWriter w(buf);
  (void)w.WriteU32(hdr.magic);
  (void)w.WriteU16(hdr.format_version);
  (void)w.WriteU16(hdr.reserved);
  (void)w.WriteU64(hdr.db_identity);
  (void)w.WriteU64(hdr.checkpoint_lsn.value());
  const std::uint32_t crc = Crc32c(std::span<const std::byte>(buf).first(24));
  (void)w.WriteU32(crc);
  (void)w.WriteU32(0U);
  return buf;
}

Result<WalHeader> DecodeWalHeader(std::span<const std::byte> bytes) {
  if (bytes.size() < kWalHeaderSize) {
    return Result<WalHeader>::Err(ErrorCode::kBufferTooSmall, "truncated WAL header");
  }
  BinaryReader r(bytes.first(kWalHeaderSize));
  const auto magic = r.ReadU32();
  const auto ver = r.ReadU16();
  const auto res = r.ReadU16();
  const auto db_id = r.ReadU64();
  const auto cp_lsn = r.ReadU64();
  const auto stored_crc = r.ReadU32();
  if (!magic.ok() || !ver.ok() || !res.ok() || !db_id.ok() || !cp_lsn.ok() || !stored_crc.ok()) {
    return Result<WalHeader>::Err(ErrorCode::kCorruptedData, "malformed WAL header");
  }
  if (magic.value() != kWalMagic) {
    return Result<WalHeader>::Err(ErrorCode::kCorruptedData, "invalid WAL magic");
  }
  if (ver.value() != kWalFormatVersion) {
    return Result<WalHeader>::Err(ErrorCode::kUnsupportedVersion, "unsupported WAL version");
  }
  const std::uint32_t computed_crc = Crc32c(bytes.first(24));
  if (computed_crc != stored_crc.value()) {
    return Result<WalHeader>::Err(ErrorCode::kChecksumMismatch, "WAL header checksum mismatch");
  }
  return WalHeader{magic.value(), ver.value(), res.value(), db_id.value(), Lsn(cp_lsn.value())};
}

Result<std::vector<std::byte>> EncodeWalRecord(const WalRecord& rec) {
  if (!IsValidWalRecordType(static_cast<std::uint8_t>(rec.type))) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kInvalidArgument,
                                               "invalid WAL record type");
  }
  const auto total_len_res = CheckedAdd(kWalRecordOverhead, rec.payload.size());
  if (!total_len_res.ok() || total_len_res.value() > kMaxWalRecordBytes) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kResourceExhausted,
                                               "WAL record size exceeds limit");
  }
  const std::size_t total_len = total_len_res.value();

  std::vector<std::byte> buf(total_len, std::byte{0});
  SpanWriter w(buf);
  if (const Status s = w.WriteU32(static_cast<std::uint32_t>(total_len)); !s.ok()) return s.error();
  if (const Status s = w.WriteU64(rec.lsn.value()); !s.ok()) return s.error();
  if (const Status s = w.WriteU64(rec.prev_lsn.value()); !s.ok()) return s.error();
  if (const Status s = w.WriteU64(rec.txn_id.value()); !s.ok()) return s.error();
  if (const Status s = w.WriteU8(static_cast<std::uint8_t>(rec.type)); !s.ok()) return s.error();
  if (const Status s = w.WriteU8(rec.flags); !s.ok()) return s.error();
  if (const Status s = w.WriteU16(0U); !s.ok()) return s.error();
  if (const Status s = w.WriteU32(rec.page_id.value()); !s.ok()) return s.error();
  if (const Status s = w.WriteU32(static_cast<std::uint32_t>(rec.payload.size())); !s.ok()) {
    return s.error();
  }
  if (!rec.payload.empty()) {
    if (const Status s = w.WriteRawBytes(rec.payload); !s.ok()) return s.error();
  }
  const std::uint32_t crc = Crc32c(std::span<const std::byte>(buf).first(total_len - 4U));
  if (const Status s = w.WriteU32(crc); !s.ok()) return s.error();
  return buf;
}

Result<WalRecord> DecodeWalRecord(std::span<const std::byte> bytes) {
  if (bytes.size() < kWalRecordOverhead) {
    return Result<WalRecord>::Err(ErrorCode::kBufferTooSmall, "truncated WAL record");
  }
  BinaryReader r(bytes);
  const auto total_len = r.ReadU32();
  if (!total_len.ok()) return total_len.error();
  if (total_len.value() < kWalRecordOverhead || total_len.value() > kMaxWalRecordBytes ||
      total_len.value() > bytes.size()) {
    return Result<WalRecord>::Err(ErrorCode::kCorruptedData, "invalid WAL record length");
  }

  const std::span<const std::byte> rec_span = bytes.first(total_len.value());
  BinaryReader rr(rec_span);
  (void)rr.ReadU32();  // total_len
  const auto lsn = rr.ReadU64();
  const auto prev_lsn = rr.ReadU64();
  const auto txn_id = rr.ReadU64();
  const auto type_raw = rr.ReadU8();
  const auto flags = rr.ReadU8();
  const auto reserved = rr.ReadU16();
  const auto page_id = rr.ReadU32();
  const auto payload_len = rr.ReadU32();
  if (!lsn.ok() || !prev_lsn.ok() || !txn_id.ok() || !type_raw.ok() || !flags.ok() ||
      !reserved.ok() || !page_id.ok() || !payload_len.ok()) {
    return Result<WalRecord>::Err(ErrorCode::kCorruptedData, "truncated WAL record fields");
  }
  if (!IsValidWalRecordType(type_raw.value())) {
    return Result<WalRecord>::Err(ErrorCode::kCorruptedData, "invalid WAL record type");
  }
  if (static_cast<std::size_t>(payload_len.value()) + kWalRecordOverhead != total_len.value()) {
    return Result<WalRecord>::Err(ErrorCode::kCorruptedData, "WAL payload length mismatch");
  }

  std::vector<std::byte> payload(payload_len.value());
  if (payload_len.value() > 0U) {
    if (const Status s = rr.ReadRawBytes(payload); !s.ok()) return s.error();
  }
  const auto stored_crc = rr.ReadU32();
  if (!stored_crc.ok()) return stored_crc.error();

  const std::uint32_t computed_crc = Crc32c(rec_span.first(total_len.value() - 4U));
  if (computed_crc != stored_crc.value()) {
    return Result<WalRecord>::Err(ErrorCode::kChecksumMismatch, "WAL record checksum mismatch");
  }

  WalRecord rec;
  rec.lsn = Lsn(lsn.value());
  rec.prev_lsn = Lsn(prev_lsn.value());
  rec.txn_id = TxnId(txn_id.value());
  rec.type = static_cast<WalRecordType>(type_raw.value());
  rec.flags = flags.value();
  rec.page_id = PageId(page_id.value());
  rec.payload = std::move(payload);
  return rec;
}

// WalWriter
Result<WalWriter> WalWriter::Create(const std::filesystem::path& path,
                                    std::uint64_t db_identity,
                                    bool truncate) {
  auto fh = FileHandle::Create(path, truncate);
  if (!fh.ok()) return fh.error();
  WalHeader hdr;
  hdr.magic = kWalMagic;
  hdr.format_version = kWalFormatVersion;
  hdr.reserved = 0;
  hdr.db_identity = db_identity;
  hdr.checkpoint_lsn = Lsn(0);

  const auto bytes = EncodeWalHeader(hdr);
  if (const Status s = fh.value().WriteExact(FileOffset(0), bytes); !s.ok()) {
    return s.error();
  }
  if (const Status s = fh.value().Sync(); !s.ok()) {
    return s.error();
  }
  return WalWriter(path, std::move(fh.value()), hdr, kWalHeaderSize);
}

Result<WalWriter> WalWriter::Open(const std::filesystem::path& path,
                                  std::uint64_t append_offset,
                                  WalHeader header) {
  auto fh = FileHandle::Open(path, false);
  if (!fh.ok()) return fh.error();
  return WalWriter(path, std::move(fh.value()), header, append_offset);
}

Status WalWriter::Append(const WalRecord& rec) {
  auto encoded = EncodeWalRecord(rec);
  if (!encoded.ok()) return Status(encoded.error());
  if (const Status s = file_.WriteExact(FileOffset(write_offset_), encoded.value()); !s.ok()) {
    return s;
  }
  write_offset_ += encoded.value().size();
  return Status::Ok();
}

Status WalWriter::UpdateHeader(const WalHeader& hdr) {
  const auto bytes = EncodeWalHeader(hdr);
  if (const Status s = file_.WriteExact(FileOffset(0), bytes); !s.ok()) {
    return s;
  }
  header_ = hdr;
  return Status::Ok();
}

Status WalWriter::Sync() { return file_.Sync(); }

Status WalWriter::TruncateTo(std::uint64_t new_size) {
  if (const Status s = file_.Truncate(new_size); !s.ok()) return s;
  write_offset_ = new_size;
  return Status::Ok();
}

Status WalWriter::Close() { return file_.Close(); }

// WalReader
Result<WalScanResult> WalReader::ScanFile(const std::filesystem::path& path,
                                          std::uint64_t expected_db_identity,
                                          bool validate_db_identity,
                                          bool allow_incomplete_tail) {
  auto fh = FileHandle::Open(path, true);
  if (!fh.ok()) return fh.error();

  const auto size_res = fh.value().Size();
  if (!size_res.ok()) return size_res.error();
  const std::uint64_t file_size = size_res.value();
  if (file_size < kWalHeaderSize) {
    return Result<WalScanResult>::Err(ErrorCode::kCorruptedData, "WAL file smaller than header");
  }

  std::vector<std::byte> hdr_buf(kWalHeaderSize);
  if (const Status s = fh.value().ReadExact(FileOffset(0), hdr_buf); !s.ok()) {
    return s.error();
  }
  auto hdr_res = DecodeWalHeader(hdr_buf);
  if (!hdr_res.ok()) return hdr_res.error();
  if (validate_db_identity && hdr_res.value().db_identity != expected_db_identity) {
    return Result<WalScanResult>::Err(ErrorCode::kCorruptedData,
                                      "WAL db_identity does not match database");
  }

  WalScanResult result;
  result.header = hdr_res.value();
  result.valid_end_offset = kWalHeaderSize;

  std::uint64_t offset = kWalHeaderSize;
  Lsn prev_seen_lsn(0);

  while (offset < file_size) {
    const std::uint64_t remaining = file_size - offset;
    if (remaining < kWalRecordOverhead) {
      if (allow_incomplete_tail) {
        result.had_incomplete_tail = true;
        break;
      }
      return Result<WalScanResult>::Err(ErrorCode::kCorruptedData, "truncated WAL record header");
    }

    std::vector<std::byte> len_buf(4U);
    if (const Status s = fh.value().ReadExact(FileOffset(offset), len_buf); !s.ok()) {
      return s.error();
    }
    BinaryReader lr(len_buf);
    const std::uint32_t rec_len = lr.ReadU32().value();
    if (rec_len < kWalRecordOverhead || rec_len > kMaxWalRecordBytes) {
      return Result<WalScanResult>::Err(ErrorCode::kCorruptedData, "invalid WAL record length");
    }
    if (remaining < rec_len) {
      if (allow_incomplete_tail) {
        result.had_incomplete_tail = true;
        break;
      }
      return Result<WalScanResult>::Err(ErrorCode::kCorruptedData, "truncated WAL record body");
    }

    std::vector<std::byte> rec_buf(rec_len);
    if (const Status s = fh.value().ReadExact(FileOffset(offset), rec_buf); !s.ok()) {
      return s.error();
    }
    auto rec_res = DecodeWalRecord(rec_buf);
    if (!rec_res.ok()) {
      // If checksum failed at the very tail, it may be a torn write at EOF;
      // if there are bytes after offset + rec_len, it is mid-log corruption.
      if (allow_incomplete_tail && offset + rec_len == file_size &&
          rec_res.error().code() == ErrorCode::kChecksumMismatch) {
        result.had_incomplete_tail = true;
        break;
      }
      return rec_res.error();
    }
    if (rec_res.value().lsn <= prev_seen_lsn) {
      return Result<WalScanResult>::Err(ErrorCode::kCorruptedData,
                                        "non-monotonic LSN in WAL");
    }
    prev_seen_lsn = rec_res.value().lsn;
    result.records.push_back(std::move(rec_res.value()));
    offset += rec_len;
    result.valid_end_offset = offset;
  }

  return result;
}

// WalManager
Result<std::unique_ptr<WalManager>> WalManager::Create(const std::filesystem::path& wal_path,
                                                     std::uint64_t db_identity,
                                                     bool truncate) {
  auto writer = WalWriter::Create(wal_path, db_identity, truncate);
  if (!writer.ok()) return writer.error();
  const WalHeader hdr = writer.value().Header();
  return std::unique_ptr<WalManager>(
      new WalManager(std::move(writer.value()), hdr, Lsn(1), Lsn(0)));
}

Result<std::unique_ptr<WalManager>> WalManager::Open(const std::filesystem::path& wal_path,
                                                   std::uint64_t expected_db_identity) {
  auto scan = WalReader::ScanFile(wal_path, expected_db_identity, true, true);
  if (!scan.ok()) return scan.error();

  auto writer =
      WalWriter::Open(wal_path, scan.value().valid_end_offset, scan.value().header);
  if (!writer.ok()) return writer.error();
  if (scan.value().had_incomplete_tail) {
    if (const Status ts = writer.value().TruncateTo(scan.value().valid_end_offset); !ts.ok()) {
      return ts.error();
    }
    if (const Status ss = writer.value().Sync(); !ss.ok()) {
      return ss.error();
    }
  }

  const Lsn max_lsn =
      scan.value().records.empty()
          ? scan.value().header.checkpoint_lsn
          : Lsn(std::max(scan.value().header.checkpoint_lsn.value(),
                         scan.value().records.back().lsn.value()));
  return std::unique_ptr<WalManager>(
      new WalManager(std::move(writer.value()), scan.value().header, Lsn(max_lsn.value() + 1), max_lsn));
}

Result<Lsn> WalManager::AppendRecord(WalRecord rec) {
  std::lock_guard<std::mutex> lk(mutex_);
  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  const Lsn lsn(raw_lsn);
  rec.lsn = lsn;
  if (const Status s = writer_.Append(rec); !s.ok()) {
    return s.error();
  }
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  return lsn;
}

Status WalManager::FlushTo(Lsn target_lsn) {
  if (target_lsn.value() <= durable_lsn_.load(std::memory_order_acquire)) {
    return Status::Ok();
  }
  return Sync();
}

Status WalManager::Sync() {
  std::lock_guard<std::mutex> lk(mutex_);
  if (const Status s = writer_.Sync(); !s.ok()) {
    return s;
  }
  durable_lsn_.store(flushed_lsn_.load(std::memory_order_acquire), std::memory_order_release);
  return Status::Ok();
}

Status WalManager::SetCheckpointLsn(Lsn checkpoint_lsn) {
  std::lock_guard<std::mutex> lk(mutex_);
  header_.checkpoint_lsn = checkpoint_lsn;
  if (const Status s = writer_.UpdateHeader(header_); !s.ok()) {
    return s;
  }
  return writer_.Sync();
}

Status WalManager::ResetForCheckpoint(Lsn new_checkpoint_lsn) {
  std::lock_guard<std::mutex> lk(mutex_);
  header_.checkpoint_lsn = new_checkpoint_lsn;
  if (const Status s = writer_.TruncateTo(kWalHeaderSize); !s.ok()) {
    return s;
  }
  if (const Status s = writer_.UpdateHeader(header_); !s.ok()) {
    return s;
  }
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  return writer_.Sync();
}

Result<Lsn> WalManager::CheckpointAndRotate(std::uint32_t db_num_pages) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (active_txn_id_.load(std::memory_order_acquire) != 0ULL) {
    return Result<Lsn>::Err(ErrorCode::kInvalidArgument,
                            "cannot checkpoint while a WAL transaction is active");
  }
  if (fault_hook_) {
    if (const Status fs = fault_hook_(FaultPoint::kBeforeCheckpointSync); !fs.ok()) {
      return fs.error();
    }
  }

  std::vector<std::byte> payload(4);
  SpanWriter pw(payload);
  if (const Status ps = pw.WriteU32(db_num_pages); !ps.ok()) {
    return ps.error();
  }
  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  WalRecord ckpt_rec{Lsn(raw_lsn),
                     Lsn(0),
                     TxnId(0),
                     WalRecordType::kCheckpoint,
                     0,
                     PageId::Invalid(),
                     std::move(payload)};

  if (const Status s = writer_.Append(ckpt_rec); !s.ok()) {
    return s.error();
  }
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  if (const Status s = writer_.Sync(); !s.ok()) {
    return s.error();
  }
  durable_lsn_.store(raw_lsn, std::memory_order_release);

  if (fault_hook_) {
    if (const Status fs = fault_hook_(FaultPoint::kBeforeCheckpointRotate); !fs.ok()) {
      return fs.error();
    }
  }

  const std::filesystem::path wal_path = writer_.Path();
  std::filesystem::path tmp_path = wal_path;
  tmp_path += ".ckpt_tmp";

  auto tmp_res = WalWriter::Create(tmp_path, header_.db_identity, true);
  if (!tmp_res.ok()) {
    return tmp_res.error();
  }
  WalWriter tmp_writer = std::move(tmp_res.value());
  WalHeader new_hdr = header_;
  new_hdr.checkpoint_lsn = ckpt_rec.lsn;
  if (const Status s = tmp_writer.UpdateHeader(new_hdr); !s.ok()) {
    (void)tmp_writer.Close();
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s.error();
  }
  if (const Status s = tmp_writer.Append(ckpt_rec); !s.ok()) {
    (void)tmp_writer.Close();
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s.error();
  }
  if (const Status s = tmp_writer.Sync(); !s.ok()) {
    (void)tmp_writer.Close();
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s.error();
  }
  const std::uint64_t new_offset = tmp_writer.WriteOffset();
  if (const Status s = tmp_writer.Close(); !s.ok()) {
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s.error();
  }

  const std::uint64_t prev_offset = writer_.WriteOffset();
  if (const Status s = writer_.Close(); !s.ok()) {
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s.error();
  }

  std::error_code ren_ec;
  std::filesystem::rename(tmp_path, wal_path, ren_ec);
  if (ren_ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    if (auto reopen = WalWriter::Open(wal_path, prev_offset, header_); reopen.ok()) {
      writer_ = std::move(reopen.value());
    } else {
      writer_healthy_.store(false, std::memory_order_release);
    }
    return Result<Lsn>::Err(ErrorCode::kIoError,
                            "checkpoint WAL rotation rename failed: " + ren_ec.message());
  }
  if (const Status ds = FileHandle::SyncParentDirectory(wal_path); !ds.ok()) {
    writer_healthy_.store(false, std::memory_order_release);
    return ds.error();
  }

  auto reopen_res = WalWriter::Open(wal_path, new_offset, new_hdr);
  if (!reopen_res.ok()) {
    writer_healthy_.store(false, std::memory_order_release);
    return reopen_res.error();
  }
  writer_ = std::move(reopen_res.value());
  header_ = new_hdr;
  file_size_bytes_.store(new_offset, std::memory_order_release);
  return ckpt_rec.lsn;
}

Status WalManager::ResetViaAtomicReplace(Lsn new_checkpoint_lsn) {
  std::lock_guard<std::mutex> lk(mutex_);
  const std::filesystem::path wal_path = writer_.Path();
  std::filesystem::path tmp_path = wal_path;
  tmp_path += ".reset_tmp";

  auto tmp_res = WalWriter::Create(tmp_path, header_.db_identity, true);
  if (!tmp_res.ok()) {
    return Status(tmp_res.error());
  }
  WalWriter tmp_writer = std::move(tmp_res.value());
  WalHeader new_hdr = header_;
  new_hdr.checkpoint_lsn = new_checkpoint_lsn;
  if (const Status s = tmp_writer.UpdateHeader(new_hdr); !s.ok()) {
    (void)tmp_writer.Close();
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s;
  }
  if (const Status s = tmp_writer.Sync(); !s.ok()) {
    (void)tmp_writer.Close();
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s;
  }
  const std::uint64_t new_offset = tmp_writer.WriteOffset();
  if (const Status s = tmp_writer.Close(); !s.ok()) {
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s;
  }
  const std::uint64_t prev_offset = writer_.WriteOffset();
  if (const Status s = writer_.Close(); !s.ok()) {
    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return s;
  }

  std::error_code ren_ec;
  std::filesystem::rename(tmp_path, wal_path, ren_ec);
  if (ren_ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    if (auto reopen = WalWriter::Open(wal_path, prev_offset, header_); reopen.ok()) {
      writer_ = std::move(reopen.value());
    } else {
      writer_healthy_.store(false, std::memory_order_release);
    }
    return Status::Err(ErrorCode::kIoError,
                       "atomic WAL reset rename failed: " + ren_ec.message());
  }
  if (const Status ds = FileHandle::SyncParentDirectory(wal_path); !ds.ok()) {
    writer_healthy_.store(false, std::memory_order_release);
    return ds;
  }
  auto reopen_res = WalWriter::Open(wal_path, new_offset, new_hdr);
  if (!reopen_res.ok()) {
    writer_healthy_.store(false, std::memory_order_release);
    return Status(reopen_res.error());
  }
  writer_ = std::move(reopen_res.value());
  header_ = new_hdr;
  file_size_bytes_.store(new_offset, std::memory_order_release);
  return Status::Ok();
}

Status WalManager::Close() {
  std::lock_guard<std::mutex> lk(mutex_);
  return writer_.Close();
}

Status WalManager::BeginWalTxn(TxnId txn_id) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (fault_hook_) {
    if (const Status fs = fault_hook_(FaultPoint::kBeforeWalAppend); !fs.ok()) return fs;
  }
  undo_logged_pages_.clear();
  active_txn_id_.store(txn_id.value(), std::memory_order_release);
  active_txn_has_mutations_.store(false, std::memory_order_release);
  active_prev_lsn_ = Lsn(0);

  WalRecord rec{Lsn(0), Lsn(0), txn_id, WalRecordType::kBegin, 0, PageId::Invalid(), {}};
  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  rec.lsn = Lsn(raw_lsn);
  if (const Status s = writer_.Append(rec); !s.ok()) {
    active_txn_id_.store(0ULL, std::memory_order_release);
    return s;
  }
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  active_prev_lsn_ = rec.lsn;
  return Status::Ok();
}

Status WalManager::LogPageUndoIfNeeded(TxnId txn_id,
                                       PageId page_id,
                                       std::span<const std::byte> before_raw) {
  if (!page_id.IsValid()) return Status::Ok();
  std::lock_guard<std::mutex> lk(mutex_);
  if (!undo_logged_pages_.insert(page_id.value()).second) {
    return Status::Ok();
  }
  WalRecord rec;
  rec.prev_lsn = active_prev_lsn_;
  rec.txn_id = txn_id;
  rec.type = WalRecordType::kPageUndo;
  rec.page_id = page_id;
  rec.payload.assign(before_raw.begin(), before_raw.end());

  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  rec.lsn = Lsn(raw_lsn);
  if (const Status s = writer_.Append(rec); !s.ok()) return s;
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  active_txn_has_mutations_.store(true, std::memory_order_release);
  active_prev_lsn_ = rec.lsn;
  return Status::Ok();
}

Result<Lsn> WalManager::LogPageRedo(TxnId txn_id,
                                    PageId page_id,
                                    std::span<const std::byte> after_raw) {
  std::lock_guard<std::mutex> lk(mutex_);
  WalRecord rec;
  rec.prev_lsn = active_prev_lsn_;
  rec.txn_id = txn_id;
  rec.type = WalRecordType::kPageRedo;
  rec.page_id = page_id;
  rec.payload.assign(after_raw.begin(), after_raw.end());

  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  rec.lsn = Lsn(raw_lsn);
  if (const Status s = writer_.Append(rec); !s.ok()) return s.error();
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  active_txn_has_mutations_.store(true, std::memory_order_release);
  active_prev_lsn_ = rec.lsn;
  return rec.lsn;
}

Result<Lsn> WalManager::LogFileAlloc(TxnId txn_id,
                                     std::uint32_t old_num_pages,
                                     std::uint32_t new_num_pages) {
  std::lock_guard<std::mutex> lk(mutex_);
  std::vector<std::byte> payload(8U);
  SpanWriter w(payload);
  (void)w.WriteU32(old_num_pages);
  (void)w.WriteU32(new_num_pages);

  WalRecord rec;
  rec.prev_lsn = active_prev_lsn_;
  rec.txn_id = txn_id;
  rec.type = WalRecordType::kFileAlloc;
  rec.page_id = PageId::Invalid();
  rec.payload = std::move(payload);

  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  rec.lsn = Lsn(raw_lsn);
  if (const Status s = writer_.Append(rec); !s.ok()) return s.error();
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  active_txn_has_mutations_.store(true, std::memory_order_release);
  active_prev_lsn_ = rec.lsn;
  return rec.lsn;
}

Status WalManager::CommitWalTxn(TxnId txn_id) {
  std::lock_guard<std::mutex> lk(mutex_);
  if (fault_hook_) {
    if (const Status fs = fault_hook_(FaultPoint::kBeforeCommitAppend); !fs.ok()) return fs;
  }
  WalRecord rec{Lsn(0), active_prev_lsn_, txn_id, WalRecordType::kCommit, 0, PageId::Invalid(), {}};
  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  rec.lsn = Lsn(raw_lsn);
  if (const Status s = writer_.Append(rec); !s.ok()) return s;
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  active_prev_lsn_ = rec.lsn;

  if (fault_hook_) {
    if (const Status fs = fault_hook_(FaultPoint::kAfterCommitAppendBeforeSync); !fs.ok()) return fs;
    if (const Status fs = fault_hook_(FaultPoint::kDuringWalSync); !fs.ok()) return fs;
  }
  if (const Status ss = writer_.Sync(); !ss.ok()) return ss;
  durable_lsn_.store(raw_lsn, std::memory_order_release);
  active_txn_id_.store(0ULL, std::memory_order_release);
  active_txn_has_mutations_.store(false, std::memory_order_release);
  undo_logged_pages_.clear();

  if (fault_hook_) {
    if (const Status fs = fault_hook_(FaultPoint::kAfterWalSyncBeforeData); !fs.ok()) return fs;
  }
  return Status::Ok();
}

Status WalManager::AbortWalTxn(TxnId txn_id) {
  std::lock_guard<std::mutex> lk(mutex_);
  WalRecord rec{Lsn(0), active_prev_lsn_, txn_id, WalRecordType::kAbort, 0, PageId::Invalid(), {}};
  const std::uint64_t raw_lsn = next_lsn_.fetch_add(1, std::memory_order_acq_rel);
  rec.lsn = Lsn(raw_lsn);
  if (const Status s = writer_.Append(rec); !s.ok()) return s;
  file_size_bytes_.store(writer_.WriteOffset(), std::memory_order_release);
  flushed_lsn_.store(raw_lsn, std::memory_order_release);
  if (const Status ss = writer_.Sync(); !ss.ok()) return ss;
  durable_lsn_.store(raw_lsn, std::memory_order_release);
  active_txn_id_.store(0ULL, std::memory_order_release);
  active_txn_has_mutations_.store(false, std::memory_order_release);
  undo_logged_pages_.clear();
  return Status::Ok();
}

}  // namespace reltran
