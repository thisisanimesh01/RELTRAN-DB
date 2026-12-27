#include "reltran/database.hpp"
#include "reltran/query_planner.hpp"
#include "reltran/sql_binder.hpp"
#include "reltran/sql_parser.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <string>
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

bool ContainsOperator(const PhysicalPlanNode& node, PhysicalPlanKind kind) {
  if (node.kind == kind) return true;
  for (const auto& c : node.children) {
    if (ContainsOperator(c, kind)) return true;
  }
  return false;
}

std::vector<std::vector<Value>> ExecuteWithPlanMode(Database& db,
                                                    std::string_view sql,
                                                    bool optimize) {
  auto ast = ParseStatement(sql);
  EXPECT_TRUE(ast.ok()) << ast.error().message();
  auto bound = BindStatement(*ast.value(), db.Engine().GetCatalog());
  EXPECT_TRUE(bound.ok()) << bound.error().message();
  const auto& sel = std::get<BoundSelect>(bound.value()->node);
  auto plan = BuildQueryPlan(sel, db.Engine(), optimize);
  EXPECT_TRUE(plan.ok()) << plan.error().message();
  ExecutionContext ctx{db.Engine(), QueryLimits{}, false};
  auto op = BuildPhysicalOperators(plan.value().physical_root, ctx);
  EXPECT_TRUE(op.ok()) << op.error().message();
  EXPECT_TRUE(op.value()->Init().ok());
  std::vector<std::vector<Value>> rows;
  while (true) {
    auto nxt = op.value()->Next();
    EXPECT_TRUE(nxt.ok());
    if (!nxt.value().has_value()) break;
    rows.push_back(std::move(nxt.value()->values));
  }
  op.value()->Close();
  return rows;
}

TEST(SqlOptimizerTest, ConstantFoldingAndScanElimination) {
  TempDir dir("opt_fold");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  ASSERT_TRUE(db.Execute("CREATE TABLE items (id BIGINT PRIMARY KEY, price DOUBLE)").ok());
  ASSERT_TRUE(db.Execute("INSERT INTO items VALUES (1, 10.0), (2, 20.0), (3, 30.0)").ok());

  // Provably false WHERE -> EmptyPlan
  {
    auto ast = ParseStatement("SELECT id FROM items WHERE 1 + 1 = 3");
    ASSERT_TRUE(ast.ok());
    auto bound = BindStatement(*ast.value(), db.Engine().GetCatalog());
    ASSERT_TRUE(bound.ok());
    auto plan = BuildQueryPlan(std::get<BoundSelect>(bound.value()->node), db.Engine(), true);
    ASSERT_TRUE(plan.ok());
    EXPECT_TRUE(ContainsOperator(plan.value().physical_root, PhysicalPlanKind::kEmpty));
    EXPECT_FALSE(ContainsOperator(plan.value().physical_root, PhysicalPlanKind::kSeqScan));

    auto res = db.Execute("SELECT id FROM items WHERE 1 + 1 = 3");
    ASSERT_TRUE(res.ok());
    EXPECT_TRUE(res.value().rows.empty());
  }

  // Provably true WHERE -> Filter eliminated
  {
    auto ast = ParseStatement("SELECT id FROM items WHERE 2 * 3 = 6");
    ASSERT_TRUE(ast.ok());
    auto bound = BindStatement(*ast.value(), db.Engine().GetCatalog());
    ASSERT_TRUE(bound.ok());
    auto plan = BuildQueryPlan(std::get<BoundSelect>(bound.value()->node), db.Engine(), true);
    ASSERT_TRUE(plan.ok());
    EXPECT_FALSE(ContainsOperator(plan.value().physical_root, PhysicalPlanKind::kFilter));
    auto res = db.Execute("SELECT id FROM items WHERE 2 * 3 = 6");
    ASSERT_TRUE(res.ok());
    EXPECT_EQ(res.value().rows.size(), 3U);
  }
}

