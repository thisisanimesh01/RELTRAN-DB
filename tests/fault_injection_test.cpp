#include "reltran/backup.hpp"
#include "reltran/database.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/recovery_manager.hpp"
#include "reltran/wal.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace reltran::sql {
namespace {

class FaultInjectionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_fault_injection_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
};

TEST_F(FaultInjectionTest, DetectsCorruptedHeaderFreeListIndexAndTornWrites) {
  const auto db_path = dir_ / "corrupt.db";
  const auto wal_path = dir_ / "corrupt.db.wal";

  {
    auto db_res = Database::Create(db_path);
    ASSERT_TRUE(db_res.ok());
    ASSERT_TRUE(
        db_res.value()->Execute("CREATE TABLE items (id BIGINT PRIMARY KEY, val INT);").ok());
    ASSERT_TRUE(db_res.value()->Execute("INSERT INTO items VALUES (1, 10), (2, 20);").ok());
    ASSERT_TRUE(db_res.value()->Checkpoint().ok());
    ASSERT_TRUE(db_res.value()->Close().ok());
  }

  // 1. Corrupt free-list metadata page (PageId(0) at offset page_size).
  {
    const auto bak = dir_ / "corrupt_p0.db";
    std::filesystem::copy_file(db_path, bak);
    std::filesystem::copy_file(wal_path, bak.string() + ".wal");
    {
      std::fstream fs(bak, std::ios::in | std::ios::out | std::ios::binary);
      ASSERT_TRUE(fs.is_open());
      fs.seekp(static_cast<std::streamoff>(kDefaultPageSize + 32));
      const char bad = static_cast<char>(0xAB);
      fs.write(&bad, 1);
    }
    EXPECT_FALSE(Database::Open(bak).ok());
  }

  // 2. Corrupt B+ tree / heap page (PageId(2) at offset 3 * page_size).
  {
    const auto bak = dir_ / "corrupt_p2.db";
    std::filesystem::copy_file(db_path, bak);
    std::filesystem::copy_file(wal_path, bak.string() + ".wal");
    {
      std::fstream fs(bak, std::ios::in | std::ios::out | std::ios::binary);
      ASSERT_TRUE(fs.is_open());
      fs.seekp(static_cast<std::streamoff>(3 * kDefaultPageSize + 40));
      const char bad = static_cast<char>(0xCD);
      fs.write(&bad, 1);
    }
    EXPECT_FALSE(Database::Open(bak).ok());
  }

  // 3. Torn write (truncate database file mid-page).
  {
    const auto bak = dir_ / "torn.db";
    std::filesystem::copy_file(db_path, bak);
    std::filesystem::copy_file(wal_path, bak.string() + ".wal");
    const auto sz = std::filesystem::file_size(bak);
    std::filesystem::resize_file(bak, sz - 512);
    EXPECT_FALSE(Database::Open(bak).ok());
  }
}

TEST_F(FaultInjectionTest, DetectsMidLogWalCorruption) {
  const auto db_path = dir_ / "wal_corrupt.db";
  const auto wal_path = dir_ / "wal_corrupt.db.wal";
  {
    auto db_res = Database::Create(db_path);
    ASSERT_TRUE(db_res.ok());
    ASSERT_TRUE(db_res.value()->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
    ASSERT_TRUE(db_res.value()->Execute("INSERT INTO t VALUES (1, 100), (2, 200);").ok());
    ASSERT_TRUE(db_res.value()->Close().ok());
  }

  // Flip a byte inside the first WAL record (just past kWalHeaderSize=32).
  {
    std::fstream fs(wal_path, std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(fs.is_open());
    fs.seekg(48);
    char b = 0;
    fs.read(&b, 1);
    b ^= static_cast<char>(0x55);
    fs.seekp(48);
    fs.write(&b, 1);
  }

  EXPECT_FALSE(Database::Open(db_path).ok());
}

TEST_F(FaultInjectionTest, FaultHooksOnDataWriteAndCheckpointSync) {
  const auto db_path = dir_ / "hooks.db";
  auto db_res = Database::Create(db_path);
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  ASSERT_TRUE(db.Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
  ASSERT_TRUE(db.Execute("INSERT INTO t VALUES (1, 10);").ok());

  // kBeforeCheckpointSync failure preserves DB usability.
  db.Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
    if (fp == WalManager::FaultPoint::kBeforeCheckpointSync) {
      return Status::Err(ErrorCode::kIoError, "injected checkpoint sync fault");
    }
    return Status::Ok();
  });
  EXPECT_FALSE(db.Checkpoint().ok());
  db.Engine().Wal()->SetFaultHook(nullptr);
  EXPECT_TRUE(db.Checkpoint().ok());

  // kDuringDataWrite failure during Flush returns kIoError.
  ASSERT_TRUE(db.Execute("INSERT INTO t VALUES (2, 20);").ok());
  db.Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
    if (fp == WalManager::FaultPoint::kDuringDataWrite) {
      return Status::Err(ErrorCode::kIoError, "injected data write fault");
    }
    return Status::Ok();
  });
  EXPECT_EQ(db.Flush().error().code(), ErrorCode::kIoError);
  db.Engine().Wal()->SetFaultHook(nullptr);
  EXPECT_TRUE(db.Close().ok());
}

