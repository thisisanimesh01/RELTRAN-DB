#include "reltran/disk_manager.hpp"
#include "reltran/file_io.hpp"
#include "reltran/page.hpp"
#include "reltran/serialization.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace reltran;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_db_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(PageTest, FinalizeAndValidateRoundTrip) {
  Page page(kDefaultPageSize);
  page.Reset(PageId(7), PageType::kHeap);
  page.SetLsn(Lsn(42));
  page.SetFlags(0x03U);
  page.SetFreeSpaceOffset(128);

  const std::string text = "RelTranPagePayload";
  std::memcpy(page.Payload().data(), text.data(), text.size());

  ASSERT_TRUE(page.FinalizeHeader().ok());
  ASSERT_TRUE(page.ValidateAndLoadHeader(PageId(7)).ok());
  EXPECT_EQ(page.Id(), PageId(7));
  EXPECT_EQ(page.PageLsn(), Lsn(42));
  EXPECT_EQ(page.Type(), PageType::kHeap);
  EXPECT_EQ(page.Flags(), 0x03U);
  EXPECT_EQ(page.FreeSpaceOffset(), 128U);

  // Wrong expected PageId is rejected.
  EXPECT_EQ(page.ValidateAndLoadHeader(PageId(8)).code(), ErrorCode::kCorruptedData);

  // Corrupted payload byte triggers checksum mismatch.
  page.Payload()[10] ^= std::byte{0x01};
  EXPECT_EQ(page.ValidateAndLoadHeader(PageId(7)).code(), ErrorCode::kChecksumMismatch);
}

TEST(DiskManagerTest, AllocateReadWriteMultiplePagesAndReopen) {
  ScopedTempDb db{MakeTempDbPath("multi")};

  {
    auto dm_res = DiskManager::Create(db.path, kDefaultPageSize);
    ASSERT_TRUE(dm_res.ok());
    DiskManager dm = std::move(dm_res.value());
    EXPECT_EQ(dm.PageSize(), kDefaultPageSize);
    EXPECT_EQ(dm.NumPages(), 0U);

    const auto p0 = dm.AllocatePage();
    const auto p1 = dm.AllocatePage();
    const auto p2 = dm.AllocatePage();
    ASSERT_TRUE(p0.ok() && p1.ok() && p2.ok());
    EXPECT_EQ(p0.value(), PageId(0));
    EXPECT_EQ(p1.value(), PageId(1));
    EXPECT_EQ(p2.value(), PageId(2));
    EXPECT_EQ(dm.NumPages(), 3U);

    Page page0(kDefaultPageSize);
    page0.Reset(p0.value(), PageType::kRaw);
    SpanWriter w0(page0.Payload());
    ASSERT_TRUE(w0.WriteString("PageZeroData").ok());
    ASSERT_TRUE(dm.WritePage(page0).ok());

    Page page2(kDefaultPageSize);
    page2.Reset(p2.value(), PageType::kHeap);
    SpanWriter w2(page2.Payload());
    ASSERT_TRUE(w2.WriteU64(0xCAFEBABE12345678ULL).ok());
    ASSERT_TRUE(dm.WritePage(page2).ok());

    ASSERT_TRUE(dm.Sync().ok());
    ASSERT_TRUE(dm.Close().ok());
  }

  {
    auto dm_res = DiskManager::Open(db.path);
    ASSERT_TRUE(dm_res.ok());
    DiskManager dm = std::move(dm_res.value());
    EXPECT_EQ(dm.PageSize(), kDefaultPageSize);
    EXPECT_EQ(dm.NumPages(), 3U);

    Page page0(kDefaultPageSize);
    ASSERT_TRUE(dm.ReadPage(PageId(0), page0).ok());
    BinaryReader r0(page0.Payload());
    EXPECT_EQ(r0.ReadString().value(), "PageZeroData");

    Page page1(kDefaultPageSize);
    ASSERT_TRUE(dm.ReadPage(PageId(1), page1).ok());
    EXPECT_EQ(page1.Id(), PageId(1));
    EXPECT_EQ(page1.Type(), PageType::kRaw);

    Page page2(kDefaultPageSize);
    ASSERT_TRUE(dm.ReadPage(PageId(2), page2).ok());
    EXPECT_EQ(page2.Type(), PageType::kHeap);
    BinaryReader r2(page2.Payload());
    EXPECT_EQ(r2.ReadU64().value(), 0xCAFEBABE12345678ULL);
  }
}

