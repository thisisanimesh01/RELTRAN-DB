#include "reltran/database.hpp"
#include "reltran/lock_manager.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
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

TEST(DeadlockRollbackTest, TwoTransactionSqlDeadlockVictimAndSurvivor) {
  TempDir dir("p4_m5_dl2");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  {
    auto setup = db.CreateSession();
    ASSERT_TRUE(setup->Execute("CREATE TABLE items (id BIGINT PRIMARY KEY, val INT)").ok());
    ASSERT_TRUE(setup->Execute("INSERT INTO items VALUES (1, 10), (2, 20)").ok());
  }

  std::barrier sync_point(2);
  std::atomic<int> committed{0};
  std::atomic<int> victims{0};

  auto worker = [&](bool first_row1) {
    auto sess = db.CreateSession();
    ASSERT_TRUE(sess->Execute("BEGIN").ok());
    const std::string first_sql =
        first_row1 ? "UPDATE items SET val = 100 WHERE id = 1"
                   : "UPDATE items SET val = 200 WHERE id = 2";
    const std::string second_sql =
        first_row1 ? "UPDATE items SET val = 101 WHERE id = 2"
                   : "UPDATE items SET val = 201 WHERE id = 1";

    ASSERT_TRUE(sess->Execute(first_sql).ok());
    sync_point.arrive_and_wait();

    auto r2 = sess->Execute(second_sql);
    if (!r2.ok()) {
      ++victims;
      ASSERT_TRUE(sess->Execute("ROLLBACK").ok());
    } else {
      ASSERT_TRUE(sess->Execute("COMMIT").ok());
      ++committed;
    }
  };

  std::thread t1(worker, true);
  std::thread t2(worker, false);
  t1.join();
  t2.join();

  EXPECT_EQ(committed.load(), 1);
  EXPECT_EQ(victims.load(), 1);
  EXPECT_GE(db.Locks().GetStats().deadlocks_detected, 1U);

  auto verify = db.CreateSession();
  auto q = verify->Execute("SELECT id, val FROM items ORDER BY id");
  ASSERT_TRUE(q.ok());
  ASSERT_EQ(q.value().rows.size(), 2U);
  const int v1 = q.value().rows[0][1].AsInt32();
  const int v2 = q.value().rows[1][1].AsInt32();
  EXPECT_TRUE((v1 == 100 && v2 == 101) || (v1 == 201 && v2 == 200));
}

TEST(DeadlockRollbackTest, ThreeTransactionCycleDeterministicVictim) {
  LockManager lm;
  const LockResource r1 = LockResource::Row(TableId(1), 1);
  const LockResource r2 = LockResource::Row(TableId(1), 2);
  const LockResource r3 = LockResource::Row(TableId(1), 3);

  ASSERT_TRUE(lm.AcquireLock(TxnId(1), r1, LockMode::kExclusive).ok());
  ASSERT_TRUE(lm.AcquireLock(TxnId(2), r2, LockMode::kExclusive).ok());
  ASSERT_TRUE(lm.AcquireLock(TxnId(3), r3, LockMode::kExclusive).ok());

  std::barrier b1(3);
  std::atomic<int> failures{0};

  auto t1 = std::thread([&]() {
    b1.arrive_and_wait();
    if (!lm.AcquireLock(TxnId(1), r2, LockMode::kExclusive, std::chrono::milliseconds(1000)).ok()) {
      ++failures;
      lm.ReleaseAll(TxnId(1));
    } else {
      lm.ReleaseAll(TxnId(1));
    }
  });
  auto t2 = std::thread([&]() {
    b1.arrive_and_wait();
    if (!lm.AcquireLock(TxnId(2), r3, LockMode::kExclusive, std::chrono::milliseconds(1000)).ok()) {
      ++failures;
      lm.ReleaseAll(TxnId(2));
    } else {
      lm.ReleaseAll(TxnId(2));
    }
  });
  auto t3 = std::thread([&]() {
    b1.arrive_and_wait();
    if (!lm.AcquireLock(TxnId(3), r1, LockMode::kExclusive, std::chrono::milliseconds(1000)).ok()) {
      ++failures;
      lm.ReleaseAll(TxnId(3));
    } else {
      lm.ReleaseAll(TxnId(3));
    }
  });

  t1.join();
  t2.join();
  t3.join();

  EXPECT_GE(failures.load(), 1);
  EXPECT_GE(lm.GetStats().deadlocks_detected, 1U);
  EXPECT_EQ(lm.GetStats().active_locks, 0U);
}

TEST(DeadlockRollbackTest, MultiStatementRollbackPreservesIndexAndHeapConsistency) {
  TempDir dir("p4_m5_rollback");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto s = db.CreateSession();
  ASSERT_TRUE(s->Execute("CREATE TABLE ledger (id BIGINT PRIMARY KEY, amt INT)").ok());
  ASSERT_TRUE(s->Execute("INSERT INTO ledger VALUES (1, 10), (2, 20)").ok());

  for (int round = 0; round < 5; ++round) {
    ASSERT_TRUE(s->Execute("BEGIN").ok());
    ASSERT_TRUE(s->Execute("INSERT INTO ledger VALUES (3, 30)").ok());
    ASSERT_TRUE(s->Execute("UPDATE ledger SET amt = 999 WHERE id = 1").ok());
    ASSERT_TRUE(s->Execute("DELETE FROM ledger WHERE id = 2").ok());
    ASSERT_TRUE(s->Execute("ROLLBACK").ok());
  }

  auto q = s->Execute("SELECT id, amt FROM ledger ORDER BY id");
  ASSERT_TRUE(q.ok());
  ASSERT_EQ(q.value().rows.size(), 2U);
  EXPECT_EQ(q.value().rows[0][0].AsInt64(), 1);
  EXPECT_EQ(q.value().rows[0][1].AsInt32(), 10);
  EXPECT_EQ(q.value().rows[1][0].AsInt64(), 2);
  EXPECT_EQ(q.value().rows[1][1].AsInt32(), 20);

  // Verify index point lookup still works cleanly after repeated rollbacks
  auto idx_q = s->Execute("SELECT amt FROM ledger WHERE id = 2");
  ASSERT_TRUE(idx_q.ok());
  ASSERT_EQ(idx_q.value().rows.size(), 1U);
  EXPECT_EQ(idx_q.value().rows[0][0].AsInt32(), 20);
  EXPECT_FALSE(s->Execute("SELECT amt FROM ledger WHERE id = 3").value().rows.size() > 0U);
}

}  // namespace
}  // namespace reltran::sql
