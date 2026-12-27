#include "reltran/sql_parser.hpp"

#include <gtest/gtest.h>

#include <string>

namespace {

using namespace reltran::sql;

TEST(SqlLexerTest, TokenizesLiteralsEscapedQuotesAndComments) {
  const std::string sql =
      "-- leading comment\n"
      "SELECT \"col\"\"1\", 'it''s ok', 42, 3.14e-1, TRUE, NULL /* block */ FROM t;";
  const auto res = Tokenize(sql);
  ASSERT_TRUE(res.ok());
  const auto& toks = res.value();
  ASSERT_GE(toks.size(), 15U);
  EXPECT_EQ(toks[0].type, TokenType::kSelect);
  EXPECT_EQ(toks[1].type, TokenType::kQuotedIdentifier);
  EXPECT_EQ(toks[1].text, "col\"1");
  EXPECT_EQ(toks[3].type, TokenType::kStringLiteral);
  EXPECT_EQ(toks[3].text, "it's ok");
  EXPECT_EQ(toks[5].type, TokenType::kIntLiteral);
  EXPECT_EQ(toks[7].type, TokenType::kFloatLiteral);
  EXPECT_EQ(toks[9].type, TokenType::kTrue);
  EXPECT_EQ(toks[11].type, TokenType::kNull);
  EXPECT_EQ(toks[12].type, TokenType::kFrom);
}

TEST(SqlParserTest, ParsesDdlDmlAndComplexSelect) {
  const auto create_res = ParseStatement(
      "CREATE TABLE employees ("
      "  id BIGINT PRIMARY KEY,"
      "  department_id BIGINT NOT NULL,"
      "  name VARCHAR(100) UNIQUE,"
      "  salary DOUBLE"
      ");");
  ASSERT_TRUE(create_res.ok());
  const auto* ct = std::get_if<CreateTableStmt>(&create_res.value()->node);
  ASSERT_NE(ct, nullptr);
  EXPECT_EQ(ct->table_name, "employees");
  ASSERT_EQ(ct->columns.size(), 4U);
  EXPECT_TRUE(ct->columns[0].primary_key);
  EXPECT_TRUE(ct->columns[1].not_null);
  EXPECT_EQ(ct->columns[2].max_length, 100U);

  const auto sel_res = ParseStatement(
      "SELECT DISTINCT d.name, COUNT(*) AS employee_count, AVG(e.salary) AS avg_sal "
      "FROM employees e "
      "INNER JOIN departments d ON e.department_id = d.id "
      "LEFT JOIN bonuses b ON e.id = b.emp_id "
      "WHERE e.salary >= 50000 AND b.amount IS NOT NULL "
      "GROUP BY d.name "
      "HAVING COUNT(*) > 1 "
      "ORDER BY avg_sal DESC, d.name ASC "
      "LIMIT 10 OFFSET 2;");
  ASSERT_TRUE(sel_res.ok());
  const auto* sel = std::get_if<SelectStmt>(&sel_res.value()->node);
  ASSERT_NE(sel, nullptr);
  EXPECT_TRUE(sel->distinct);
  ASSERT_EQ(sel->projections.size(), 3U);
  ASSERT_EQ(sel->joins.size(), 2U);
  EXPECT_EQ(sel->joins[0].type, JoinType::kInner);
  EXPECT_EQ(sel->joins[1].type, JoinType::kLeft);
  EXPECT_NE(sel->where, nullptr);
  EXPECT_EQ(sel->group_by.size(), 1U);
  EXPECT_NE(sel->having, nullptr);
  EXPECT_EQ(sel->order_by.size(), 2U);
  EXPECT_TRUE(sel->order_by[0].desc);
  EXPECT_FALSE(sel->order_by[1].desc);
  EXPECT_NE(sel->limit, nullptr);
  EXPECT_NE(sel->offset, nullptr);
}

TEST(SqlParserTest, RespectsOperatorPrecedence) {
  // 1 + 2 * 3 = 7 => root is '+', right is '*'
  const auto res = ParseStatement("SELECT 1 + 2 * 3;");
  ASSERT_TRUE(res.ok());
  const auto& sel = std::get<SelectStmt>(res.value()->node);
  const auto* add = std::get_if<BinaryExpr>(&sel.projections[0].expr->node);
  ASSERT_NE(add, nullptr);
  EXPECT_EQ(add->op, BinaryOp::kAdd);
  const auto* mul = std::get_if<BinaryExpr>(&add->right->node);
  ASSERT_NE(mul, nullptr);
  EXPECT_EQ(mul->op, BinaryOp::kMul);
}

TEST(SqlParserTest, RejectsMalformedAndDeeplyNestedInputSafely) {
  EXPECT_FALSE(ParseStatement("").ok());
  EXPECT_FALSE(ParseStatement("SELECT 'unterminated").ok());
  EXPECT_FALSE(ParseStatement("SELECT /* unterminated").ok());
  EXPECT_FALSE(ParseStatement("SELECT 1 FROM t extra_token another_token").ok());

  ParserLimits tight;
  tight.max_recursion_depth = 8;
  std::string deep = "SELECT ";
  for (int i = 0; i < 20; ++i) deep += "(";
  deep += "1";
  for (int i = 0; i < 20; ++i) deep += ")";
  const auto deep_res = ParseStatement(deep, tight);
  EXPECT_FALSE(deep_res.ok());
  EXPECT_EQ(deep_res.error().code(), reltran::ErrorCode::kResourceExhausted);
}

}  // namespace
