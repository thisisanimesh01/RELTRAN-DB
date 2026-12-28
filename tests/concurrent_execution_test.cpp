#include "reltran/database.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <barrier>
#include <filesystem>
#include <random>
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

TEST(ConcurrentExecutionTest, MultiSessionTransactionDemoSequence) {
  TempDir dir("p4_m6_demo");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto sa = db.CreateSession();
  auto sb = db.CreateSession();

  ASSERT_TRUE(sa->Execute("CREATE TABLE accounts (id BIGINT PRIMARY KEY, balance INT)").ok());
  ASSERT_TRUE(sa->Execute("INSERT INTO accounts VALUES (1, 100)").ok());

  ASSERT_TRUE(sa->Execute("BEGIN").ok());
  auto a1 = sa->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(a1.ok());
  EXPECT_EQ(a1.value().rows[0][0].AsInt32(), 100);

  ASSERT_TRUE(sb->Execute("BEGIN").ok());
  ASSERT_TRUE(sb->Execute("UPDATE accounts SET balance = 200 WHERE id = 1").ok());
  ASSERT_TRUE(sb->Execute("COMMIT").ok());

  // Session A retains original snapshot
  auto a2 = sa->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(a2.ok());
  EXPECT_EQ(a2.value().rows[0][0].AsInt32(), 100);
  ASSERT_TRUE(sa->Execute("COMMIT").ok());

  // New transaction in Session A sees 200
  ASSERT_TRUE(sa->Execute("BEGIN").ok());
  auto a3 = sa->Execute("SELECT balance FROM accounts WHERE id = 1");
  ASSERT_TRUE(a3.ok());
  EXPECT_EQ(a3.value().rows[0][0].AsInt32(), 200);
  ASSERT_TRUE(sa->Execute("COMMIT").ok());
}

TEST(ConcurrentExecutionTest, PartitionedNonConflictingWritersAndLongLivedReader) {
  TempDir dir("p4_m6_part");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  constexpr int kThreads = 4;
  constexpr int kRowsPerThread = 25;
  {
    auto setup = db.CreateSession();
    ASSERT_TRUE(setup->Execute("CREATE TABLE kv (id BIGINT PRIMARY KEY, val INT)").ok());
    for (int i = 1; i <= kThreads * kRowsPerThread; ++i) {
      ASSERT_TRUE(setup->Execute("INSERT INTO kv VALUES (" + std::to_string(i) + ", 1)").ok());
    }
  }

  // Long-lived snapshot reader starts before writers
  auto long_reader = db.CreateSession();
  ASSERT_TRUE(long_reader->Execute("BEGIN").ok());
  auto initial_sum = long_reader->Execute("SELECT SUM(val) FROM kv");
  ASSERT_TRUE(initial_sum.ok());
  EXPECT_EQ(initial_sum.value().rows[0][0].AsInt64(), kThreads * kRowsPerThread);

  std::vector<std::thread> workers;
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      auto sess = db.CreateSession();
      const int start_id = t * kRowsPerThread + 1;
      for (int i = 0; i < kRowsPerThread; ++i) {
        ASSERT_TRUE(sess->Execute("UPDATE kv SET val = val + 5 WHERE id = " +
                                  std::to_string(start_id + i))
                        .ok());
      }
    });
  }
  for (auto& w : workers) w.join();

  // Long-lived snapshot reader still sees initial sum
  auto snap_sum = long_reader->Execute("SELECT SUM(val) FROM kv");
  ASSERT_TRUE(snap_sum.ok());
  EXPECT_EQ(snap_sum.value().rows[0][0].AsInt64(), kThreads * kRowsPerThread);
  ASSERT_TRUE(long_reader->Execute("COMMIT").ok());

  // Fresh reader sees all updates
  auto fresh = db.CreateSession();
  auto final_sum = fresh->Execute("SELECT SUM(val) FROM kv");
  ASSERT_TRUE(final_sum.ok());
  EXPECT_EQ(final_sum.value().rows[0][0].AsInt64(), kThreads * kRowsPerThread * 6);
}

TEST(ConcurrentExecutionTest, MixedReadWriteWithConflictsPreservesInvariants) {
  TempDir dir("p4_m6_mixed");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  constexpr int kNumAccounts = 16;
  constexpr int kInitBalance = 1000;
  {
    auto setup = db.CreateSession();
    ASSERT_TRUE(setup->Execute("CREATE TABLE bank (id BIGINT PRIMARY KEY, bal INT)").ok());
    for (int i = 1; i <= kNumAccounts; ++i) {
      ASSERT_TRUE(setup->Execute("INSERT INTO bank VALUES (" + std::to_string(i) + ", " +
                                 std::to_string(kInitBalance) + ")")
                      .ok());
    }
  }

  constexpr int kWorkers = 8;
  constexpr int kOpsPerWorker = 30;
  std::atomic<int> total_commits{0};
  std::atomic<int> total_conflicts{0};

  std::vector<std::thread> threads;
  for (int t = 0; t < kWorkers; ++t) {
    threads.emplace_back([&, t]() {
      std::mt19937 rng(static_cast<std::uint32_t>(42 + t));
      std::uniform_int_distribution<int> acct_dist(1, kNumAccounts);
      auto sess = db.CreateSession();

      for (int op = 0; op < kOpsPerWorker; ++op) {
        if (op % 3 != 0) {
          // Read-only transaction checks total invariant or point lookup
          auto r = sess->Execute("SELECT bal FROM bank WHERE id = " +
                                 std::to_string(acct_dist(rng)));
          EXPECT_TRUE(r.ok()) << r.error().message();
        } else {
          // Transfer 10 between two accounts in an explicit transaction
          const int a = acct_dist(rng);
          int b = acct_dist(rng);
          if (a == b) b = (a % kNumAccounts) + 1;
          if (!sess->Execute("BEGIN").ok()) continue;
          auto s1 = sess->Execute("UPDATE bank SET bal = bal - 10 WHERE id = " + std::to_string(a));
          if (!s1.ok()) {
            (void)sess->Execute("ROLLBACK");
            ++total_conflicts;
            continue;
          }
          auto s2 = sess->Execute("UPDATE bank SET bal = bal + 10 WHERE id = " + std::to_string(b));
          if (!s2.ok()) {
            (void)sess->Execute("ROLLBACK");
            ++total_conflicts;
            continue;
          }
          if (sess->Execute("COMMIT").ok()) {
            ++total_commits;
          } else {
            (void)sess->Execute("ROLLBACK");
            ++total_conflicts;
          }
        }
      }
    });
  }
  for (auto& th : threads) th.join();

  auto check = db.CreateSession();
  auto sum_res = check->Execute("SELECT SUM(bal) FROM bank");
  ASSERT_TRUE(sum_res.ok());
  EXPECT_EQ(sum_res.value().rows[0][0].AsInt64(),
            static_cast<std::int64_t>(kNumAccounts) * kInitBalance);
  EXPECT_GT(total_commits.load(), 0);
}

}  // namespace
}  // namespace reltran::sql
