#include "reltran/database.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/recovery_manager.hpp"
#include "reltran/wal.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace reltran::sql {
namespace {

class CrashRecoveryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_crash_recovery_test";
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

TEST_F(CrashRecoveryTest, ExclusiveFileLockPreventsConcurrentOpen) {
  auto db_res = Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok()) << db_res.error().message();
  auto db = std::move(db_res.value());

  // Same-process second open must be rejected by flock.
  EXPECT_FALSE(Database::Open(db_path_).ok());

  // Child process open must also be rejected by flock.
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    auto child_open = Database::Open(db_path_);
    ::_exit(child_open.ok() ? 1 : 0);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);

  ASSERT_TRUE(db->Close().ok());
  auto db2 = Database::Open(db_path_);
  EXPECT_TRUE(db2.ok()) << db2.error().message();
  if (db2.ok()) (void)db2.value()->Close();
}

TEST_F(CrashRecoveryTest, ChildProcessCrashAfterWalSyncRecoversCommittedState) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    auto db_res = Database::Create(db_path_, kDefaultPageSize, 16);
    if (!db_res.ok()) ::_exit(10);
    auto& db = *db_res.value();
    if (!db.Execute("CREATE TABLE accounts (id BIGINT PRIMARY KEY, balance INT);").ok()) {
      ::_exit(11);
    }
    for (int i = 1; i <= 10; ++i) {
      if (!db.Execute("INSERT INTO accounts VALUES (" + std::to_string(i) + ", " +
                      std::to_string(i * 100) + ");")
               .ok()) {
        ::_exit(12);
      }
    }
    if (!db.Checkpoint().ok()) ::_exit(13);

    db.Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
      if (fp == WalManager::FaultPoint::kAfterWalSyncBeforeData) {
        ::_exit(42);
      }
      return Status::Ok();
    });
    (void)db.Execute("UPDATE accounts SET balance = 999 WHERE id = 1;");
    ::_exit(14);
  }

  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 42);

  auto db_res = Database::Open(db_path_);
  ASSERT_TRUE(db_res.ok()) << db_res.error().message();
  auto q = db_res.value()->Execute("SELECT id, balance FROM accounts WHERE id = 1;");
  ASSERT_TRUE(q.ok()) << q.error().message();
  ASSERT_EQ(q.value().rows.size(), 1U);
  EXPECT_EQ(q.value().rows[0][1].AsInt32(), 999);

  auto cnt = db_res.value()->Execute("SELECT COUNT(*) FROM accounts;");
  ASSERT_TRUE(cnt.ok());
  EXPECT_EQ(cnt.value().rows[0][0].AsInt64(), 10);
  ASSERT_TRUE(db_res.value()->Close().ok());
}

TEST_F(CrashRecoveryTest, ChildProcessCrashBeforeCommitUndoesUncommittedWrites) {
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    auto db_res = Database::Create(db_path_, kDefaultPageSize, 4);
    if (!db_res.ok()) ::_exit(20);
    auto& db = *db_res.value();
    if (!db.Execute("CREATE TABLE accounts (id BIGINT PRIMARY KEY, balance INT);").ok()) {
      ::_exit(21);
    }
    if (!db.Execute("INSERT INTO accounts VALUES (1, 100);").ok()) ::_exit(22);

    db.Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
      if (fp == WalManager::FaultPoint::kBeforeCommitAppend) {
        ::_exit(43);
      }
      return Status::Ok();
    });
    (void)db.Execute("UPDATE accounts SET balance = 500 WHERE id = 1;");
    ::_exit(23);
  }

  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 43);

  auto db_res = Database::Open(db_path_);
  ASSERT_TRUE(db_res.ok()) << db_res.error().message();
  auto q = db_res.value()->Execute("SELECT balance FROM accounts WHERE id = 1;");
  ASSERT_TRUE(q.ok()) << q.error().message();
  ASSERT_EQ(q.value().rows.size(), 1U);
  EXPECT_EQ(q.value().rows[0][0].AsInt32(), 100);
  ASSERT_TRUE(db_res.value()->Close().ok());
}

