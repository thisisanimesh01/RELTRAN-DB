#include "reltran/serialization.hpp"

#include "reltran/checked_math.hpp"
#include "reltran/checksum.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace reltran {

namespace {

template <typename T>
constexpr void AppendLittleEndian(std::vector<std::byte>& out, T value) {
  using U = std::make_unsigned_t<T>;
  const U uval = static_cast<U>(value);
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    out.push_back(static_cast<std::byte>((uval >> (i * 8U)) & 0xFFU));
  }
}

template <typename T>
constexpr void WriteLittleEndianToSpan(std::span<std::byte> dst, T value) noexcept {
  using U = std::make_unsigned_t<T>;
  const U uval = static_cast<U>(value);
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    dst[i] = static_cast<std::byte>((uval >> (i * 8U)) & 0xFFU);
  }
}

template <typename T>
constexpr T ReadLittleEndianFromSpan(std::span<const std::byte> src) noexcept {
  using U = std::make_unsigned_t<T>;
  U uval = 0;
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    uval = static_cast<U>(uval | (static_cast<U>(static_cast<std::uint8_t>(src[i])) << (i * 8U)));
  }
  return static_cast<T>(uval);
}

}  // namespace

// BinaryWriter

void BinaryWriter::WriteU8(std::uint8_t value) { AppendLittleEndian(buffer_, value); }
void BinaryWriter::WriteU16(std::uint16_t value) { AppendLittleEndian(buffer_, value); }
void BinaryWriter::WriteU32(std::uint32_t value) { AppendLittleEndian(buffer_, value); }
void BinaryWriter::WriteU64(std::uint64_t value) { AppendLittleEndian(buffer_, value); }

void BinaryWriter::WriteI8(std::int8_t value) { AppendLittleEndian(buffer_, value); }
void BinaryWriter::WriteI16(std::int16_t value) { AppendLittleEndian(buffer_, value); }
void BinaryWriter::WriteI32(std::int32_t value) { AppendLittleEndian(buffer_, value); }
void BinaryWriter::WriteI64(std::int64_t value) { AppendLittleEndian(buffer_, value); }

void BinaryWriter::WriteRawBytes(std::span<const std::byte> bytes) {
  buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
}

Status BinaryWriter::WriteBytes(std::span<const std::byte> bytes) {
  const auto len = CheckedCast<std::uint32_t>(bytes.size());
  if (!len.ok()) {
    return Status(len.error());
  }
  WriteU32(len.value());
  WriteRawBytes(bytes);
  return Status::Ok();
}

Status BinaryWriter::WriteString(std::string_view text) {
  const auto len = CheckedCast<std::uint32_t>(text.size());
  if (!len.ok()) {
    return Status(len.error());
  }
  WriteU32(len.value());
  const auto* ptr = reinterpret_cast<const std::byte*>(text.data());
  WriteRawBytes(std::span<const std::byte>(ptr, text.size()));
  return Status::Ok();
}

// SpanWriter

Status SpanWriter::EnsureSpace(std::size_t needed) const {
  if (needed > Remaining()) {
    return Status::Err(ErrorCode::kBufferTooSmall, "destination buffer too small for write");
  }
  return Status::Ok();
}

Status SpanWriter::WriteU8(std::uint8_t value) {
  if (const Status s = EnsureSpace(1); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 1), value);
  pos_ += 1;
  return Status::Ok();
}

Status SpanWriter::WriteU16(std::uint16_t value) {
  if (const Status s = EnsureSpace(2); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 2), value);
  pos_ += 2;
  return Status::Ok();
}

Status SpanWriter::WriteU32(std::uint32_t value) {
  if (const Status s = EnsureSpace(4); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 4), value);
  pos_ += 4;
  return Status::Ok();
}

Status SpanWriter::WriteU64(std::uint64_t value) {
  if (const Status s = EnsureSpace(8); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 8), value);
  pos_ += 8;
  return Status::Ok();
}

Status SpanWriter::WriteI8(std::int8_t value) {
  if (const Status s = EnsureSpace(1); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 1), value);
  pos_ += 1;
  return Status::Ok();
}

