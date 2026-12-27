#include "reltran/database.hpp"
#include "reltran/query_operators_ext.hpp"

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
         (std::string("reltran_jagg_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(SqlJoinsAggTest, InnerLeftJoinsGroupByHavingAndOrderBy) {
  ScopedTempDb db{MakeTempDbPath("jagg")};
  auto d = Database::Create(db.path, 1024, 64);
  ASSERT_TRUE(d.ok());
  auto& session = *d.value();

  ASSERT_TRUE(session.Execute("CREATE TABLE departments (id BIGINT PRIMARY KEY, name VARCHAR(100));").ok());
  ASSERT_TRUE(session
                  .Execute("CREATE TABLE employees ("
                           "  id BIGINT PRIMARY KEY,"
                           "  department_id BIGINT,"
                           "  name VARCHAR(100),"
                           "  salary DOUBLE"
                           ");")
                  .ok());

  ASSERT_TRUE(session.Execute("INSERT INTO departments VALUES (1, 'Engineering'), (2, 'Research'), (3, 'HR');").ok());
  ASSERT_TRUE(session
                  .Execute("INSERT INTO employees VALUES "
                           "(1, 1, 'Alice', 75000),"
                           "(2, 1, 'Bob', 85000),"
                           "(3, 2, 'Charlie', 90000),"
                           "(4, NULL, 'Dana', 60000);")
                  .ok());

  // INNER JOIN + GROUP BY + COUNT(*) + AVG + ORDER BY DESC
  {
    auto res = session.Execute(
        "SELECT d.name, COUNT(*) AS employee_count, AVG(e.salary) AS average_salary "
        "FROM employees e "
        "INNER JOIN departments d ON e.department_id = d.id "
        "GROUP BY d.name "
        "ORDER BY average_salary DESC;");
    ASSERT_TRUE(res.ok()) << res.error().ToString();
    ASSERT_EQ(res.value().rows.size(), 2U);
    EXPECT_EQ(res.value().rows[0][0].AsVarchar(), "Research");
    EXPECT_EQ(res.value().rows[0][1].AsInt64(), 1);
    EXPECT_DOUBLE_EQ(res.value().rows[0][2].AsFloat64(), 90000.0);

    EXPECT_EQ(res.value().rows[1][0].AsVarchar(), "Engineering");
    EXPECT_EQ(res.value().rows[1][1].AsInt64(), 2);
    EXPECT_DOUBLE_EQ(res.value().rows[1][2].AsFloat64(), 80000.0);
  }

  // LEFT JOIN preserves Dana with NULL department name
  {
    auto res = session.Execute(
        "SELECT e.name, d.name AS dept_name "
        "FROM employees e LEFT JOIN departments d ON e.department_id = d.id "
        "ORDER BY e.id ASC;");
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().rows.size(), 4U);
    EXPECT_EQ(res.value().rows[3][0].AsVarchar(), "Dana");
    EXPECT_TRUE(res.value().rows[3][1].IsNull());
  }

  // HAVING filters groups
  {
    auto res = session.Execute(
        "SELECT d.name, COUNT(*) AS cnt "
        "FROM employees e INNER JOIN departments d ON e.department_id = d.id "
        "GROUP BY d.name HAVING COUNT(*) > 1;");
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().rows.size(), 1U);
    EXPECT_EQ(res.value().rows[0][0].AsVarchar(), "Engineering");
  }

  // Empty table aggregates
  {
    ASSERT_TRUE(session.Execute("CREATE TABLE empty_t (x INT);").ok());
    auto res = session.Execute("SELECT COUNT(*), COUNT(x), SUM(x), MIN(x), MAX(x) FROM empty_t;");
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().rows.size(), 1U);
    EXPECT_EQ(res.value().rows[0][0].AsInt64(), 0);
    EXPECT_EQ(res.value().rows[0][1].AsInt64(), 0);
    EXPECT_TRUE(res.value().rows[0][2].IsNull());
    EXPECT_TRUE(res.value().rows[0][3].IsNull());
    EXPECT_TRUE(res.value().rows[0][4].IsNull());
  }
}

TEST(SqlJoinsAggTest, HashJoinHandlesDuplicatesAndNullKeys) {
  ScopedTempDb db{MakeTempDbPath("hashjoin")};
  auto d = Database::Create(db.path, 1024, 64);
  ASSERT_TRUE(d.ok());
  auto& session = *d.value();

  ASSERT_TRUE(session.Execute("CREATE TABLE l (k INT, v VARCHAR(20));").ok());
  ASSERT_TRUE(session.Execute("CREATE TABLE r (k INT, w VARCHAR(20));").ok());
  ASSERT_TRUE(session.Execute("INSERT INTO l VALUES (1, 'a'), (1, 'b'), (2, 'c'), (NULL, 'n');").ok());
  ASSERT_TRUE(session.Execute("INSERT INTO r VALUES (1, 'x'), (1, 'y'), (NULL, 'z');").ok());

  const auto lt = session.Engine().GetCatalog().GetTable("l").value();
  const auto rt = session.Engine().GetCatalog().GetTable("r").value();

  ExecutionContext ctx{session.Engine(), QueryLimits{}, false};
  auto l_key = std::make_unique<BoundExpr>();
  l_key->result_type = ColumnType::kInt32;
  l_key->node = BoundColumnRef{"l", "k", 0, ColumnType::kInt32};

  auto r_key = std::make_unique<BoundExpr>();
  r_key->result_type = ColumnType::kInt32;
  r_key->node = BoundColumnRef{"r", "k", 0, ColumnType::kInt32};

  HashJoinExecutor hj(ctx, std::make_unique<SeqScanExecutor>(ctx, lt),
                      std::make_unique<SeqScanExecutor>(ctx, rt), JoinType::kLeft, 2,
                      std::move(l_key), std::move(r_key));
  ASSERT_TRUE(hj.Init().ok());
  std::size_t count = 0;
  while (true) {
    auto nxt = hj.Next();
    ASSERT_TRUE(nxt.ok());
    if (!nxt.value().has_value()) break;
    ++count;
  }
  hj.Close();
  // (1,'a')x2 + (1,'b')x2 + (2,'c')x1(NULL) + (NULL,'n')x1(NULL) = 6 rows!
  EXPECT_EQ(count, 6U);
}

}  // namespace
