#include "reltran/backup.hpp"
#include "reltran/database.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace reltran::sql {
namespace {

class BackupRestoreTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_backup_restore_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    src_db_ = dir_ / "src.db";
    backup_dir_ = dir_ / "backup_snap";
    restored_db_ = dir_ / "restored.db";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
  std::filesystem::path src_db_;
  std::filesystem::path backup_dir_;
  std::filesystem::path restored_db_;
};

TEST_F(BackupRestoreTest, BackupVerifyAndRestoreMultipleTablesAndIndexes) {
  {
    auto db_res = Database::Create(src_db_);
    ASSERT_TRUE(db_res.ok()) << db_res.error().message();
    auto& db = *db_res.value();

    ASSERT_TRUE(db.Execute("CREATE TABLE depts (id BIGINT PRIMARY KEY, name VARCHAR(64));").ok());
    ASSERT_TRUE(db.Execute("CREATE TABLE emps (id BIGINT PRIMARY KEY, dept_id BIGINT, name VARCHAR(64));").ok());
    ASSERT_TRUE(db.Execute("CREATE INDEX idx_emps_dept ON emps (dept_id);").ok());
    ASSERT_TRUE(db.Execute("INSERT INTO depts VALUES (1, 'Eng'), (2, 'Ops');").ok());
    ASSERT_TRUE(db.Execute("INSERT INTO emps VALUES (10, 1, 'Alice'), (20, 2, 'Bob');").ok());
    ASSERT_TRUE(db.Checkpoint().ok());

    ASSERT_TRUE(db.Backup(backup_dir_).ok());
    // Existing backup destination must be rejected.
    EXPECT_EQ(db.Backup(backup_dir_).error().code(), ErrorCode::kAlreadyExists);
    ASSERT_TRUE(db.Close().ok());
  }

  auto manifest = BackupManager::VerifyBackup(backup_dir_);
  ASSERT_TRUE(manifest.ok()) << manifest.error().message();
  EXPECT_GT(manifest.value().db_identity, 0U);
  EXPECT_GT(manifest.value().checkpoint_lsn.value(), 0U);

  ASSERT_TRUE(Database::Restore(backup_dir_, restored_db_).ok());
  // Existing restore destination must be rejected.
  EXPECT_EQ(Database::Restore(backup_dir_, restored_db_).error().code(), ErrorCode::kAlreadyExists);

  auto rdb_res = Database::Open(restored_db_);
  ASSERT_TRUE(rdb_res.ok()) << rdb_res.error().message();
  auto q = rdb_res.value()->Execute(
      "SELECT e.name, d.name FROM emps e INNER JOIN depts d ON e.dept_id = d.id WHERE e.id = 20;");
  ASSERT_TRUE(q.ok()) << q.error().message();
  ASSERT_EQ(q.value().rows.size(), 1U);
  EXPECT_EQ(q.value().rows[0][0].AsVarchar(), "Bob");
  EXPECT_EQ(q.value().rows[0][1].AsVarchar(), "Ops");
  ASSERT_TRUE(rdb_res.value()->Close().ok());
}

TEST_F(BackupRestoreTest, RejectsPathTraversalSymlinksAndCorruptedBackup) {
  {
    auto db_res = Database::Create(src_db_);
    ASSERT_TRUE(db_res.ok());
    ASSERT_TRUE(db_res.value()->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY);").ok());
    ASSERT_TRUE(db_res.value()->Execute("INSERT INTO t VALUES (1);").ok());

    EXPECT_EQ(db_res.value()->Backup(dir_ / ".." / "evil_bak").error().code(),
              ErrorCode::kInvalidArgument);

    const std::filesystem::path link_path = dir_ / "link_bak";
    std::error_code ec;
    std::filesystem::create_directory_symlink(dir_, link_path, ec);
    if (!ec) {
      EXPECT_EQ(db_res.value()->Backup(link_path).error().code(), ErrorCode::kInvalidArgument);
    }

    ASSERT_TRUE(db_res.value()->Backup(backup_dir_).ok());
    ASSERT_TRUE(db_res.value()->Close().ok());
  }

  // Corrupt data.db in backup and verify restore rejects it.
  {
    std::fstream fs(backup_dir_ / "data.db", std::ios::in | std::ios::out | std::ios::binary);
    ASSERT_TRUE(fs.is_open());
    fs.seekp(100);
    const char bad = static_cast<char>(0xFF);
    fs.write(&bad, 1);
  }
  const auto restore_fail = Database::Restore(backup_dir_, restored_db_);
  EXPECT_FALSE(restore_fail.ok());
  EXPECT_FALSE(std::filesystem::exists(restored_db_));
}

}  // namespace
}  // namespace reltran::sql
