#include "reltran/database.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

namespace reltran::sql {
namespace {

class TempDir {
 public:
  explicit TempDir(const std::string& name)
      : path_(std::filesystem::temp_directory_path() / ("reltran_" + name)) {
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }
  ~TempDir() { std::filesystem::remove_all(path_); }
  [[nodiscard]] std::filesystem::path DbPath() const { return path_ / "test.reltran"; }

 private:
  std::filesystem::path path_;
};

TEST(SnapshotIsolationTest, DirtyReadPreventionRepeatableReadAndReadYourOwnWrites) {
  TempDir dir("p4_m3_si");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto sa = db.CreateSession();
  auto sb = db.CreateSession();

  ASSERT_TRUE(sa->Execute("CREATE TABLE accounts (id BIGINT PRIMARY KEY, balance INT)").ok());
  ASSERT_TRUE(sa->Execute("INSERT INTO accounts VALUES (1, 100), (2, 200)").ok());

  // Session A begins and reads initial snapshot
  ASSERT_TRUE(sa->Execute("BEGIN").ok());
  auto r1 = sa->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(r1.ok());
  ASSERT_EQ(r1.value().rows.size(), 1U);
  EXPECT_EQ(r1.value().rows[0][0].AsInt32(), 100);

  // Session B begins, updates id=1 uncommitted -> A must NOT see dirty write
  ASSERT_TRUE(sb->Execute("BEGIN").ok());
  ASSERT_TRUE(sb->Execute("UPDATE accounts SET balance = 500 WHERE id = 1").ok());
  // B sees its own uncommitted write
  auto rb_own = sb->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(rb_own.ok());
  EXPECT_EQ(rb_own.value().rows[0][0].AsInt32(), 500);

  auto ra_dirty = sa->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(ra_dirty.ok());
  EXPECT_EQ(ra_dirty.value().rows[0][0].AsInt32(), 100);

  // Session B commits -> A still sees its repeatable snapshot (100)!
  ASSERT_TRUE(sb->Execute("COMMIT").ok());
  auto ra_snap = sa->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(ra_snap.ok());
  EXPECT_EQ(ra_snap.value().rows[0][0].AsInt32(), 100);
  // Also verify EXPLAIN reports SeqScan fallback for older snapshot on indexed column
  auto exp_snap = sa->Execute("EXPLAIN SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(exp_snap.ok());
  EXPECT_NE(exp_snap.value().explain_text.find("SeqScan"), std::string::npos);

  ASSERT_TRUE(sa->Execute("COMMIT").ok());

  // New transaction in A sees newly committed 500 via IndexPointScan
  auto ra_new = sa->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(ra_new.ok());
  EXPECT_EQ(ra_new.value().rows[0][0].AsInt32(), 500);
}

TEST(SnapshotIsolationTest, ConcurrentInsertsDeletesJoinsAndRollback) {
  TempDir dir("p4_m3_joins");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto sa = db.CreateSession();
  auto sb = db.CreateSession();

  ASSERT_TRUE(sa->Execute("CREATE TABLE depts (id BIGINT PRIMARY KEY, name VARCHAR(32))").ok());
  ASSERT_TRUE(sa->Execute("CREATE TABLE emps (id BIGINT PRIMARY KEY, dept_id BIGINT, name VARCHAR(32))").ok());
  ASSERT_TRUE(sa->Execute("INSERT INTO depts VALUES (1, 'Eng'), (2, 'Ops')").ok());
  ASSERT_TRUE(sa->Execute("INSERT INTO emps VALUES (1, 1, 'Alice')").ok());

  ASSERT_TRUE(sa->Execute("BEGIN").ok());
  // B inserts Bob and deletes Alice, then commits
  ASSERT_TRUE(sb->Execute("BEGIN").ok());
  ASSERT_TRUE(sb->Execute("INSERT INTO emps VALUES (2, 2, 'Bob')").ok());
  ASSERT_TRUE(sb->Execute("DELETE FROM emps WHERE id = 1").ok());
  ASSERT_TRUE(sb->Execute("COMMIT").ok());

  // A's join still sees only Alice in Eng
  auto ja = sa->Execute(
      "SELECT e.name, d.name FROM emps e INNER JOIN depts d ON e.dept_id = d.id ORDER BY e.id");
  ASSERT_TRUE(ja.ok());
  ASSERT_EQ(ja.value().rows.size(), 1U);
  EXPECT_EQ(ja.value().rows[0][0].AsVarchar(), "Alice");
  ASSERT_TRUE(sa->Execute("COMMIT").ok());

  // B starts a transaction, inserts Charlie, then rolls back -> Charlie never visible
  ASSERT_TRUE(sb->Execute("BEGIN").ok());
  ASSERT_TRUE(sb->Execute("INSERT INTO emps VALUES (3, 1, 'Charlie')").ok());
  ASSERT_TRUE(sb->Execute("ROLLBACK").ok());

  auto jb = sa->Execute(
      "SELECT e.name, d.name FROM emps e INNER JOIN depts d ON e.dept_id = d.id ORDER BY e.id");
  ASSERT_TRUE(jb.ok());
  ASSERT_EQ(jb.value().rows.size(), 1U);
  EXPECT_EQ(jb.value().rows[0][0].AsVarchar(), "Bob");
}

TEST(SnapshotIsolationTest, WriteSkewPermittedOnDisjointRowsUnderSnapshotIsolation) {
  TempDir dir("p4_m3_writeskew");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto s1 = db.CreateSession();
  auto s2 = db.CreateSession();

  ASSERT_TRUE(s1->Execute("CREATE TABLE on_call (id BIGINT PRIMARY KEY, active INT)").ok());
  ASSERT_TRUE(s1->Execute("INSERT INTO on_call VALUES (1, 1), (2, 1)").ok());

  // Both transactions see total active = 2, and each updates a distinct row to 0.
  // Under Snapshot Isolation (not full serializability), both commits succeed.
  ASSERT_TRUE(s1->Execute("BEGIN").ok());
  ASSERT_TRUE(s2->Execute("BEGIN").ok());

  auto c1 = s1->Execute("SELECT COUNT(*) FROM on_call WHERE active = 1");
  auto c2 = s2->Execute("SELECT COUNT(*) FROM on_call WHERE active = 1");
  ASSERT_TRUE(c1.ok() && c2.ok());
  EXPECT_EQ(c1.value().rows[0][0].AsInt64(), 2);
  EXPECT_EQ(c2.value().rows[0][0].AsInt64(), 2);

  ASSERT_TRUE(s1->Execute("UPDATE on_call SET active = 0 WHERE id = 1").ok());
  ASSERT_TRUE(s2->Execute("UPDATE on_call SET active = 0 WHERE id = 2").ok());
  ASSERT_TRUE(s1->Execute("COMMIT").ok());
  ASSERT_TRUE(s2->Execute("COMMIT").ok());

  auto final_cnt = s1->Execute("SELECT COUNT(*) FROM on_call WHERE active = 1");
  ASSERT_TRUE(final_cnt.ok());
  EXPECT_EQ(final_cnt.value().rows[0][0].AsInt64(), 0);
}

}  // namespace
}  // namespace reltran::sql
