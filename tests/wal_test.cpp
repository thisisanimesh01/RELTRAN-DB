#include "reltran/file_io.hpp"
#include "reltran/wal.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace reltran {
namespace {

class TempDir {
 public:
  explicit TempDir(const std::string& name)
      : path_(std::filesystem::temp_directory_path() / ("reltran_" + name)) {
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }
  ~TempDir() { std::filesystem::remove_all(path_); }
  [[nodiscard]] std::filesystem::path WalPath() const { return path_ / "test.wal"; }

 private:
  std::filesystem::path path_;
};

TEST(WalTest, AppendSyncReopenAndScanRoundTrip) {
  TempDir dir("p5_m1_roundtrip");
  constexpr std::uint64_t kDbId = 0x123456789ABCDEF0ULL;

  {
    auto wm_res = WalManager::Create(dir.WalPath(), kDbId);
    ASSERT_TRUE(wm_res.ok());
    auto& wm = *wm_res.value();

    WalRecord r1{Lsn(0), Lsn(0), TxnId(1), WalRecordType::kBegin, 0, PageId::Invalid(), {}};
    auto l1 = wm.AppendRecord(r1);
    ASSERT_TRUE(l1.ok());
    EXPECT_EQ(l1.value(), Lsn(1));

    std::vector<std::byte> payload{std::byte{10}, std::byte{20}, std::byte{30}};
    WalRecord r2{Lsn(0), l1.value(), TxnId(1), WalRecordType::kPageRedo, 0, PageId(3), payload};
    auto l2 = wm.AppendRecord(r2);
    ASSERT_TRUE(l2.ok());
    EXPECT_EQ(l2.value(), Lsn(2));

    WalRecord r3{Lsn(0), l2.value(), TxnId(1), WalRecordType::kCommit, 0, PageId::Invalid(), {}};
    auto l3 = wm.AppendRecord(r3);
    ASSERT_TRUE(l3.ok());
    EXPECT_EQ(l3.value(), Lsn(3));

    ASSERT_TRUE(wm.Sync().ok());
    EXPECT_EQ(wm.DurableLsn(), Lsn(3));
    ASSERT_TRUE(wm.Close().ok());
  }

  auto scan = WalReader::ScanFile(dir.WalPath(), kDbId, true, true);
  ASSERT_TRUE(scan.ok());
  EXPECT_EQ(scan.value().header.db_identity, kDbId);
  EXPECT_FALSE(scan.value().had_incomplete_tail);
  ASSERT_EQ(scan.value().records.size(), 3U);
  EXPECT_EQ(scan.value().records[1].type, WalRecordType::kPageRedo);
  EXPECT_EQ(scan.value().records[1].page_id, PageId(3));
  EXPECT_EQ(scan.value().records[1].payload.size(), 3U);

  auto reopened = WalManager::Open(dir.WalPath(), kDbId);
  ASSERT_TRUE(reopened.ok());
  EXPECT_EQ(reopened.value()->NextLsn(), Lsn(4));
  EXPECT_EQ(reopened.value()->DurableLsn(), Lsn(3));
}

TEST(WalTest, DistinguishesIncompleteTailFromMidLogCorruptionAndWrongDbId) {
  TempDir dir("p5_m1_corrupt");
  constexpr std::uint64_t kDbId = 42ULL;

  {
    auto wm_res = WalManager::Create(dir.WalPath(), kDbId);
    ASSERT_TRUE(wm_res.ok());
    ASSERT_TRUE(
        wm_res.value()
            ->AppendRecord(
                WalRecord{Lsn(0), Lsn(0), TxnId(1), WalRecordType::kBegin, 0, PageId::Invalid(), {}})
            .ok());
    ASSERT_TRUE(
        wm_res.value()
            ->AppendRecord(
                WalRecord{Lsn(0), Lsn(1), TxnId(1), WalRecordType::kCommit, 0, PageId::Invalid(), {}})
            .ok());
    ASSERT_TRUE(wm_res.value()->Sync().ok());
    ASSERT_TRUE(wm_res.value()->Close().ok());
  }

  // Wrong DB identity rejected
  EXPECT_FALSE(WalReader::ScanFile(dir.WalPath(), 999ULL, true, true).ok());

  // Append an incomplete trailing record -> recovered cleanly and truncated on Open
  const std::uint64_t orig_size = FileHandle::Open(dir.WalPath(), true).value().Size().value();
  {
    auto fh = FileHandle::Open(dir.WalPath(), false);
    ASSERT_TRUE(fh.ok());
    std::vector<std::byte> junk(12, std::byte{0x5A});
    ASSERT_TRUE(fh.value().WriteExact(FileOffset(orig_size), junk).ok());
    ASSERT_TRUE(fh.value().Sync().ok());
  }

  auto scan_tail = WalReader::ScanFile(dir.WalPath(), kDbId, true, true);
  ASSERT_TRUE(scan_tail.ok());
  EXPECT_TRUE(scan_tail.value().had_incomplete_tail);
  EXPECT_EQ(scan_tail.value().records.size(), 2U);
  EXPECT_EQ(scan_tail.value().valid_end_offset, orig_size);

  // Open truncates the incomplete tail
  {
    auto wm2 = WalManager::Open(dir.WalPath(), kDbId);
    ASSERT_TRUE(wm2.ok());
    EXPECT_EQ(FileHandle::Open(dir.WalPath(), true).value().Size().value(), orig_size);
  }

  // Corrupt a byte in the middle of record 1 -> rejected even with allow_incomplete_tail=true
  {
    auto fh = FileHandle::Open(dir.WalPath(), false);
    ASSERT_TRUE(fh.ok());
    std::byte bad{0xFF};
    ASSERT_TRUE(fh.value().WriteExact(FileOffset(kWalHeaderSize + 10U), std::span(&bad, 1)).ok());
    ASSERT_TRUE(fh.value().Sync().ok());
  }
  EXPECT_FALSE(WalReader::ScanFile(dir.WalPath(), kDbId, true, true).ok());
}

}  // namespace
}  // namespace reltran
