#pragma once

#include "reltran/catalog.hpp"
#include "reltran/error.hpp"
#include "reltran/schema.hpp"
#include "reltran/sql_ast.hpp"
#include "reltran/sql_types.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace reltran::sql {

struct BoundExpr;
using BoundExprPtr = std::unique_ptr<BoundExpr>;

enum class AggregateKind {
  kCountStar,
  kCount,
  kSum,
  kAvg,
  kMin,
  kMax,
};

enum class ScalarFuncKind {
  kAbs,
  kLower,
  kUpper,
  kLength,
};

struct BoundLiteral {
  Value value;
};

struct BoundParam {
  std::size_t index{0};
};

struct BoundColumnRef {
  std::string table_alias;
  std::string column_name;
  std::size_t column_index{0};
  std::optional<ColumnType> type;
};

struct BoundUnary {
  UnaryOp op;
  BoundExprPtr operand;
};

struct BoundBinary {
  BinaryOp op;
  BoundExprPtr left;
  BoundExprPtr right;
};

struct BoundIsNull {
  BoundExprPtr operand;
  bool is_not_null{false};
};

struct BoundAggregate {
  AggregateKind kind;
  BoundExprPtr arg;  // nullptr for COUNT(*)
};

struct BoundScalarFunc {
  ScalarFuncKind kind;
  BoundExprPtr arg;
};

struct BoundExpr {
  using Node = std::variant<BoundLiteral,
                            BoundParam,
                            BoundColumnRef,
                            BoundUnary,
                            BoundBinary,
                            BoundIsNull,
                            BoundAggregate,
                            BoundScalarFunc>;
  std::optional<ColumnType> result_type;  // std::nullopt == untyped NULL
  SourceLocation loc;
  Node node;
};

struct BoundCreateTable {
  std::string table_name;
  bool if_not_exists{false};
  Schema schema;
  std::optional<std::string> primary_key_column;
  std::vector<std::string> unique_columns;
};

struct BoundDropTable {
  std::string table_name;
  bool if_exists{false};
};

struct BoundCreateIndex {
  std::string index_name;
  std::string table_name;
  std::string column_name;
  bool unique{true};
  bool if_not_exists{false};
};

struct BoundDropIndex {
  std::string index_name;
  bool if_exists{false};
};

struct BoundInsert {
  TableMetadata table;
  std::vector<std::vector<Value>> rows;  // Normalized to full table schema column order
  std::vector<std::vector<BoundExprPtr>> expr_rows;  // Non-empty when prepared with params
};

struct BoundAssignment {
  std::size_t column_index{0};
  std::string column_name;
  ColumnType column_type{ColumnType::kInt64};
  bool nullable{true};
  BoundExprPtr value;
};

struct BoundUpdate {
  TableMetadata table;
  std::vector<BoundAssignment> assignments;
  BoundExprPtr where;
};

struct BoundDelete {
  TableMetadata table;
  BoundExprPtr where;
};

struct BoundTableRef {
  TableMetadata table;
  std::string alias;
  std::size_t column_offset{0};
};

struct BoundJoin {
  JoinType type{JoinType::kInner};
  BoundTableRef right;
  BoundExprPtr on_condition;
};

struct BoundProjection {
  std::string output_name;
  BoundExprPtr expr;
};

struct BoundOrderBy {
  BoundExprPtr expr;
  bool desc{false};
};

struct BoundSelect {
  bool distinct{false};
  bool has_aggregates{false};
  std::vector<BoundTableRef> tables;
  std::vector<BoundJoin> joins;
  BoundExprPtr where;
  std::vector<BoundExprPtr> group_by;
  BoundExprPtr having;
  std::vector<BoundProjection> projections;
  std::vector<BoundOrderBy> order_by;
  std::optional<std::int64_t> limit;
  std::optional<std::int64_t> offset;
};

struct BoundStatement;
struct BoundExplain {
  bool analyze{false};
  std::unique_ptr<BoundStatement> inner;
};

struct BoundBegin {};
struct BoundCommit {};
struct BoundRollback {};
struct BoundCheckpoint {};

struct BoundStatement {
  using Node = std::variant<BoundCreateTable,
                            BoundDropTable,
                            BoundCreateIndex,
                            BoundDropIndex,
                            BoundInsert,
                            BoundUpdate,
                            BoundDelete,
                            BoundSelect,
                            BoundExplain,
                            BoundBegin,
                            BoundCommit,
                            BoundRollback,
                            BoundCheckpoint>;
  Node node;
  std::size_t param_count{0};
};

/// Binds an AST Statement against Catalog metadata and validates all types and semantics.
[[nodiscard]] Result<std::unique_ptr<BoundStatement>> BindStatement(const Statement& stmt,
                                                                    const Catalog& catalog);

/// Binds concrete parameter values into a prepared BoundStatement template without SQL string concatenation.
[[nodiscard]] Result<std::unique_ptr<BoundStatement>> BindPreparedParams(
    const BoundStatement& tmpl, std::span<const Value> params);

/// Evaluates a scalar BoundExpr against a tuple row (no aggregates).
[[nodiscard]] Result<Value> EvalBoundExpr(const BoundExpr& expr, std::span<const Value> row);

/// Evaluates a predicate BoundExpr to SQL Three-Valued Logic.
[[nodiscard]] Result<TriBool> EvalBoundPredicate(const BoundExpr& expr, std::span<const Value> row);

/// Deep-clones a BoundExpr tree.
[[nodiscard]] BoundExprPtr CloneBoundExpr(const BoundExpr& expr);

}  // namespace reltran::sql