Status SpanWriter::WriteI16(std::int16_t value) {
  if (const Status s = EnsureSpace(2); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 2), value);
  pos_ += 2;
  return Status::Ok();
}

Status SpanWriter::WriteI32(std::int32_t value) {
  if (const Status s = EnsureSpace(4); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 4), value);
  pos_ += 4;
  return Status::Ok();
}

Status SpanWriter::WriteI64(std::int64_t value) {
  if (const Status s = EnsureSpace(8); !s.ok()) return s;
  WriteLittleEndianToSpan(target_.subspan(pos_, 8), value);
  pos_ += 8;
  return Status::Ok();
}

Status SpanWriter::WriteRawBytes(std::span<const std::byte> bytes) {
  if (const Status s = EnsureSpace(bytes.size()); !s.ok()) return s;
  if (!bytes.empty()) {
    std::copy(bytes.begin(), bytes.end(), target_.begin() + static_cast<std::ptrdiff_t>(pos_));
    pos_ += bytes.size();
  }
  return Status::Ok();
}

Status SpanWriter::WriteBytes(std::span<const std::byte> bytes) {
  const auto len = CheckedCast<std::uint32_t>(bytes.size());
  if (!len.ok()) return Status(len.error());
  const auto total = CheckedAdd<std::size_t>(4U, bytes.size());
  if (!total.ok()) return Status(total.error());
  if (const Status s = EnsureSpace(total.value()); !s.ok()) return s;
  if (const Status s = WriteU32(len.value()); !s.ok()) return s;
  return WriteRawBytes(bytes);
}

Status SpanWriter::WriteString(std::string_view text) {
  const auto* ptr = reinterpret_cast<const std::byte*>(text.data());
  return WriteBytes(std::span<const std::byte>(ptr, text.size()));
}

// BinaryReader

Status BinaryReader::EnsureAvailable(std::size_t needed) const {
  if (needed > Remaining()) {
    return Status::Err(ErrorCode::kBufferTooSmall, "truncated input during binary read");
  }
  return Status::Ok();
}

