#pragma once

#include "reltran/error.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace reltran {

inline constexpr std::uint32_t kDefaultMaxEncodedLength = 16U * 1024U * 1024U;

/// Growable little-endian binary writer.
class BinaryWriter {
 public:
  BinaryWriter() = default;
  explicit BinaryWriter(std::size_t reserve_bytes) { buffer_.reserve(reserve_bytes); }

  void WriteU8(std::uint8_t value);
  void WriteU16(std::uint16_t value);
  void WriteU32(std::uint32_t value);
  void WriteU64(std::uint64_t value);

  void WriteI8(std::int8_t value);
  void WriteI16(std::int16_t value);
  void WriteI32(std::int32_t value);
  void WriteI64(std::int64_t value);

  void WriteRawBytes(std::span<const std::byte> bytes);
  Status WriteBytes(std::span<const std::byte> bytes);
  Status WriteString(std::string_view text);

  [[nodiscard]] std::span<const std::byte> View() const noexcept { return buffer_; }
  [[nodiscard]] std::vector<std::byte> TakeBuffer() noexcept { return std::move(buffer_); }
  [[nodiscard]] std::size_t Size() const noexcept { return buffer_.size(); }
  void Clear() noexcept { buffer_.clear(); }

 private:
  std::vector<std::byte> buffer_;
};

/// Fixed-capacity bounds-checked little-endian binary writer over a caller-owned span.
class SpanWriter {
 public:
  explicit SpanWriter(std::span<std::byte> target) noexcept : target_(target) {}

  Status WriteU8(std::uint8_t value);
  Status WriteU16(std::uint16_t value);
  Status WriteU32(std::uint32_t value);
  Status WriteU64(std::uint64_t value);

  Status WriteI8(std::int8_t value);
  Status WriteI16(std::int16_t value);
  Status WriteI32(std::int32_t value);
  Status WriteI64(std::int64_t value);

  Status WriteRawBytes(std::span<const std::byte> bytes);
  Status WriteBytes(std::span<const std::byte> bytes);
  Status WriteString(std::string_view text);

  [[nodiscard]] std::size_t Position() const noexcept { return pos_; }
  [[nodiscard]] std::size_t Remaining() const noexcept { return target_.size() - pos_; }

 private:
  Status EnsureSpace(std::size_t needed) const;

  std::span<std::byte> target_;
  std::size_t pos_{0};
};

/// Bounds-checked little-endian binary reader.
class BinaryReader {
 public:
  explicit BinaryReader(std::span<const std::byte> source) noexcept : source_(source) {}

  [[nodiscard]] Result<std::uint8_t> ReadU8();
  [[nodiscard]] Result<std::uint16_t> ReadU16();
  [[nodiscard]] Result<std::uint32_t> ReadU32();
  [[nodiscard]] Result<std::uint64_t> ReadU64();

  [[nodiscard]] Result<std::int8_t> ReadI8();
  [[nodiscard]] Result<std::int16_t> ReadI16();
  [[nodiscard]] Result<std::int32_t> ReadI32();
  [[nodiscard]] Result<std::int64_t> ReadI64();

  Status ReadRawBytes(std::span<std::byte> out);
  [[nodiscard]] Result<std::vector<std::byte>> ReadBytes(
      std::uint32_t max_len = kDefaultMaxEncodedLength);
  [[nodiscard]] Result<std::string> ReadString(std::uint32_t max_len = kDefaultMaxEncodedLength);

  Status Skip(std::size_t count);

  [[nodiscard]] std::size_t Position() const noexcept { return pos_; }
  [[nodiscard]] std::size_t Remaining() const noexcept { return source_.size() - pos_; }

 private:
  Status EnsureAvailable(std::size_t needed) const;

  std::span<const std::byte> source_;
  std::size_t pos_{0};
};

/// Versioned, checksum-protected file metadata envelope.
struct FileMetadata {
  static constexpr std::array<std::byte, 4> kMagic = {
      std::byte{'R'}, std::byte{'T'}, std::byte{'D'}, std::byte{'B'}};
  static constexpr std::uint16_t kCurrentMajorVersion = 1;
  static constexpr std::uint16_t kCurrentMinorVersion = 0;
  static constexpr std::size_t kEncodedSize = 16;

  std::uint16_t major_version{kCurrentMajorVersion};
  std::uint16_t minor_version{kCurrentMinorVersion};
  std::uint32_t flags{0};

  /// Encodes metadata (12-byte payload + 4-byte CRC32C) into target.
  Status Encode(SpanWriter& writer) const;

  /// Decodes and validates magic, version compatibility, and CRC32C checksum.
  [[nodiscard]] static Result<FileMetadata> Decode(BinaryReader& reader);

  bool operator==(const FileMetadata& other) const = default;
};

}  // namespace reltran