TEST(SqlOptimizerTest, IndexPointAndRangeSelection) {
  TempDir dir("opt_idx");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  ASSERT_TRUE(db.Execute("CREATE TABLE users (id BIGINT PRIMARY KEY, age INT, name VARCHAR(50))").ok());
  ASSERT_TRUE(db.Execute("CREATE INDEX idx_users_age ON users(age)").ok());
  ASSERT_TRUE(
      db.Execute("INSERT INTO users VALUES (1, 20, 'A'), (2, 30, 'B'), (3, 40, 'C'), (4, 50, 'D')")
          .ok());

  // Point lookup on PK
  {
    auto ast = ParseStatement("SELECT name FROM users WHERE id = 2");
    ASSERT_TRUE(ast.ok());
    auto bound = BindStatement(*ast.value(), db.Engine().GetCatalog());
    ASSERT_TRUE(bound.ok());
    auto plan = BuildQueryPlan(std::get<BoundSelect>(bound.value()->node), db.Engine(), true);
    ASSERT_TRUE(plan.ok());
    EXPECT_TRUE(ContainsOperator(plan.value().physical_root, PhysicalPlanKind::kIndexPointScan));
    EXPECT_EQ(ExecuteWithPlanMode(db, "SELECT name FROM users WHERE id = 2", true),
              ExecuteWithPlanMode(db, "SELECT name FROM users WHERE id = 2", false));
  }

  // Range lookup on secondary INT32 index
  {
    const std::string q = "SELECT id FROM users WHERE age >= 30 AND age < 50 ORDER BY id";
    auto ast = ParseStatement(q);
    ASSERT_TRUE(ast.ok());
    auto bound = BindStatement(*ast.value(), db.Engine().GetCatalog());
    ASSERT_TRUE(bound.ok());
    auto plan = BuildQueryPlan(std::get<BoundSelect>(bound.value()->node), db.Engine(), true);
    ASSERT_TRUE(plan.ok());
    EXPECT_TRUE(ContainsOperator(plan.value().physical_root, PhysicalPlanKind::kIndexRangeScan));
    auto opt_rows = ExecuteWithPlanMode(db, q, true);
    auto unopt_rows = ExecuteWithPlanMode(db, q, false);
    EXPECT_EQ(opt_rows, unopt_rows);
    ASSERT_EQ(opt_rows.size(), 2U);
    EXPECT_EQ(opt_rows[0][0].AsInt64(), 2);
    EXPECT_EQ(opt_rows[1][0].AsInt64(), 3);
  }
}

TEST(SqlOptimizerTest, HashJoinSelectionAndInnerJoinOrderingEquivalence) {
  TempDir dir("opt_join");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  ASSERT_TRUE(db.Execute("CREATE TABLE big_t (id BIGINT PRIMARY KEY, k BIGINT, v INT)").ok());
  ASSERT_TRUE(db.Execute("CREATE TABLE small_t (k BIGINT PRIMARY KEY, label VARCHAR(20))").ok());

  for (int i = 1; i <= 50; ++i) {
    ASSERT_TRUE(db.Execute("INSERT INTO big_t VALUES (" + std::to_string(i) + ", " +
                           std::to_string((i % 5) + 1) + ", " + std::to_string(i * 10) + ")")
                    .ok());
  }
  ASSERT_TRUE(db.Execute("INSERT INTO small_t VALUES (1, 'one'), (2, 'two'), (3, 'three')").ok());

  const std::string q =
      "SELECT b.id, s.label FROM big_t b INNER JOIN small_t s ON b.k = s.k "
      "WHERE b.v >= 100 ORDER BY b.id";
  auto ast = ParseStatement(q);
  ASSERT_TRUE(ast.ok());
  auto bound = BindStatement(*ast.value(), db.Engine().GetCatalog());
  ASSERT_TRUE(bound.ok());
  auto plan = BuildQueryPlan(std::get<BoundSelect>(bound.value()->node), db.Engine(), true);
  ASSERT_TRUE(plan.ok());
  EXPECT_TRUE(ContainsOperator(plan.value().physical_root, PhysicalPlanKind::kHashJoin));

  auto opt_rows = ExecuteWithPlanMode(db, q, true);
  auto unopt_rows = ExecuteWithPlanMode(db, q, false);
  EXPECT_EQ(opt_rows, unopt_rows);
  EXPECT_FALSE(opt_rows.empty());
}

TEST(SqlOptimizerTest, OuterJoinPredicatePushdownSafety) {
  TempDir dir("opt_outer");
  auto db_res = Database::Create(dir.DbPath());
  ASSERT_TRUE(db_res.ok());
  auto& db = *db_res.value();

  ASSERT_TRUE(db.Execute("CREATE TABLE l (id BIGINT PRIMARY KEY)").ok());
  ASSERT_TRUE(db.Execute("CREATE TABLE r (id BIGINT PRIMARY KEY, tag INT)").ok());
  ASSERT_TRUE(db.Execute("INSERT INTO l VALUES (1), (2)").ok());
  ASSERT_TRUE(db.Execute("INSERT INTO r VALUES (1, 10)").ok());

  // WHERE r.tag IS NULL must NOT be pushed below LEFT JOIN
  const std::string q1 =
      "SELECT l.id, r.tag FROM l LEFT JOIN r ON l.id = r.id WHERE r.tag IS NULL ORDER BY l.id";
  EXPECT_EQ(ExecuteWithPlanMode(db, q1, true), ExecuteWithPlanMode(db, q1, false));
  auto r1 = ExecuteWithPlanMode(db, q1, true);
  ASSERT_EQ(r1.size(), 1U);
  EXPECT_EQ(r1[0][0].AsInt64(), 2);

  // WHERE r.tag = 10 filters out NULL-extended rows
  const std::string q2 =
      "SELECT l.id, r.tag FROM l LEFT JOIN r ON l.id = r.id WHERE r.tag = 10 ORDER BY l.id";
  EXPECT_EQ(ExecuteWithPlanMode(db, q2, true), ExecuteWithPlanMode(db, q2, false));
  auto r2 = ExecuteWithPlanMode(db, q2, true);
  ASSERT_EQ(r2.size(), 1U);
  EXPECT_EQ(r2[0][0].AsInt64(), 1);
}

}  // namespace
}  // namespace reltran::sql
