#include "reltran/sql_binder.hpp"
#include "reltran/sql_parser.hpp"
#include "reltran/storage_engine.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <limits>
#include <string>

namespace {

using namespace reltran;
using namespace reltran::sql;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_bind_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(SqlTypesTest, ThreeValuedLogicAndCheckedArithmetic) {
  // 3VL truth table
  EXPECT_EQ(TriAnd(TriBool::kFalse, TriBool::kUnknown), TriBool::kFalse);
  EXPECT_EQ(TriAnd(TriBool::kTrue, TriBool::kUnknown), TriBool::kUnknown);
  EXPECT_EQ(TriOr(TriBool::kTrue, TriBool::kUnknown), TriBool::kTrue);
  EXPECT_EQ(TriOr(TriBool::kFalse, TriBool::kUnknown), TriBool::kUnknown);
  EXPECT_EQ(TriNot(TriBool::kUnknown), TriBool::kUnknown);
  EXPECT_FALSE(IsTrue(TriBool::kUnknown));

  // NULL comparison yields NULL (UNKNOWN)
  const auto cmp = EvalBinaryValue(BinaryOp::kEq, Value::Int64(1), Value::Null());
  ASSERT_TRUE(cmp.ok());
  EXPECT_TRUE(cmp.value().IsNull());

  // Overflow and division by zero are rejected safely
  EXPECT_EQ(EvalBinaryValue(BinaryOp::kDiv, Value::Int64(10), Value::Int64(0)).error().code(),
            ErrorCode::kInvalidArgument);
  EXPECT_EQ(EvalBinaryValue(BinaryOp::kAdd, Value::Int64(std::numeric_limits<std::int64_t>::max()),
                            Value::Int64(1))
                .error()
                .code(),
            ErrorCode::kOverflow);

  // NaN -> INT64 cast rejected
  EXPECT_EQ(CastValue(Value::Float64(std::numeric_limits<double>::quiet_NaN()), ColumnType::kInt64)
                .error()
                .code(),
            ErrorCode::kOutOfRange);
}

TEST(SqlBinderTest, ResolvesQualifiedColumnsWildcardsAndDetectsErrors) {
  ScopedTempDb db{MakeTempDbPath("binder")};
  auto engine = StorageEngine::Create(db.path, kDefaultPageSize, 32).value();

  ASSERT_TRUE(engine
                  ->CreateTable("employees",
                                Schema({Column{"id", ColumnType::kInt64, false, 0},
                                        Column{"dept_id", ColumnType::kInt64, true, 0},
                                        Column{"name", ColumnType::kVarchar, false, 64}}))
                  .ok());
  ASSERT_TRUE(engine
                  ->CreateTable("departments",
                                Schema({Column{"id", ColumnType::kInt64, false, 0},
                                        Column{"name", ColumnType::kVarchar, false, 64}}))
                  .ok());

  // Valid JOIN with qualified columns, alias, wildcard, ORDER BY alias
  {
    auto ast = ParseStatement(
        "SELECT e.*, d.name AS dept_name, COUNT(*) AS cnt "
        "FROM employees e INNER JOIN departments d ON e.dept_id = d.id "
        "GROUP BY e.id, e.dept_id, e.name, d.name "
        "ORDER BY dept_name DESC;");
    ASSERT_TRUE(ast.ok());
    auto bound = BindStatement(*ast.value(), engine->GetCatalog());
    ASSERT_TRUE(bound.ok()) << bound.error().ToString();
    const auto& sel = std::get<BoundSelect>(bound.value()->node);
    EXPECT_EQ(sel.projections.size(), 5U);  // 3 from e.* + dept_name + cnt
    EXPECT_TRUE(sel.has_aggregates);
  }

  // Ambiguous unqualified column 'id' in join
  {
    auto ast = ParseStatement(
        "SELECT id FROM employees e INNER JOIN departments d ON e.dept_id = d.id;");
    ASSERT_TRUE(ast.ok());
    EXPECT_FALSE(BindStatement(*ast.value(), engine->GetCatalog()).ok());
  }

  // Aggregate in WHERE is forbidden
  {
    auto ast = ParseStatement("SELECT id FROM employees WHERE COUNT(*) > 1;");
    ASSERT_TRUE(ast.ok());
    EXPECT_FALSE(BindStatement(*ast.value(), engine->GetCatalog()).ok());
  }

  // Non-grouped column in SELECT with aggregate is forbidden
  {
    auto ast = ParseStatement("SELECT name, COUNT(*) FROM employees;");
    ASSERT_TRUE(ast.ok());
    EXPECT_FALSE(BindStatement(*ast.value(), engine->GetCatalog()).ok());
  }

  // Type mismatch in WHERE
  {
    auto ast = ParseStatement("SELECT id FROM employees WHERE name + 1 > 0;");
    ASSERT_TRUE(ast.ok());
    EXPECT_FALSE(BindStatement(*ast.value(), engine->GetCatalog()).ok());
  }
}

}  // namespace
