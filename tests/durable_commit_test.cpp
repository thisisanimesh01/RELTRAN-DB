#include "reltran/database.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/page.hpp"
#include "reltran/wal.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace reltran::sql {
namespace {

class DurableCommitTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_durable_commit_test";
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

TEST_F(DurableCommitTest, EmitsWalRecordsAndEnforcesWalBeforeDataLsnOrdering) {
  {
    // Small buffer pool (6 pages) forces dirty-page eviction during inserts.
    auto db_res = Database::Create(db_path_, kDefaultPageSize, 6);
    ASSERT_TRUE(db_res.ok()) << db_res.error().message();
    auto db = std::move(db_res.value());
    auto s = db->CreateSession();

    ASSERT_TRUE(s->Execute("CREATE TABLE accounts (id BIGINT PRIMARY KEY, balance INT);").ok());
    ASSERT_TRUE(s->Execute("BEGIN;").ok());
    for (int i = 1; i <= 40; ++i) {
      ASSERT_TRUE(s->Execute("INSERT INTO accounts VALUES (" + std::to_string(i) + ", " +
                             std::to_string(i * 100) + ");")
                      .ok());
    }
    ASSERT_TRUE(s->Execute("COMMIT;").ok());

    ASSERT_TRUE(s->Execute("UPDATE accounts SET balance = balance + 50 WHERE id <= 5;").ok());
    ASSERT_TRUE(s->Execute("DELETE FROM accounts WHERE id = 40;").ok());

    const Lsn durable = db->Engine().Wal()->DurableLsn();
    ASSERT_GT(durable.value(), 0U);
    ASSERT_TRUE(db->Engine().Flush().ok());

    // Every page on disk must have LSN <= WAL durable LSN.
    DiskManager& disk = db->Engine().PageMgr().Disk();
    for (std::uint32_t pid = 0; pid < disk.NumPages(); ++pid) {
      Page p(disk.PageSize());
      ASSERT_TRUE(disk.ReadPage(PageId(pid), p).ok());
      EXPECT_LE(p.PageLsn().value(), durable.value()) << "page " << pid << " violated WAL-before-data";
    }
    ASSERT_TRUE(db->Close().ok());
  }

  // Scan the WAL independently and verify record types and commit completeness.
  auto dm = DiskManager::Open(db_path_);
  ASSERT_TRUE(dm.ok()) << dm.error().message();
  const std::uint64_t db_id = dm.value().DbIdentity();
  ASSERT_NE(db_id, 0U);

  auto scan = WalReader::ScanFile(wal_path_, db_id, true, false);
  ASSERT_TRUE(scan.ok()) << scan.error().message();

  std::size_t begins = 0;
  std::size_t undos = 0;
  std::size_t redos = 0;
  std::size_t commits = 0;
  for (const auto& rec : scan.value().records) {
    switch (rec.type) {
      case WalRecordType::kBegin:
        ++begins;
        break;
      case WalRecordType::kPageUndo:
        ++undos;
        break;
      case WalRecordType::kPageRedo:
        ++redos;
        break;
      case WalRecordType::kCommit:
        ++commits;
        break;
      default:
        break;
    }
  }
  EXPECT_GE(begins, 4U);  // DDL + explicit COMMIT + UPDATE + DELETE
  EXPECT_EQ(begins, commits);
  EXPECT_GT(undos, 0U);
  EXPECT_GT(redos, 0U);
  EXPECT_FALSE(scan.value().had_incomplete_tail);
}

TEST_F(DurableCommitTest, FaultBeforeWalSyncAbortsWithoutEnteringFailClosed) {
  auto db_res = Database::Create(db_path_, kDefaultPageSize, 16);
  ASSERT_TRUE(db_res.ok()) << db_res.error().message();
  auto db = std::move(db_res.value());
  auto s = db->CreateSession();

  ASSERT_TRUE(s->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
  ASSERT_TRUE(s->Execute("BEGIN;").ok());
  ASSERT_TRUE(s->Execute("INSERT INTO t VALUES (1, 10);").ok());

  db->Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
    if (fp == WalManager::FaultPoint::kBeforeWalAppend) {
      return Status::Err(ErrorCode::kInvalidArgument, "injected pre-mutation WAL failure");
    }
    return Status::Ok();
  });

  const auto commit_res = s->Execute("COMMIT;");
  EXPECT_FALSE(commit_res.ok());
  db->Engine().Wal()->SetFaultHook(nullptr);

  // Subsequent non-I/O failure should not leave session stuck in active_txn_.
  const auto q = s->Execute("SELECT * FROM t;");
  EXPECT_TRUE(q.ok()) << q.error().message();
  ASSERT_TRUE(db->Close().ok());
}

TEST_F(DurableCommitTest, FaultDuringWalSyncEntersFailClosedMode) {
  auto db_res = Database::Create(db_path_, kDefaultPageSize, 16);
  ASSERT_TRUE(db_res.ok()) << db_res.error().message();
  auto db = std::move(db_res.value());
  auto s = db->CreateSession();

  ASSERT_TRUE(s->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
  ASSERT_TRUE(s->Execute("BEGIN;").ok());
  ASSERT_TRUE(s->Execute("INSERT INTO t VALUES (1, 10);").ok());

  db->Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
    if (fp == WalManager::FaultPoint::kDuringWalSync) {
      return Status::Err(ErrorCode::kIoError, "injected sync I/O failure");
    }
    return Status::Ok();
  });

  const auto commit_res = s->Execute("COMMIT;");
  EXPECT_FALSE(commit_res.ok());
  EXPECT_EQ(commit_res.error().code(), ErrorCode::kIoError);
  db->Engine().Wal()->SetFaultHook(nullptr);

  const auto next_res = s->Execute("SELECT * FROM t;");
  EXPECT_FALSE(next_res.ok());
  EXPECT_EQ(next_res.error().code(), ErrorCode::kIoError);
  (void)db->Close();
}

}  // namespace
}  // namespace reltran::sql
