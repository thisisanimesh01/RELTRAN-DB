#include "reltran/buffer_pool.hpp"
#include "reltran/database.hpp"
#include "reltran/transaction_manager.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <thread>
#include <vector>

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

TEST(TransactionLifecycleTest, StateTransitionsAndMonotonicTimestamps) {
  TransactionManager mgr;
  auto t1 = mgr.BeginTransaction(true);
  ASSERT_TRUE(t1.ok());
  EXPECT_EQ(t1.value()->state, TxnState::kActive);
  EXPECT_EQ(t1.value()->snapshot_ts, 0U);
  EXPECT_EQ(mgr.ActiveTransactionCount(), 1U);

  auto t2 = mgr.BeginTransaction(true);
  ASSERT_TRUE(t2.ok());
  EXPECT_EQ(mgr.ActiveTransactionCount(), 2U);

  ASSERT_TRUE(mgr.Commit(t1.value()).ok());
  EXPECT_EQ(t1.value()->state, TxnState::kCommitted);
  EXPECT_EQ(t1.value()->commit_ts, 1U);
  EXPECT_FALSE(mgr.Commit(t1.value()).ok());
  EXPECT_FALSE(mgr.Abort(t1.value()).ok());

  auto t3 = mgr.BeginTransaction(true);
  ASSERT_TRUE(t3.ok());
  EXPECT_EQ(t3.value()->snapshot_ts, 1U);

  ASSERT_TRUE(mgr.Abort(t2.value(), "test abort").ok());
  EXPECT_EQ(t2.value()->state, TxnState::kAborted);
  EXPECT_FALSE(mgr.Commit(t2.value()).ok());
  EXPECT_TRUE(mgr.Abort(t2.value()).ok());  // idempotent abort

  ASSERT_TRUE(mgr.Commit(t3.value()).ok());
  EXPECT_EQ(t3.value()->commit_ts, 2U);
  EXPECT_EQ(mgr.ActiveTransactionCount(), 0U);
  const auto stats = mgr.GetStats();
  EXPECT_EQ(stats.committed_txns, 2U);
  EXPECT_EQ(stats.aborted_txns, 1U);
}

TEST(TransactionLifecycleTest, MultiSessionBeginCommitRollbackAndGuards) {
  TempDir dir("p4_m1_sessions");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto s1 = db.CreateSession();
  auto s2 = db.CreateSession();

  ASSERT_TRUE(s1->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v INT)").ok());
  ASSERT_TRUE(s1->Execute("INSERT INTO t VALUES (1, 10)").ok());

  // COMMIT / ROLLBACK without active transaction
  EXPECT_FALSE(s1->Execute("COMMIT").ok());
  EXPECT_FALSE(s1->Execute("ROLLBACK").ok());

  // Explicit BEGIN + nested BEGIN rejection
  ASSERT_TRUE(s1->Execute("BEGIN").ok());
  EXPECT_TRUE(s1->HasActiveTransaction());
  EXPECT_FALSE(s1->Execute("BEGIN").ok());

  // Transactional DDL rejected inside explicit transaction
  EXPECT_FALSE(s1->Execute("CREATE TABLE t2 (id BIGINT)").ok());
  // Failed DML/SELECT inside explicit txn aborts it -> subsequent statements require ROLLBACK
  EXPECT_FALSE(s1->Execute("SELECT 1 / 0").ok());
  EXPECT_FALSE(s1->Execute("SELECT * FROM t").ok());
  ASSERT_TRUE(s1->Execute("ROLLBACK").ok());
  EXPECT_FALSE(s1->HasActiveTransaction());

  // Concurrent session active blocks DDL on another session
  ASSERT_TRUE(s1->Execute("BEGIN TRANSACTION").ok());
  EXPECT_FALSE(s2->Execute("DROP TABLE t").ok());
  ASSERT_TRUE(s1->Execute("COMMIT").ok());
  EXPECT_FALSE(s1->HasActiveTransaction());

  // Session destruction aborts active transaction
  {
    auto s3 = db.CreateSession();
    ASSERT_TRUE(s3->Execute("BEGIN").ok());
    EXPECT_EQ(db.TxnManager().ActiveTransactionCount(), 1U);
  }
  EXPECT_EQ(db.TxnManager().ActiveTransactionCount(), 0U);

  // Database::Close() aborts active transactions and rejects further operations
  ASSERT_TRUE(s2->Execute("BEGIN").ok());
  EXPECT_EQ(db.TxnManager().ActiveTransactionCount(), 1U);
  ASSERT_TRUE(db.Close().ok());
  EXPECT_EQ(db.TxnManager().ActiveTransactionCount(), 0U);
  EXPECT_FALSE(s1->Execute("SELECT * FROM t").ok());
}

