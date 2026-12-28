#include "reltran/database.hpp"
#include "reltran/lock_manager.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>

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

TEST(LockManagerTest, SharedCompatibilityExclusiveBlockingAndTimeout) {
  LockManager lm;
  const LockResource r = LockResource::Row(TableId(1), 10);

  ASSERT_TRUE(lm.AcquireLock(TxnId(1), r, LockMode::kShared).ok());
  ASSERT_TRUE(lm.AcquireLock(TxnId(2), r, LockMode::kShared).ok());

  // Txn 3 requests exclusive -> times out while 1 and 2 hold shared locks
  EXPECT_FALSE(
      lm.AcquireLock(TxnId(3), r, LockMode::kExclusive, std::chrono::milliseconds(30)).ok());
  EXPECT_GE(lm.GetStats().lock_timeouts, 1U);

  lm.ReleaseAll(TxnId(1));
  // Txn 2 upgrades shared -> exclusive now that it is sole holder
  ASSERT_TRUE(lm.AcquireLock(TxnId(2), r, LockMode::kExclusive).ok());
  lm.ReleaseAll(TxnId(2));

  // Cancellation wakes waiter immediately
  ASSERT_TRUE(lm.AcquireLock(TxnId(4), r, LockMode::kExclusive).ok());
  std::thread canceller([&]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    lm.CancelTxn(TxnId(5));
  });
  EXPECT_FALSE(
      lm.AcquireLock(TxnId(5), r, LockMode::kExclusive, std::chrono::milliseconds(1000)).ok());
  canceller.join();
  lm.ReleaseAll(TxnId(4));
  lm.ReleaseAll(TxnId(5));
}

TEST(LockManagerTest, FirstCommitterWinsWriteConflictAndDisjointWrites) {
  TempDir dir("p4_m4_conflicts");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto s1 = db.CreateSession();
  auto s2 = db.CreateSession();

  ASSERT_TRUE(s1->Execute("CREATE TABLE acct (id BIGINT PRIMARY KEY, bal INT)").ok());
  ASSERT_TRUE(s1->Execute("INSERT INTO acct VALUES (1, 100), (2, 200)").ok());

  // Both begin before either modifies row 1
  ASSERT_TRUE(s1->Execute("BEGIN").ok());
  ASSERT_TRUE(s2->Execute("BEGIN").ok());

  // s1 updates row 1 and commits
  ASSERT_TRUE(s1->Execute("UPDATE acct SET bal = 150 WHERE id = 1").ok());
  ASSERT_TRUE(s1->Execute("COMMIT").ok());

  // s2 attempts to update row 1 (modified after s2's snapshot) -> rejected!
  EXPECT_FALSE(s2->Execute("UPDATE acct SET bal = 180 WHERE id = 1").ok());
  ASSERT_TRUE(s2->Execute("ROLLBACK").ok());
  EXPECT_GE(db.Versions().GetStats().write_conflicts, 1U);

  // Concurrent writes to disjoint rows succeed
  ASSERT_TRUE(s1->Execute("BEGIN").ok());
  ASSERT_TRUE(s2->Execute("BEGIN").ok());
  ASSERT_TRUE(s1->Execute("UPDATE acct SET bal = 160 WHERE id = 1").ok());
  ASSERT_TRUE(s2->Execute("UPDATE acct SET bal = 260 WHERE id = 2").ok());
  ASSERT_TRUE(s1->Execute("COMMIT").ok());
  ASSERT_TRUE(s2->Execute("COMMIT").ok());

  auto res = s1->Execute("SELECT id, bal FROM acct ORDER BY id");
  ASSERT_TRUE(res.ok());
  EXPECT_EQ(res.value().rows[0][1].AsInt32(), 160);
  EXPECT_EQ(res.value().rows[1][1].AsInt32(), 260);
}

TEST(LockManagerTest, DuplicatePrimaryKeyInsertRaceRejectedSafely) {
  TempDir dir("p4_m4_pkrace");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto s1 = db.CreateSession();
  auto s2 = db.CreateSession();
  ASSERT_TRUE(s1->Execute("CREATE TABLE users (id BIGINT PRIMARY KEY, name VARCHAR(32))").ok());

  // s1 inserts id=10 uncommitted, s2 tries to insert id=10 -> blocked/rejected or commit-rejected
  ASSERT_TRUE(s1->Execute("BEGIN").ok());
  ASSERT_TRUE(s1->Execute("INSERT INTO users VALUES (10, 'Alice')").ok());

  ASSERT_TRUE(s2->Execute("BEGIN").ok());
  // s2 waits on IndexKey(10) lock and times out while s1 holds it, then rolls back
  EXPECT_FALSE(s2->Execute("INSERT INTO users VALUES (10, 'Bob')").ok());
  ASSERT_TRUE(s2->Execute("ROLLBACK").ok());

  ASSERT_TRUE(s1->Execute("COMMIT").ok());

  auto q = s1->Execute("SELECT name FROM users WHERE id = 10");
  ASSERT_TRUE(q.ok());
  ASSERT_EQ(q.value().rows.size(), 1U);
  EXPECT_EQ(q.value().rows[0][0].AsVarchar(), "Alice");
}

}  // namespace
}  // namespace reltran::sql