TEST_F(CrashRecoveryTest, IdempotentRecoveryHandlesIncompleteTailAndRejectsCorruption) {
  {
    auto db_res = Database::Create(db_path_);
    ASSERT_TRUE(db_res.ok());
    ASSERT_TRUE(db_res.value()->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
    ASSERT_TRUE(db_res.value()->Execute("INSERT INTO t VALUES (1, 42);").ok());
    ASSERT_TRUE(db_res.value()->Close().ok());
  }

  // Append an incomplete trailing record to the WAL.
  {
    std::ofstream ofs(wal_path_, std::ios::binary | std::ios::app);
    const char partial[10] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    ofs.write(partial, sizeof(partial));
  }

  // First open recovers and truncates incomplete tail cleanly.
  {
    auto db1 = Database::Open(db_path_);
    ASSERT_TRUE(db1.ok()) << db1.error().message();
    auto q = db1.value()->Execute("SELECT v FROM t WHERE id = 1;");
    ASSERT_TRUE(q.ok());
    ASSERT_EQ(q.value().rows.size(), 1U);
    EXPECT_EQ(q.value().rows[0][0].AsInt32(), 42);
    ASSERT_TRUE(db1.value()->Close().ok());
  }

  // Second open is idempotent and sees exact same state.
  {
    auto db2 = Database::Open(db_path_);
    ASSERT_TRUE(db2.ok()) << db2.error().message();
    auto cnt = db2.value()->Execute("SELECT COUNT(*) FROM t;");
    ASSERT_TRUE(cnt.ok());
    EXPECT_EQ(cnt.value().rows[0][0].AsInt64(), 1);
    ASSERT_TRUE(db2.value()->Close().ok());
  }

  // Wrong DB identity WAL must fail closed.
  {
    auto wrong_wal = WalManager::Create(wal_path_, 0xDEADBEEFCAFEBABEULL, true);
    ASSERT_TRUE(wrong_wal.ok());
    ASSERT_TRUE(wrong_wal.value()->Close().ok());
    auto db_fail = Database::Open(db_path_);
    EXPECT_FALSE(db_fail.ok());
  }
}

TEST_F(CrashRecoveryTest, SecondRecoveryAfterInterruptedRecoveryIsIdempotent) {
  {
    auto db_res = Database::Create(db_path_);
    ASSERT_TRUE(db_res.ok());
    ASSERT_TRUE(db_res.value()->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
    ASSERT_TRUE(db_res.value()->Execute("INSERT INTO t VALUES (1, 10), (2, 20);").ok());
    ASSERT_TRUE(db_res.value()->Close().ok());
  }
  // Keep a backup of the pre-recovery WAL to simulate a crash during recovery before WAL reset.
  const auto wal_copy = dir_ / "pre_recovery.wal";
  std::filesystem::copy_file(wal_path_, wal_copy, std::filesystem::copy_options::overwrite_existing);

  {
    auto dm = DiskManager::Open(db_path_);
    ASSERT_TRUE(dm.ok());
    auto r1 = RecoveryManager::Recover(dm.value(), wal_path_);
    ASSERT_TRUE(r1.ok()) << r1.error().message();
  }

  // Restore pre-recovery WAL and run RecoveryManager::Recover a second time.
  std::filesystem::copy_file(wal_copy, wal_path_, std::filesystem::copy_options::overwrite_existing);
  {
    auto dm = DiskManager::Open(db_path_);
    ASSERT_TRUE(dm.ok());
    auto r2 = RecoveryManager::Recover(dm.value(), wal_path_);
    ASSERT_TRUE(r2.ok()) << r2.error().message();
  }

  auto db2 = Database::Open(db_path_);
  ASSERT_TRUE(db2.ok()) << db2.error().message();
  auto q = db2.value()->Execute("SELECT COUNT(*) FROM t;");
  ASSERT_TRUE(q.ok());
  EXPECT_EQ(q.value().rows[0][0].AsInt64(), 2);
  ASSERT_TRUE(db2.value()->Close().ok());
}

TEST_F(CrashRecoveryTest, FailClosedSkipsDirtyFlushOnCloseAndRecoversOnReopen) {
  {
    auto db_res = Database::Create(db_path_);
    ASSERT_TRUE(db_res.ok());
    auto& db = *db_res.value();
    ASSERT_TRUE(db.Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT);").ok());
    ASSERT_TRUE(db.Execute("INSERT INTO t VALUES (1, 100);").ok());
    ASSERT_TRUE(db.Checkpoint().ok());

    db.Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
      if (fp == WalManager::FaultPoint::kBeforeCommitAppend) {
        return Status::Err(ErrorCode::kIoError, "injected pre-commit I/O error");
      }
      return Status::Ok();
    });
    auto upd = db.Execute("UPDATE t SET v = 999 WHERE id = 1;");
    EXPECT_FALSE(upd.ok());
    EXPECT_TRUE(db.IsFailedClosed());
    EXPECT_FALSE(db.Flush().ok());
    db.Engine().Wal()->SetFaultHook(nullptr);
    ASSERT_TRUE(db.Close().ok());
  }

  auto db2 = Database::Open(db_path_);
  ASSERT_TRUE(db2.ok()) << db2.error().message();
  auto q = db2.value()->Execute("SELECT v FROM t WHERE id = 1;");
  ASSERT_TRUE(q.ok());
  EXPECT_EQ(q.value().rows[0][0].AsInt32(), 100);
  ASSERT_TRUE(db2.value()->Close().ok());
}

}  // namespace
}  // namespace reltran::sql
