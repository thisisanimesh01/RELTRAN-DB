#pragma once

#include "reltran/schema.hpp"
#include "reltran/sql_lexer.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace reltran::sql {

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

enum class UnaryOp {
  kNegate,
  kPlus,
  kNot,
};

enum class BinaryOp {
  kAdd,
  kSub,
  kMul,
  kDiv,
  kMod,
  kEq,
  kNeq,
  kLt,
  kLe,
  kGt,
  kGe,
  kAnd,
  kOr,
};

struct LiteralExpr {
  Value value;
};

struct ParamExpr {
  std::size_t index{0};
};

struct ColumnRefExpr {
  std::optional<std::string> table_qualifier;
  std::string column_name;
};

struct StarExpr {
  std::optional<std::string> table_qualifier;
};

struct UnaryExpr {
  UnaryOp op;
  ExprPtr operand;
};

struct BinaryExpr {
  BinaryOp op;
  ExprPtr left;
  ExprPtr right;
};

struct IsNullExpr {
  ExprPtr operand;
  bool is_not_null{false};
};

struct FunctionCallExpr {
  std::string name;
  std::vector<ExprPtr> args;
};

struct Expr {
  using Node = std::variant<LiteralExpr,
                            ParamExpr,
                            ColumnRefExpr,
                            StarExpr,
                            UnaryExpr,
                            BinaryExpr,
                            IsNullExpr,
                            FunctionCallExpr>;
  SourceLocation loc;
  Node node;
  std::size_t param_count{0};
};

struct ColumnDef {
  std::string name;
  ColumnType type{ColumnType::kInt64};
  std::uint32_t max_length{0};
  bool not_null{false};
  bool primary_key{false};
  bool unique{false};
  SourceLocation loc;
};

struct CreateTableStmt {
  std::string table_name;
  bool if_not_exists{false};
  std::vector<ColumnDef> columns;
};

struct DropTableStmt {
  std::string table_name;
  bool if_exists{false};
};

struct CreateIndexStmt {
  std::string index_name;
  std::string table_name;
  std::string column_name;
  bool unique{true};
  bool if_not_exists{false};
};

struct DropIndexStmt {
  std::string index_name;
  bool if_exists{false};
};

struct InsertStmt {
  std::string table_name;
  std::vector<std::string> columns;
  std::vector<std::vector<ExprPtr>> values_rows;
};

struct Assignment {
  std::string column_name;
  ExprPtr value;
  SourceLocation loc;
};

struct UpdateStmt {
  std::string table_name;
  std::vector<Assignment> assignments;
  ExprPtr where;
};

struct DeleteStmt {
  std::string table_name;
  ExprPtr where;
};

struct SelectItem {
  ExprPtr expr;
  std::optional<std::string> alias;
};

struct TableRef {
  std::string table_name;
  std::optional<std::string> alias;
  SourceLocation loc;
};

enum class JoinType {
  kInner,
  kLeft,
  kCross,
};

struct JoinClause {
  JoinType type{JoinType::kInner};
  TableRef right_table;
  ExprPtr on_condition;
};

struct OrderByItem {
  ExprPtr expr;
  bool desc{false};
};

struct SelectStmt {
  bool distinct{false};
  std::vector<SelectItem> projections;
  std::optional<TableRef> from;
  std::vector<JoinClause> joins;
  ExprPtr where;
  std::vector<ExprPtr> group_by;
  ExprPtr having;
  std::vector<OrderByItem> order_by;
  ExprPtr limit;
  ExprPtr offset;
};

struct Statement;
struct ExplainStmt {
  bool analyze{false};
  std::unique_ptr<Statement> inner;
};

struct BeginStmt {};
struct CommitStmt {};
struct RollbackStmt {};
struct CheckpointStmt {};

struct Statement {
  using Node = std::variant<CreateTableStmt,
                            DropTableStmt,
                            CreateIndexStmt,
                            DropIndexStmt,
                            InsertStmt,
                            UpdateStmt,
                            DeleteStmt,
                            SelectStmt,
                            ExplainStmt,
                            BeginStmt,
                            CommitStmt,
                            RollbackStmt,
                            CheckpointStmt>;
  SourceLocation loc;
  Node node;
  std::size_t param_count{0};
};

}  // namespace reltran::sql
