#include "reltran/checksum.hpp"
#include "reltran/file_io.hpp"
#include "reltran/serialization.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

namespace {

using namespace reltran;

std::filesystem::path MakeTempFilePath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_test_") + stem + "_" + std::to_string(now) + ".bin");
}

struct ScopedTempFile {
  std::filesystem::path path;
  ~ScopedTempFile() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(ChecksumTest, KnownCrc32cVector) {
  // Standard CRC32C ("123456789") == 0xE3069283.
  const std::string input = "123456789";
  const auto span = std::span<const std::byte>(
      reinterpret_cast<const std::byte*>(input.data()), input.size());
  EXPECT_EQ(Crc32c(span), 0xE3069283U);
}

TEST(SerializationTest, RoundTripsIntegersStringsAndBuffers) {
  BinaryWriter writer;
  writer.WriteU8(0xABU);
  writer.WriteU16(0x1234U);
  writer.WriteU32(0xDEADBEEFU);
  writer.WriteU64(0x0123456789ABCDEFULL);
  writer.WriteI8(std::numeric_limits<std::int8_t>::min());
  writer.WriteI16(std::numeric_limits<std::int16_t>::min());
  writer.WriteI32(std::numeric_limits<std::int32_t>::max());
  writer.WriteI64(std::numeric_limits<std::int64_t>::min());
  ASSERT_TRUE(writer.WriteString("RelTran-DB").ok());
  const std::array<std::byte, 3> payload = {std::byte{1}, std::byte{2}, std::byte{3}};
  ASSERT_TRUE(writer.WriteBytes(payload).ok());

  BinaryReader reader(writer.View());
  EXPECT_EQ(reader.ReadU8().value(), 0xABU);
  EXPECT_EQ(reader.ReadU16().value(), 0x1234U);
  EXPECT_EQ(reader.ReadU32().value(), 0xDEADBEEFU);
  EXPECT_EQ(reader.ReadU64().value(), 0x0123456789ABCDEFULL);
  EXPECT_EQ(reader.ReadI8().value(), std::numeric_limits<std::int8_t>::min());
  EXPECT_EQ(reader.ReadI16().value(), std::numeric_limits<std::int16_t>::min());
  EXPECT_EQ(reader.ReadI32().value(), std::numeric_limits<std::int32_t>::max());
  EXPECT_EQ(reader.ReadI64().value(), std::numeric_limits<std::int64_t>::min());
  EXPECT_EQ(reader.ReadString().value(), "RelTran-DB");
  const auto decoded_bytes = reader.ReadBytes();
  ASSERT_TRUE(decoded_bytes.ok());
  ASSERT_EQ(decoded_bytes.value().size(), 3U);
  EXPECT_EQ(decoded_bytes.value()[2], std::byte{3});
  EXPECT_EQ(reader.Remaining(), 0U);
}

TEST(SerializationTest, RejectsTruncatedAndOversizedInputs) {
  std::array<std::byte, 4> small_buf{};
  SpanWriter sw(small_buf);
  ASSERT_TRUE(sw.WriteU32(99999U).ok());
  EXPECT_EQ(sw.WriteU8(1).code(), ErrorCode::kBufferTooSmall);

  BinaryReader truncated(std::span<const std::byte>(small_buf.data(), 2));
  EXPECT_EQ(truncated.ReadU32().code(), ErrorCode::kBufferTooSmall);

  BinaryReader oversized_len(small_buf);
  EXPECT_EQ(oversized_len.ReadString(1024).code(), ErrorCode::kOutOfRange);
}

TEST(SerializationTest, FileMetadataValidation) {
  std::array<std::byte, FileMetadata::kEncodedSize> buf{};
  SpanWriter writer(buf);
  FileMetadata meta;
  meta.flags = 0x42U;
  ASSERT_TRUE(meta.Encode(writer).ok());

  {
    BinaryReader reader(buf);
    const auto decoded = FileMetadata::Decode(reader);
    ASSERT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value(), meta);
  }

  // Corrupt checksum byte.
  auto bad_crc = buf;
  bad_crc[15] ^= std::byte{0xFF};
  {
    BinaryReader reader(bad_crc);
    EXPECT_EQ(FileMetadata::Decode(reader).code(), ErrorCode::kChecksumMismatch);
  }

  // Unsupported major version with recomputed valid CRC.
  auto bad_ver = buf;
  SpanWriter ver_writer(bad_ver);
  FileMetadata future_meta;
  future_meta.major_version = 99;
  ASSERT_TRUE(future_meta.Encode(ver_writer).ok());
  {
    BinaryReader reader(bad_ver);
    EXPECT_EQ(FileMetadata::Decode(reader).code(), ErrorCode::kUnsupportedVersion);
  }
}

TEST(FileIoTest, CreateWriteReadSyncAndErrors) {
  ScopedTempFile tmp{MakeTempFilePath("io")};

  // Opening missing file returns kNotFound.
  EXPECT_EQ(FileHandle::Open(tmp.path).error().code(), ErrorCode::kNotFound);

  // Create, write at offset, sync, close.
  {
    auto create_res = FileHandle::Create(tmp.path);
    ASSERT_TRUE(create_res.ok());
    FileHandle fh = std::move(create_res.value());

    // Creating again without truncate fails with kAlreadyExists.
    EXPECT_EQ(FileHandle::Create(tmp.path, false).error().code(), ErrorCode::kAlreadyExists);

    const std::string msg = "HelloRelTran";
    const auto data = std::span<const std::byte>(
        reinterpret_cast<const std::byte*>(msg.data()), msg.size());
    ASSERT_TRUE(fh.WriteExact(FileOffset(128), data).ok());
    ASSERT_TRUE(fh.Sync().ok());

    const auto sz = fh.Size();
    ASSERT_TRUE(sz.ok());
    EXPECT_EQ(sz.value(), 128U + msg.size());
    ASSERT_TRUE(fh.Close().ok());
  }

  // Reopen read-only and verify contents + reject writes.
  {
    auto open_res = FileHandle::Open(tmp.path, true);
    ASSERT_TRUE(open_res.ok());
    FileHandle fh = std::move(open_res.value());

    std::array<std::byte, 12> out{};
    ASSERT_TRUE(fh.ReadExact(FileOffset(128), out).ok());
    const std::string decoded(reinterpret_cast<const char*>(out.data()), out.size());
    EXPECT_EQ(decoded, "HelloRelTran");

    // Reading past EOF with ReadExact returns kOutOfRange.
    std::array<std::byte, 64> too_much{};
    EXPECT_EQ(fh.ReadExact(FileOffset(128), too_much).code(), ErrorCode::kOutOfRange);

    // Writing to read-only handle fails.
    EXPECT_EQ(fh.WriteExact(FileOffset(0), out).code(), ErrorCode::kInvalidArgument);
  }
}

}  // namespace