TEST(TransactionLifecycleTest, ReadWritePageGuardsSynchronizeConcurrentAccess) {
  TempDir dir("p4_m1_rwguards");
  auto dm_res = DiskManager::Create(dir.DbPath(), kDefaultPageSize);
  ASSERT_TRUE(dm_res.ok());
  auto pm_res = PageManager::Initialize(std::move(dm_res.value()));
  ASSERT_TRUE(pm_res.ok());
  BufferPoolManager bpm(pm_res.value(), 16, 2);

  PageId pid = PageId::Invalid();
  {
    auto wg = bpm.NewPageWrite(PageType::kRaw);
    ASSERT_TRUE(wg.ok());
    pid = wg.value().Id();
    wg.value().GetPage().Payload()[0] = std::byte{42};
    wg.value().MarkDirty();
  }

  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < 50; ++i) {
        if ((t + i) % 5 == 0) {
          auto wg = bpm.FetchPageWrite(pid);
          ASSERT_TRUE(wg.ok());
          wg.value().GetPage().Payload()[1] = static_cast<std::byte>(i & 0xFF);
          wg.value().MarkDirty();
        } else {
          auto rg = bpm.FetchPageRead(pid);
          ASSERT_TRUE(rg.ok());
          EXPECT_EQ(rg.value().GetPage().Payload()[0], std::byte{42});
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  ASSERT_TRUE(bpm.FlushAllPages().ok());
}

TEST(TransactionLifecycleTest, FailedExplicitCommitReleasesTxnAndLocks) {
  TempDir dir("p4_fix_commit_cleanup");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto s1 = db.CreateSession();
  auto s2 = db.CreateSession();
  ASSERT_TRUE(s1->Execute("CREATE TABLE u (id BIGINT PRIMARY KEY, v INT)").ok());

  // Both begin before id=1 exists
  ASSERT_TRUE(s1->Execute("BEGIN").ok());
  ASSERT_TRUE(s2->Execute("BEGIN").ok());

  // s1 inserts id=1 and commits (releasing IndexKey lock)
  ASSERT_TRUE(s1->Execute("INSERT INTO u VALUES (1, 10)").ok());
  ASSERT_TRUE(s1->Execute("COMMIT").ok());

  // s2's snapshot doesn't see id=1, so s2's INSERT stages id=1, and s2's COMMIT fails on BTreeIndex!
  ASSERT_TRUE(s2->Execute("INSERT INTO u VALUES (1, 20)").ok());
  EXPECT_FALSE(s2->Execute("COMMIT").ok());
  EXPECT_FALSE(s2->HasActiveTransaction());
  EXPECT_EQ(db.TxnManager().ActiveTransactionCount(), 0U);
  EXPECT_EQ(db.Locks().GetStats().active_locks, 0U);
  EXPECT_EQ(db.Versions().GetStats().current_versions, 1U);

  // s2 can cleanly start a new transaction afterwards
  ASSERT_TRUE(s2->Execute("BEGIN").ok());
  ASSERT_TRUE(s2->Execute("INSERT INTO u VALUES (2, 30)").ok());
  ASSERT_TRUE(s2->Execute("COMMIT").ok());
}

TEST(TransactionLifecycleTest, SessionOutlivingDatabaseFailsSafelyWithoutUaf) {
  TempDir dir("p4_fix_lifetime");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto db = std::move(db_res.value());

  auto sess = db->CreateSession();
  ASSERT_TRUE(sess->Execute("CREATE TABLE t (id BIGINT PRIMARY KEY)").ok());
  ASSERT_TRUE(sess->Execute("BEGIN").ok());
  ASSERT_TRUE(sess->Execute("INSERT INTO t VALUES (1)").ok());

  // Destroy Database while Session is still alive
  db.reset();
  EXPECT_FALSE(sess->Execute("SELECT * FROM t").ok());
}

TEST(TransactionLifecycleTest, SnapshotIndexReaderNeverMissesRowDuringConcurrentKeyUpdates) {
  TempDir dir("p4_fix_idx_race");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  {
    auto setup = db.CreateSession();
    ASSERT_TRUE(setup->Execute("CREATE TABLE idx_t (id BIGINT PRIMARY KEY, k BIGINT UNIQUE)").ok());
    ASSERT_TRUE(setup->Execute("INSERT INTO idx_t VALUES (1, 100)").ok());
  }

  std::atomic<bool> stop{false};
  std::thread writer([&]() {
    auto ws = db.CreateSession();
    for (int i = 1; i <= 40; ++i) {
      ASSERT_TRUE(ws->Execute("UPDATE idx_t SET k = " + std::to_string(100 + i) + " WHERE id = 1")
                      .ok());
    }
    stop.store(true, std::memory_order_release);
  });

  auto rs = db.CreateSession();
  while (!stop.load(std::memory_order_acquire)) {
    ASSERT_TRUE(rs->Execute("BEGIN").ok());
    auto q = rs->Execute("SELECT id FROM idx_t WHERE k >= 100 AND k <= 200");
    ASSERT_TRUE(q.ok());
    EXPECT_EQ(q.value().rows.size(), 1U);
    ASSERT_TRUE(rs->Execute("COMMIT").ok());
  }
  writer.join();
}

}  // namespace
}  // namespace reltran::sql
