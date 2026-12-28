#include "reltran/database.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace reltran::sql {
namespace {

class AcidValidationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_acid_validation_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    db_path_ = dir_ / "acid.db";
    bak_dir_ = dir_ / "acid_backup";
    restored_path_ = dir_ / "acid_restored.db";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
  std::filesystem::path db_path_;
  std::filesystem::path bak_dir_;
  std::filesystem::path restored_path_;
};

TEST_F(AcidValidationTest, EndToEndAcidCrashCheckpointBackupAndRestoreDemo) {
  // 1-4: Create DB, schema, initial durable commits, and checkpoint.
  {
    auto db_res = Database::Create(db_path_);
    ASSERT_TRUE(db_res.ok());
    auto& db = *db_res.value();
    auto s1 = db.CreateSession();
    auto s2 = db.CreateSession();

    ASSERT_TRUE(s1->Execute("CREATE TABLE accounts (id BIGINT PRIMARY KEY, owner VARCHAR(64), balance INT NOT NULL);").ok());
    ASSERT_TRUE(s1->Execute("INSERT INTO accounts VALUES (1, 'Alice', 1000), (2, 'Bob', 500);").ok());

    // Isolation: s2 begins snapshot before s1 commits transfer.
    ASSERT_TRUE(s2->Execute("BEGIN;").ok());
    auto s2_before = s2->Execute("SELECT balance FROM accounts WHERE id = 1;");
    ASSERT_TRUE(s2_before.ok());
    EXPECT_EQ(s2_before.value().rows[0][0].AsInt32(), 1000);

    // Atomicity + Consistency: s1 transfers 200 and commits; duplicate PK is rejected.
    ASSERT_TRUE(s1->ExecuteScript(
        "BEGIN; "
        "UPDATE accounts SET balance = balance - 200 WHERE id = 1; "
        "UPDATE accounts SET balance = balance + 200 WHERE id = 2; "
        "COMMIT;").ok());
    EXPECT_FALSE(s1->Execute("INSERT INTO accounts VALUES (1, 'Dup', 0);").ok());

    // s2 still sees repeatable snapshot 1000.
    auto s2_still = s2->Execute("SELECT balance FROM accounts WHERE id = 1;");
    ASSERT_TRUE(s2_still.ok());
    EXPECT_EQ(s2_still.value().rows[0][0].AsInt32(), 1000);
    ASSERT_TRUE(s2->Execute("COMMIT;").ok());

    // Explicit rollback leaves balances unchanged.
    ASSERT_TRUE(s1->ExecuteScript(
        "BEGIN; "
        "UPDATE accounts SET balance = 0 WHERE id = 1; "
        "ROLLBACK;").ok());

    ASSERT_TRUE(db.Checkpoint().ok());
    ASSERT_TRUE(db.Backup(bak_dir_).ok());
    ASSERT_TRUE(db.Close().ok());
  }

  // Simulate crash after WAL sync in child process.
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    auto db_res = Database::Open(db_path_);
    if (!db_res.ok()) ::_exit(10);
    auto& db = *db_res.value();
    db.Engine().Wal()->SetFaultHook([](WalManager::FaultPoint fp) -> Status {
      if (fp == WalManager::FaultPoint::kAfterWalSyncBeforeData) {
        ::_exit(60);
      }
      return Status::Ok();
    });
    (void)db.Execute("UPDATE accounts SET balance = 950 WHERE id = 1;");
    ::_exit(11);
  }
  int status = 0;
  ASSERT_EQ(::waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  ASSERT_EQ(WEXITSTATUS(status), 60);

  // Reopen recovers committed 950 and preserves Bob=700.
  {
    auto db_res = Database::Open(db_path_);
    ASSERT_TRUE(db_res.ok()) << db_res.error().message();
    auto q = db_res.value()->Execute("SELECT id, balance FROM accounts ORDER BY id ASC;");
    ASSERT_TRUE(q.ok());
    ASSERT_EQ(q.value().rows.size(), 2U);
    EXPECT_EQ(q.value().rows[0][1].AsInt32(), 950);
    EXPECT_EQ(q.value().rows[1][1].AsInt32(), 700);
    ASSERT_TRUE(db_res.value()->Close().ok());
  }

  // Restore earlier backup (800, 700) to separate destination and verify.
  ASSERT_TRUE(Database::Restore(bak_dir_, restored_path_).ok());
  {
    auto rdb = Database::Open(restored_path_);
    ASSERT_TRUE(rdb.ok()) << rdb.error().message();
    auto q = rdb.value()->Execute("SELECT id, balance FROM accounts ORDER BY id ASC;");
    ASSERT_TRUE(q.ok());
    ASSERT_EQ(q.value().rows.size(), 2U);
    EXPECT_EQ(q.value().rows[0][1].AsInt32(), 800);
    EXPECT_EQ(q.value().rows[1][1].AsInt32(), 700);
    ASSERT_TRUE(rdb.value()->Close().ok());
  }
}

}  // namespace
}  // namespace reltran::sql
