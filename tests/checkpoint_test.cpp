#include "reltran/database.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/wal.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

namespace reltran::sql {
namespace {

class CheckpointTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_checkpoint_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    db_path_ = dir_ / "test.db";
    wal_path_ = dir_ / "test.db.wal";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
  std::filesystem::path db_path_;
  std::filesystem::path wal_path_;
};

TEST_F(CheckpointTest, EmptyDatabaseCheckpointAndRepeatedCheckpoints) {
  {
    auto db_res = Database::Create(db_path_);
    ASSERT_TRUE(db_res.ok()) << db_res.error().message();
    auto db = std::move(db_res.value());

    ASSERT_TRUE(db->Execute("CHECKPOINT;").ok());
    const Lsn ckpt1 = db->Engine().Wal()->CheckpointLsn();
    EXPECT_GT(ckpt1.value(), 0U);

    ASSERT_TRUE(db->Checkpoint().ok());
    const Lsn ckpt2 = db->Engine().Wal()->CheckpointLsn();
    EXPECT_GT(ckpt2.value(), ckpt1.value());
    ASSERT_TRUE(db->Close().ok());
  }

  auto dm = DiskManager::Open(db_path_);
  ASSERT_TRUE(dm.ok());
  auto scan = WalReader::ScanFile(wal_path_, dm.value().DbIdentity(), true, false);
  ASSERT_TRUE(scan.ok()) << scan.error().message();
  EXPECT_GT(scan.value().header.checkpoint_lsn.value(), 0U);
  ASSERT_EQ(scan.value().records.size(), 1U);
  EXPECT_EQ(scan.value().records[0].type, WalRecordType::kCheckpoint);
}

TEST_F(CheckpointTest, CheckpointRotatesWalAndPreservesCommittedDataAcrossReopen) {
  std::uint64_t pre_ckpt_wal_size = 0;
  {
    auto db_res = Database::Create(db_path_, kDefaultPageSize, 16);
    ASSERT_TRUE(db_res.ok());
    auto db = std::move(db_res.value());
    auto s = db->CreateSession();

    ASSERT_TRUE(s->Execute("CREATE TABLE items (id BIGINT PRIMARY KEY, val VARCHAR(64));").ok());
    for (int i = 1; i <= 25; ++i) {
      ASSERT_TRUE(s->Execute("INSERT INTO items VALUES (" + std::to_string(i) + ", 'item_" +
                             std::to_string(i) + "');")
                      .ok());
    }

    pre_ckpt_wal_size = db->Engine().Wal()->FileSizeBytes();
    EXPECT_GT(pre_ckpt_wal_size, 1024U);

    // Reject CHECKPOINT inside an explicit transaction.
    ASSERT_TRUE(s->Execute("BEGIN;").ok());
    EXPECT_FALSE(s->Execute("CHECKPOINT;").ok());
    ASSERT_TRUE(s->Execute("ROLLBACK;").ok());

    ASSERT_TRUE(s->Execute("CHECKPOINT;").ok());
    const std::uint64_t post_ckpt_wal_size = db->Engine().Wal()->FileSizeBytes();
    EXPECT_LT(post_ckpt_wal_size, pre_ckpt_wal_size);
    EXPECT_FALSE(std::filesystem::exists(wal_path_.string() + ".ckpt_tmp"));
    ASSERT_TRUE(db->Close().ok());
  }

  auto db2_res = Database::Open(db_path_);
  ASSERT_TRUE(db2_res.ok()) << db2_res.error().message();
  auto q = db2_res.value()->Execute("SELECT COUNT(*) FROM items;");
  ASSERT_TRUE(q.ok()) << q.error().message();
  ASSERT_EQ(q.value().rows.size(), 1U);
  EXPECT_EQ(q.value().rows[0][0].AsInt64(), 25);
  ASSERT_TRUE(db2_res.value()->Close().ok());
}

TEST_F(CheckpointTest, InterruptedCheckpointRetainsWalRecords) {
  auto db_res = Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok());
  auto db = std::move(db_res.value());

  ASSERT_TRUE(db->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
  ASSERT_TRUE(db->Execute("INSERT INTO t VALUES (1, 100);").ok());
  const std::uint64_t size_before = db->Engine().Wal()->FileSizeBytes();

  // Fail before rotation: kCheckpoint is synced, but old WAL is retained intact.
  db->Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
    if (fp == WalManager::FaultPoint::kBeforeCheckpointRotate) {
      return Status::Err(ErrorCode::kIoError, "simulated crash before WAL rotation");
    }
    return Status::Ok();
  });

  EXPECT_FALSE(db->Checkpoint().ok());
  db->Engine().Wal()->SetFaultHook(nullptr);
  EXPECT_GT(db->Engine().Wal()->FileSizeBytes(), size_before);

  // Subsequent checkpoint succeeds and rotates cleanly.
  EXPECT_TRUE(db->Checkpoint().ok());
  EXPECT_LT(db->Engine().Wal()->FileSizeBytes(), size_before);
  ASSERT_TRUE(db->Close().ok());
}

TEST_F(CheckpointTest, AutoCheckpointTriggersWhenThresholdExceeded) {
  auto db_res = Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok());
  auto db = std::move(db_res.value());
  db->SetAutoCheckpointThreshold(4096);  // 4 KiB threshold

  ASSERT_TRUE(db->Execute("CREATE TABLE log_t (id BIGINT PRIMARY KEY, data VARCHAR(128));").ok());
  for (int i = 1; i <= 15; ++i) {
    ASSERT_TRUE(db->Execute("INSERT INTO log_t VALUES (" + std::to_string(i) +
                            ", 'payload_data_to_grow_wal');")
                    .ok());
  }

  EXPECT_GT(db->Engine().Wal()->CheckpointLsn().value(), 0U);
  ASSERT_TRUE(db->Close().ok());
}

}  // namespace
}  // namespace reltran::sql