Result<std::uint8_t> BinaryReader::ReadU8() {
  if (const Status s = EnsureAvailable(1); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::uint8_t>(source_.subspan(pos_, 1));
  pos_ += 1;
  return val;
}

Result<std::uint16_t> BinaryReader::ReadU16() {
  if (const Status s = EnsureAvailable(2); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::uint16_t>(source_.subspan(pos_, 2));
  pos_ += 2;
  return val;
}

Result<std::uint32_t> BinaryReader::ReadU32() {
  if (const Status s = EnsureAvailable(4); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::uint32_t>(source_.subspan(pos_, 4));
  pos_ += 4;
  return val;
}

Result<std::uint64_t> BinaryReader::ReadU64() {
  if (const Status s = EnsureAvailable(8); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::uint64_t>(source_.subspan(pos_, 8));
  pos_ += 8;
  return val;
}

Result<std::int8_t> BinaryReader::ReadI8() {
  if (const Status s = EnsureAvailable(1); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::int8_t>(source_.subspan(pos_, 1));
  pos_ += 1;
  return val;
}

Result<std::int16_t> BinaryReader::ReadI16() {
  if (const Status s = EnsureAvailable(2); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::int16_t>(source_.subspan(pos_, 2));
  pos_ += 2;
  return val;
}

Result<std::int32_t> BinaryReader::ReadI32() {
  if (const Status s = EnsureAvailable(4); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::int32_t>(source_.subspan(pos_, 4));
  pos_ += 4;
  return val;
}

Result<std::int64_t> BinaryReader::ReadI64() {
  if (const Status s = EnsureAvailable(8); !s.ok()) return s.error();
  const auto val = ReadLittleEndianFromSpan<std::int64_t>(source_.subspan(pos_, 8));
  pos_ += 8;
  return val;
}

Status BinaryReader::ReadRawBytes(std::span<std::byte> out) {
  if (const Status s = EnsureAvailable(out.size()); !s.ok()) return s;
  if (!out.empty()) {
    const auto slice = source_.subspan(pos_, out.size());
    std::copy(slice.begin(), slice.end(), out.begin());
    pos_ += out.size();
  }
  return Status::Ok();
}

Result<std::vector<std::byte>> BinaryReader::ReadBytes(std::uint32_t max_len) {
  const auto len = ReadU32();
  if (!len.ok()) return len.error();
  if (len.value() > max_len) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kOutOfRange,
                                               "encoded byte buffer length exceeds limit");
  }
  if (const Status s = EnsureAvailable(len.value()); !s.ok()) return s.error();
  std::vector<std::byte> out(len.value());
  if (const Status s = ReadRawBytes(out); !s.ok()) return s.error();
  return out;
}

Result<std::string> BinaryReader::ReadString(std::uint32_t max_len) {
  const auto len = ReadU32();
  if (!len.ok()) return len.error();
  if (len.value() > max_len) {
    return Result<std::string>::Err(ErrorCode::kOutOfRange,
                                    "encoded string length exceeds limit");
  }
  if (const Status s = EnsureAvailable(len.value()); !s.ok()) return s.error();
  std::string out(len.value(), '\0');
  if (len.value() > 0) {
    auto* ptr = reinterpret_cast<std::byte*>(out.data());
    if (const Status s = ReadRawBytes(std::span<std::byte>(ptr, len.value())); !s.ok()) {
      return s.error();
    }
  }
  return out;
}

Status BinaryReader::Skip(std::size_t count) {
  if (const Status s = EnsureAvailable(count); !s.ok()) return s;
  pos_ += count;
  return Status::Ok();
}

// FileMetadata

Status FileMetadata::Encode(SpanWriter& writer) const {
  if (writer.Remaining() < kEncodedSize) {
    return Status::Err(ErrorCode::kBufferTooSmall, "insufficient space for FileMetadata");
  }
  std::array<std::byte, kEncodedSize> buf{};
  SpanWriter local(buf);
  if (const Status s = local.WriteRawBytes(kMagic); !s.ok()) return s;
  if (const Status s = local.WriteU16(major_version); !s.ok()) return s;
  if (const Status s = local.WriteU16(minor_version); !s.ok()) return s;
  if (const Status s = local.WriteU32(flags); !s.ok()) return s;

  const std::uint32_t crc = Crc32c(std::span<const std::byte>(buf.data(), 12));
  if (const Status s = local.WriteU32(crc); !s.ok()) return s;

  return writer.WriteRawBytes(buf);
}

Result<FileMetadata> FileMetadata::Decode(BinaryReader& reader) {
  if (reader.Remaining() < kEncodedSize) {
    return Result<FileMetadata>::Err(ErrorCode::kBufferTooSmall,
                                     "truncated FileMetadata header");
  }
  std::array<std::byte, kEncodedSize> buf{};
  if (const Status s = reader.ReadRawBytes(buf); !s.ok()) return s.error();

  BinaryReader local(buf);
  std::array<std::byte, 4> magic{};
  if (const Status s = local.ReadRawBytes(magic); !s.ok()) return s.error();
  if (magic != kMagic) {
    return Result<FileMetadata>::Err(ErrorCode::kCorruptedData, "invalid file metadata magic");
  }

  const auto major = local.ReadU16();
  if (!major.ok()) return major.error();
  const auto minor = local.ReadU16();
  if (!minor.ok()) return minor.error();
  const auto flags = local.ReadU32();
  if (!flags.ok()) return flags.error();
  const auto stored_crc = local.ReadU32();
  if (!stored_crc.ok()) return stored_crc.error();

  const std::uint32_t computed_crc = Crc32c(std::span<const std::byte>(buf.data(), 12));
  if (stored_crc.value() != computed_crc) {
    return Result<FileMetadata>::Err(ErrorCode::kChecksumMismatch,
                                     "file metadata checksum mismatch");
  }

  if (major.value() != kCurrentMajorVersion) {
    return Result<FileMetadata>::Err(ErrorCode::kUnsupportedVersion,
                                     "unsupported file metadata major version");
  }

  FileMetadata meta;
  meta.major_version = major.value();
  meta.minor_version = minor.value();
  meta.flags = flags.value();
  return meta;
}

}  // namespace reltran