TEST_F(FaultInjectionTest, ChildProcessCrashMatrixAgainstReferenceModel) {
  struct CrashCase {
    const char* name;
    WalManager::FaultPoint point;
    bool must_be_post_state;
    bool must_be_pre_state;
  };

  const std::vector<CrashCase> cases = {
      {"before_wal_append", WalManager::FaultPoint::kBeforeWalAppend, false, true},
      {"before_commit_append", WalManager::FaultPoint::kBeforeCommitAppend, false, true},
      {"after_commit_before_sync", WalManager::FaultPoint::kAfterCommitAppendBeforeSync, false, false},
      {"after_wal_sync_before_data", WalManager::FaultPoint::kAfterWalSyncBeforeData, true, false},
      {"before_checkpoint_rotate", WalManager::FaultPoint::kBeforeCheckpointRotate, true, false},
  };

  for (const auto& c : cases) {
    const auto db_path = dir_ / (std::string("matrix_") + c.name + ".db");
    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      auto db_res = Database::Create(db_path, kDefaultPageSize, 8);
      if (!db_res.ok()) ::_exit(10);
      auto& db = *db_res.value();
      if (!db.Execute("CREATE TABLE depts (id BIGINT PRIMARY KEY, budget INT);").ok()) {
        ::_exit(11);
      }
      if (!db.Execute("CREATE TABLE emps (id BIGINT PRIMARY KEY, dept_id BIGINT, name VARCHAR(64));").ok()) {
        ::_exit(12);
      }
      if (!db.Execute("CREATE INDEX idx_dept ON emps (dept_id);").ok()) ::_exit(13);
      if (!db.Execute("INSERT INTO depts VALUES (1, 1000), (2, 2000);").ok()) ::_exit(14);
      if (!db.Execute("INSERT INTO emps VALUES (1, 1, 'Alice'), (2, 2, 'Bob');").ok()) {
        ::_exit(15);
      }
      if (!db.Checkpoint().ok()) ::_exit(16);

      db.Engine().Wal()->SetFaultHook([pt = c.point](WalManager::FaultPoint fp) -> Status {
        if (fp == pt) {
          ::_exit(50);
        }
        return Status::Ok();
      });

      if (c.point == WalManager::FaultPoint::kBeforeCheckpointRotate) {
        (void)db.ExecuteScript(
            "BEGIN; "
            "UPDATE depts SET budget = 1500 WHERE id = 1; "
            "UPDATE emps SET name = 'Alice_Updated_Longer_String' WHERE id = 1; "
            "INSERT INTO emps VALUES (3, 3, 'Charlie'); "
            "COMMIT;");
        (void)db.Checkpoint();
      } else {
        (void)db.ExecuteScript(
            "BEGIN; "
            "UPDATE depts SET budget = 1500 WHERE id = 1; "
            "UPDATE emps SET name = 'Alice_Updated_Longer_String' WHERE id = 1; "
            "INSERT INTO emps VALUES (3, 3, 'Charlie'); "
            "COMMIT;");
      }
      ::_exit(51);
    }

    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 50) << "case: " << c.name;

    auto db_res = Database::Open(db_path);
    ASSERT_TRUE(db_res.ok()) << c.name << ": " << db_res.error().message();
    auto& db = *db_res.value();

    auto b_res = db.Execute("SELECT budget FROM depts WHERE id = 1;");
    ASSERT_TRUE(b_res.ok());
    const int budget = b_res.value().rows[0][0].AsInt32();

    auto c_res = db.Execute("SELECT COUNT(*) FROM emps;");
    ASSERT_TRUE(c_res.ok());
    const std::int64_t emp_count = c_res.value().rows[0][0].AsInt64();

    auto a_res = db.Execute("SELECT name FROM emps WHERE id = 1;");
    ASSERT_TRUE(a_res.ok());
    const std::string alice_name = a_res.value().rows[0][0].AsVarchar();

    if (c.must_be_pre_state) {
      EXPECT_EQ(budget, 1000) << c.name;
      EXPECT_EQ(emp_count, 2) << c.name;
      EXPECT_EQ(alice_name, "Alice") << c.name;
    } else if (c.must_be_post_state) {
      EXPECT_EQ(budget, 1500) << c.name;
      EXPECT_EQ(emp_count, 3) << c.name;
      EXPECT_EQ(alice_name, "Alice_Updated_Longer_String") << c.name;
    } else {
      // Indeterminate: must be atomically EITHER pre-state OR post-state, never partial!
      const bool is_pre = (budget == 1000 && emp_count == 2 && alice_name == "Alice");
      const bool is_post =
          (budget == 1500 && emp_count == 3 && alice_name == "Alice_Updated_Longer_String");
      EXPECT_TRUE(is_pre || is_post) << c.name << " observed partial state!";
    }
    ASSERT_TRUE(db.Close().ok());
  }
}

TEST_F(FaultInjectionTest, InterruptedBackupStagingDoesNotPassVerification) {
  const auto bak_dir = dir_ / "incomplete_bak";
  const auto tmp_dir = dir_ / "incomplete_bak.tmp";
  std::filesystem::create_directories(tmp_dir);
  {
    std::ofstream ofs(tmp_dir / "data.db");
    ofs << "partial";
  }
  EXPECT_FALSE(BackupManager::VerifyBackup(bak_dir).ok());
}

}  // namespace
}  // namespace reltran::sql
