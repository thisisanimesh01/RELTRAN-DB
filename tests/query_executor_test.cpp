#include "reltran/database.hpp"
#include "reltran/query_executor.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>

namespace {

using namespace reltran;
using namespace reltran::sql;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_exec_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(QueryExecutorTest, ExecutesSeqScanFilterProjectionDistinctLimitOffset) {
  ScopedTempDb db{MakeTempDbPath("select")};
  auto d = Database::Create(db.path, 1024, 64);
  ASSERT_TRUE(d.ok());
  auto& session = *d.value();

  ASSERT_TRUE(session
                  .Execute("CREATE TABLE items ("
                           "  id BIGINT PRIMARY KEY,"
                           "  cat INT NOT NULL,"
                           "  label VARCHAR(64)"
                           ");")
                  .ok());
  ASSERT_TRUE(session
                  .Execute("INSERT INTO items VALUES "
                           "(1, 10, 'a'), (2, 20, 'b'), (3, 10, 'c'), "
                           "(4, 30, NULL), (5, 20, 'e'), (6, 40, 'f');")
                  .ok());

  // Constant projection without FROM
  {
    auto res = session.Execute("SELECT 1 + 2 * 3 AS val, UPPER('ok') AS txt;");
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().rows.size(), 1U);
    EXPECT_EQ(res.value().rows[0][0].AsInt64(), 7);
    EXPECT_EQ(res.value().rows[0][1].AsVarchar(), "OK");
  }

  // Filter with 3VL (NULL rows excluded by label IS NOT NULL / comparison)
  {
    auto res = session.Execute("SELECT id, label FROM items WHERE cat >= 20 AND label IS NOT NULL;");
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().rows.size(), 3U);
  }

  // DISTINCT + LIMIT + OFFSET
  {
    auto res = session.Execute("SELECT DISTINCT cat FROM items LIMIT 2 OFFSET 1;");
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().rows.size(), 2U);
  }
}

TEST(QueryExecutorTest, IndexPointAndRangeScanOperators) {
  ScopedTempDb db{MakeTempDbPath("idxscan")};
  auto d = Database::Create(db.path, 1024, 64);
  ASSERT_TRUE(d.ok());
  auto& session = *d.value();

  ASSERT_TRUE(session.Execute("CREATE TABLE nums (id BIGINT PRIMARY KEY, val INT);").ok());
  ASSERT_TRUE(session
                  .Execute("INSERT INTO nums VALUES (10, 100), (20, 200), (30, 300), (40, 400);")
                  .ok());

  const auto tmeta = session.Engine().GetCatalog().GetTable("nums").value();
  const auto imeta = session.Engine().GetCatalog().GetIndex("__pk_nums_id").value();

  ExecutionContext ctx{session.Engine(), QueryLimits{}, true};

  // Point scan
  {
    IndexPointScanExecutor pt(ctx, tmeta, imeta, 20);
    ASSERT_TRUE(pt.Init().ok());
    auto r1 = pt.Next();
    ASSERT_TRUE(r1.ok() && r1.value().has_value());
    EXPECT_EQ(r1.value()->values[1].AsInt32(), 200);
    auto r2 = pt.Next();
    ASSERT_TRUE(r2.ok() && !r2.value().has_value());
    pt.Close();
  }

  // Range scan (20, 40] -> 30, 40
  {
    IndexRangeScanExecutor rng(ctx, tmeta, imeta, 20, 40, false, true);
    ASSERT_TRUE(rng.Init().ok());
    std::vector<std::int64_t> ids;
    while (true) {
      auto nxt = rng.Next();
      ASSERT_TRUE(nxt.ok());
      if (!nxt.value().has_value()) break;
      ids.push_back(nxt.value()->values[0].AsInt64());
    }
    rng.Close();
    ASSERT_EQ(ids.size(), 2U);
    EXPECT_EQ(ids[0], 30);
    EXPECT_EQ(ids[1], 40);
  }
}

}  // namespace
