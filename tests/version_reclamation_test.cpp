#include "reltran/database.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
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

TEST(VersionReclamationTest, PreservesVersionsForLongLivedSnapshotAndReclaimsAfterCommit) {
  TempDir dir("p4_m7_gc");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  auto sa = db.CreateSession();
  auto sb = db.CreateSession();

  ASSERT_TRUE(sa->Execute("CREATE TABLE items (id BIGINT PRIMARY KEY, val INT)").ok());
  ASSERT_TRUE(sa->Execute("INSERT INTO items VALUES (1, 10)").ok());

  // Long-lived snapshot in sa sees val=10
  ASSERT_TRUE(sa->Execute("BEGIN").ok());
  auto r_init = sa->Execute("SELECT val FROM items WHERE id = 1");
  ASSERT_TRUE(r_init.ok());
  EXPECT_EQ(r_init.value().rows[0][0].AsInt32(), 10);

  // sb updates row 1 20 times
  for (int i = 1; i <= 20; ++i) {
    ASSERT_TRUE(
        sb->Execute("UPDATE items SET val = " + std::to_string(10 + i) + " WHERE id = 1").ok());
  }

  // Reclaim while sa is still active: sa's version (val=10) MUST be preserved,
  // while intermediate versions between sa's snapshot and latest can be reclaimed!
  (void)db.ReclaimObsoleteVersions();
  auto r_still = sa->Execute("SELECT val FROM items WHERE id = 1");
  ASSERT_TRUE(r_still.ok());
  EXPECT_EQ(r_still.value().rows[0][0].AsInt32(), 10);
  ASSERT_TRUE(sa->Execute("COMMIT").ok());

  // Now that sa committed, all obsolete historical versions are reclaimed
  const std::size_t reclaimed = db.ReclaimObsoleteVersions();
  EXPECT_GE(reclaimed, 1U);
  const auto stats = db.GetStats();
  EXPECT_EQ(stats.active_transactions, 0U);
  EXPECT_EQ(stats.current_version_count, 1U);
  EXPECT_GE(stats.reclaimed_version_count, 20U);

  auto r_final = sa->Execute("SELECT val FROM items WHERE id = 1");
  ASSERT_TRUE(r_final.ok());
  EXPECT_EQ(r_final.value().rows[0][0].AsInt32(), 30);
}

TEST(VersionReclamationTest, SeededMultiThreadedStressMatchesReferenceModelAndPersists) {
  TempDir dir("p4_m7_stress");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());

  {
    auto setup = db_res.value()->CreateSession();
    ASSERT_TRUE(setup->Execute("CREATE TABLE kv (id BIGINT PRIMARY KEY, val INT)").ok());
  }

  constexpr std::uint32_t kSeed = 20261228U;
  constexpr int kThreads = 4;
  constexpr int kOpsPerThread = 50;
  constexpr int kKeySpace = 20;

  std::mutex ref_mutex;
  std::map<std::int64_t, std::int32_t> ref_model;

  std::vector<std::thread> workers;
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      std::mt19937 rng(kSeed + static_cast<std::uint32_t>(t));
      std::uniform_int_distribution<int> key_dist(1, kKeySpace);
      std::uniform_int_distribution<int> op_dist(0, 9);
      auto sess = db_res.value()->CreateSession();

      for (int op = 0; op < kOpsPerThread; ++op) {
        const std::int64_t k = key_dist(rng);
        const int kind = op_dist(rng);
        if (kind < 3) {
          // Insert
          const std::int32_t v = t * 1000 + op;
          if (sess->Execute("INSERT INTO kv VALUES (" + std::to_string(k) + ", " +
                            std::to_string(v) + ")")
                  .ok()) {
            std::lock_guard<std::mutex> lk(ref_mutex);
            ref_model[k] = v;
          }
        } else if (kind < 7) {
          // Update
          const std::int32_t v = t * 1000 + op;
          auto res = sess->Execute("UPDATE kv SET val = " + std::to_string(v) +
                                   " WHERE id = " + std::to_string(k));
          if (res.ok() && res.value().affected_rows > 0) {
            std::lock_guard<std::mutex> lk(ref_mutex);
            ref_model[k] = v;
          }
        } else if (kind < 9) {
          // Read
          EXPECT_TRUE(sess->Execute("SELECT val FROM kv WHERE id = " + std::to_string(k)).ok());
        } else {
          // Delete
          auto res = sess->Execute("DELETE FROM kv WHERE id = " + std::to_string(k));
          if (res.ok() && res.value().affected_rows > 0) {
            std::lock_guard<std::mutex> lk(ref_mutex);
            ref_model.erase(k);
          }
        }
        if (op % 20 == 0) {
          (void)db_res.value()->ReclaimObsoleteVersions();
        }
      }
    });
  }
  for (auto& w : workers) w.join();

  (void)db_res.value()->ReclaimObsoleteVersions();
  auto check = db_res.value()->CreateSession();
  auto rows = check->Execute("SELECT id, val FROM kv ORDER BY id");
  ASSERT_TRUE(rows.ok());
  ASSERT_EQ(rows.value().rows.size(), ref_model.size());
  std::size_t idx = 0;
  for (const auto& [k, v] : ref_model) {
    EXPECT_EQ(rows.value().rows[idx][0].AsInt64(), k);
    EXPECT_EQ(rows.value().rows[idx][1].AsInt32(), v);
    ++idx;
  }

  // Clean shutdown and reopen
  ASSERT_TRUE(db_res.value()->Flush().ok());
  ASSERT_TRUE(db_res.value()->Close().ok());
  auto reopened = Database::Open(dir.DbPath());
  ASSERT_TRUE(reopened.ok());
  auto rows2 = reopened.value()->Execute("SELECT id, val FROM kv ORDER BY id");
  ASSERT_TRUE(rows2.ok());
  EXPECT_EQ(rows2.value().rows.size(), ref_model.size());
}

}  // namespace
}  // namespace reltran::sql