TEST(DiskManagerTest, PersistsAcrossCompleteProcessRestart) {
  ScopedTempDb db{MakeTempDbPath("restart")};

  const pid_t pid = ::fork();
  ASSERT_NE(pid, -1);
  if (pid == 0) {
    // Child process: create DB, allocate 2 pages, write distinct data, sync, and exit.
    auto dm_res = DiskManager::Create(db.path, kDefaultPageSize);
    if (!dm_res.ok()) _exit(1);
    DiskManager dm = std::move(dm_res.value());

    const auto p0 = dm.AllocatePage();
    const auto p1 = dm.AllocatePage();
    if (!p0.ok() || !p1.ok()) _exit(2);

    Page page0(kDefaultPageSize);
    page0.Reset(p0.value(), PageType::kRaw);
    SpanWriter w0(page0.Payload());
    if (!w0.WriteString("CrossProcessPage0").ok()) _exit(3);
    if (!dm.WritePage(page0).ok()) _exit(4);

    Page page1(kDefaultPageSize);
    page1.Reset(p1.value(), PageType::kRaw);
    SpanWriter w1(page1.Payload());
    if (!w1.WriteU32(987654321U).ok()) _exit(5);
    if (!dm.WritePage(page1).ok()) _exit(6);

    if (!dm.Sync().ok()) _exit(7);
    if (!dm.Close().ok()) _exit(8);
    _exit(0);
  }

  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 0);

  // Parent process: reopen DB after child exited and verify contents.
  auto dm_res = DiskManager::Open(db.path);
  ASSERT_TRUE(dm_res.ok());
  DiskManager dm = std::move(dm_res.value());
  ASSERT_EQ(dm.NumPages(), 2U);

  Page page0(kDefaultPageSize);
  ASSERT_TRUE(dm.ReadPage(PageId(0), page0).ok());
  EXPECT_EQ(BinaryReader(page0.Payload()).ReadString().value(), "CrossProcessPage0");

  Page page1(kDefaultPageSize);
  ASSERT_TRUE(dm.ReadPage(PageId(1), page1).ok());
  EXPECT_EQ(BinaryReader(page1.Payload()).ReadU32().value(), 987654321U);
}

TEST(DiskManagerTest, RejectsInvalidOperationsAndCorruptedFiles) {
  ScopedTempDb db{MakeTempDbPath("corrupt")};

  // Invalid page_size rejected.
  EXPECT_EQ(DiskManager::Create(db.path, 1000).error().code(), ErrorCode::kInvalidArgument);

  {
    auto dm_res = DiskManager::Create(db.path, kDefaultPageSize);
    ASSERT_TRUE(dm_res.ok());
    DiskManager dm = std::move(dm_res.value());
    const auto p0 = dm.AllocatePage();
    ASSERT_TRUE(p0.ok());

    Page out(kDefaultPageSize);
    EXPECT_EQ(dm.ReadPage(PageId(1), out).code(), ErrorCode::kOutOfRange);
    EXPECT_EQ(dm.ReadPage(PageId::Invalid(), out).code(), ErrorCode::kOutOfRange);

    Page wrong_size(1024);
    EXPECT_EQ(dm.ReadPage(PageId(0), wrong_size).code(), ErrorCode::kInvalidArgument);
    ASSERT_TRUE(dm.Sync().ok());
    ASSERT_TRUE(dm.Close().ok());
  }

  // Corrupt a byte inside page 0 payload on disk.
  {
    auto fh = FileHandle::Open(db.path, false);
    ASSERT_TRUE(fh.ok());
    std::array<std::byte, 1> byte_buf{};
    ASSERT_TRUE(fh.value().ReadExact(FileOffset(kDefaultPageSize + 100), byte_buf).ok());
    byte_buf[0] ^= std::byte{0xAA};
    ASSERT_TRUE(fh.value().WriteExact(FileOffset(kDefaultPageSize + 100), byte_buf).ok());
    ASSERT_TRUE(fh.value().Sync().ok());
  }
  {
    auto dm_res = DiskManager::Open(db.path);
    ASSERT_TRUE(dm_res.ok());
    Page out(kDefaultPageSize);
    EXPECT_EQ(dm_res.value().ReadPage(PageId(0), out).code(), ErrorCode::kChecksumMismatch);
  }

  // Truncate the database file mid-page -> Open rejects truncated file.
  {
    auto fh = FileHandle::Open(db.path, false);
    ASSERT_TRUE(fh.ok());
    ASSERT_TRUE(fh.value().Truncate(kDefaultPageSize + 512).ok());
  }
  EXPECT_EQ(DiskManager::Open(db.path).error().code(), ErrorCode::kCorruptedData);

  // Corrupt header checksum -> Open rejects header.
  {
    auto fh = FileHandle::Open(db.path, false);
    ASSERT_TRUE(fh.ok());
    std::array<std::byte, 1> byte_buf{std::byte{0xFF}};
    ASSERT_TRUE(fh.value().WriteExact(FileOffset(24), byte_buf).ok());
  }
  EXPECT_EQ(DiskManager::Open(db.path).error().code(), ErrorCode::kChecksumMismatch);

  // Opening a directory fails cleanly.
  EXPECT_FALSE(DiskManager::Open(std::filesystem::temp_directory_path()).ok());
}

TEST(PageTest, RejectsInvalidPageTypeEvenWithValidChecksum) {
  Page page(kDefaultPageSize);
  page.Reset(PageId(1), static_cast<PageType>(250));
  ASSERT_TRUE(page.FinalizeHeader().ok());
  EXPECT_EQ(page.ValidateAndLoadHeader(PageId(1)).code(), ErrorCode::kCorruptedData);
}

}  // namespace
