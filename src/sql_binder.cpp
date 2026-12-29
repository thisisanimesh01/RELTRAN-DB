#include "reltran/sql_binder.hpp"

#include "reltran/btree_index.hpp"
#include "reltran/config.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <unordered_set>

namespace reltran::sql {

namespace {

std::string ToUpperAscii(std::string_view sv) {
  std::string out(sv);
  for (char& ch : out) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  return out;
}

Error BindError(SourceLocation loc, std::string_view msg) {
  std::ostringstream out;
  out << "semantic error at line " << loc.line << ", column " << loc.column << ": " << msg;
  return Error(ErrorCode::kInvalidArgument, out.str());
}

bool IsNumeric(std::optional<ColumnType> t) noexcept {
  return t == ColumnType::kInt32 || t == ColumnType::kInt64 || t == ColumnType::kFloat64;
}

Result<std::optional<ColumnType>> CommonNumericType(std::optional<ColumnType> a,
                                                    std::optional<ColumnType> b) {
  if (!a.has_value()) return b;
  if (!b.has_value()) return a;
  if (!IsNumeric(a) || !IsNumeric(b)) {
    return Result<std::optional<ColumnType>>::Err(ErrorCode::kInvalidArgument,
                                                  "expected numeric operands");
  }
  if (*a == ColumnType::kFloat64 || *b == ColumnType::kFloat64) {
    return std::optional<ColumnType>(ColumnType::kFloat64);
  }
  if (*a == ColumnType::kInt64 || *b == ColumnType::kInt64) {
    return std::optional<ColumnType>(ColumnType::kInt64);
  }
  return std::optional<ColumnType>(ColumnType::kInt32);
}

bool AreComparable(std::optional<ColumnType> a, std::optional<ColumnType> b) noexcept {
  if (!a.has_value() || !b.has_value()) return true;
  if (IsNumeric(a) && IsNumeric(b)) return true;
  return *a == *b;
}

bool CanAssign(std::optional<ColumnType> src, ColumnType dst) noexcept {
  if (!src.has_value()) return true;  // NULL
  if (*src == dst) return true;
  return IsNumeric(src) && IsNumeric(dst);
}

struct BindScope {
  std::vector<BoundTableRef> tables;

  Status AddTable(TableMetadata meta, std::string alias, SourceLocation loc) {
    for (const auto& t : tables) {
      if (t.alias == alias) {
        return Status(BindError(loc, "duplicate table alias '" + alias + "'"));
      }
    }
    std::size_t offset = 0;
    for (const auto& t : tables) {
      offset += t.table.schema.ColumnCount();
    }
    tables.push_back(BoundTableRef{std::move(meta), std::move(alias), offset});
    return Status::Ok();
  }

  Result<BoundColumnRef> ResolveColumn(const ColumnRefExpr& ref, SourceLocation loc) const {
    std::optional<BoundColumnRef> match;
    for (const auto& t : tables) {
      if (ref.table_qualifier.has_value() && t.alias != *ref.table_qualifier) {
        continue;
      }
      const auto idx_opt = t.table.schema.FindColumn(ref.column_name);
      if (!idx_opt.has_value()) {
        continue;
      }
      if (match.has_value()) {
        return BindError(loc, "ambiguous column reference '" + ref.column_name + "'");
      }
      const Column& col = t.table.schema.Columns()[*idx_opt];
      match = BoundColumnRef{t.alias, col.name, t.column_offset + *idx_opt, col.type};
    }
    if (!match.has_value()) {
      return BindError(loc, "unknown column '" + ref.column_name + "'");
    }
    return *match;
  }
};

struct BindExprContext {
  const BindScope& scope;
  bool allow_aggregates{false};
  bool saw_aggregate{false};
};

bool ContainsAggregate(const BoundExpr& expr) {
  if (std::holds_alternative<BoundAggregate>(expr.node)) return true;
  if (const auto* u = std::get_if<BoundUnary>(&expr.node)) return ContainsAggregate(*u->operand);
  if (const auto* b = std::get_if<BoundBinary>(&expr.node)) {
    return ContainsAggregate(*b->left) || ContainsAggregate(*b->right);
  }
  if (const auto* isn = std::get_if<BoundIsNull>(&expr.node)) {
    return ContainsAggregate(*isn->operand);
  }
  if (const auto* sf = std::get_if<BoundScalarFunc>(&expr.node)) {
    return ContainsAggregate(*sf->arg);
  }
  return false;
}

Result<BoundExprPtr> BindExpression(const Expr& expr, BindExprContext& ctx) {
  return std::visit(
      [&](const auto& node) -> Result<BoundExprPtr> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, LiteralExpr>) {
          auto out = std::make_unique<BoundExpr>();
          out->loc = expr.loc;
          out->result_type = node.value.Type();
          out->node = BoundLiteral{node.value};
          return out;
        } else if constexpr (std::is_same_v<T, ParamExpr>) {
          auto out = std::make_unique<BoundExpr>();
          out->loc = expr.loc;
          out->result_type = std::nullopt;
          out->node = BoundParam{node.index};
          return out;
        } else if constexpr (std::is_same_v<T, StarExpr>) {
          return BindError(expr.loc, "unexpected '*' in scalar expression");
        } else if constexpr (std::is_same_v<T, ColumnRefExpr>) {
          auto col_res = ctx.scope.ResolveColumn(node, expr.loc);
          if (!col_res.ok()) return col_res.error();
          auto out = std::make_unique<BoundExpr>();
          out->loc = expr.loc;
          out->result_type = col_res.value().type;
          out->node = std::move(col_res.value());
          return out;
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          auto op_res = BindExpression(*node.operand, ctx);
          if (!op_res.ok()) return op_res.error();
          const auto t = op_res.value()->result_type;
          if (node.op == UnaryOp::kNot) {
            if (t.has_value() && *t != ColumnType::kBoolean) {
              return BindError(expr.loc, "NOT requires BOOLEAN operand");
            }
          } else {
            if (t.has_value() && !IsNumeric(t)) {
              return BindError(expr.loc, "unary +/- requires numeric operand");
            }
          }
          auto out = std::make_unique<BoundExpr>();
          out->loc = expr.loc;
          out->result_type = (node.op == UnaryOp::kNot) ? std::optional<ColumnType>(ColumnType::kBoolean) : t;
          out->node = BoundUnary{node.op, std::move(op_res.value())};
          return out;
        } else if constexpr (std::is_same_v<T, IsNullExpr>) {
          auto op_res = BindExpression(*node.operand, ctx);
          if (!op_res.ok()) return op_res.error();
          auto out = std::make_unique<BoundExpr>();
          out->loc = expr.loc;
          out->result_type = ColumnType::kBoolean;
          out->node = BoundIsNull{std::move(op_res.value()), node.is_not_null};
          return out;
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          auto lhs_res = BindExpression(*node.left, ctx);
          if (!lhs_res.ok()) return lhs_res.error();
          auto rhs_res = BindExpression(*node.right, ctx);
          if (!rhs_res.ok()) return rhs_res.error();

          const auto lt = lhs_res.value()->result_type;
          const auto rt = rhs_res.value()->result_type;
          std::optional<ColumnType> res_type;

          if (node.op == BinaryOp::kAnd || node.op == BinaryOp::kOr) {
            if ((lt.has_value() && *lt != ColumnType::kBoolean) ||
                (rt.has_value() && *rt != ColumnType::kBoolean)) {
              return BindError(expr.loc, "AND/OR requires BOOLEAN operands");
            }
            res_type = ColumnType::kBoolean;
          } else if (node.op == BinaryOp::kEq || node.op == BinaryOp::kNeq ||
                     node.op == BinaryOp::kLt || node.op == BinaryOp::kLe ||
                     node.op == BinaryOp::kGt || node.op == BinaryOp::kGe) {
            if (!AreComparable(lt, rt)) {
              return BindError(expr.loc, "incompatible types in comparison");
            }
            res_type = ColumnType::kBoolean;
          } else {
            auto common = CommonNumericType(lt, rt);
            if (!common.ok()) return BindError(expr.loc, common.error().message());
            res_type = common.value();
            if (node.op == BinaryOp::kMod && res_type == ColumnType::kFloat64) {
              return BindError(expr.loc, "modulo operator requires integer operands");
            }
          }

          auto out = std::make_unique<BoundExpr>();
          out->loc = expr.loc;
          out->result_type = res_type;
          out->node = BoundBinary{node.op, std::move(lhs_res.value()), std::move(rhs_res.value())};
          return out;
        } else if constexpr (std::is_same_v<T, FunctionCallExpr>) {
          const std::string fname = ToUpperAscii(node.name);

          // Aggregate functions
          if (fname == "COUNT" || fname == "SUM" || fname == "AVG" || fname == "MIN" ||
              fname == "MAX") {
            if (!ctx.allow_aggregates) {
              return BindError(expr.loc, "aggregate function not allowed in this clause");
            }
            ctx.saw_aggregate = true;
            if (node.args.size() != 1) {
              return BindError(expr.loc, "aggregate function expects exactly 1 argument");
            }
            if (fname == "COUNT" && std::holds_alternative<StarExpr>(node.args[0]->node)) {
              const auto& star = std::get<StarExpr>(node.args[0]->node);
              if (star.table_qualifier.has_value()) {
                return BindError(expr.loc, "COUNT(*) does not accept table qualifier");
              }
              auto out = std::make_unique<BoundExpr>();
              out->loc = expr.loc;
              out->result_type = ColumnType::kInt64;
              out->node = BoundAggregate{AggregateKind::kCountStar, nullptr};
              return out;
            }
            auto arg_res = BindExpression(*node.args[0], ctx);
            if (!arg_res.ok()) return arg_res.error();
            if (ContainsAggregate(*arg_res.value())) {
              return BindError(expr.loc, "nested aggregate functions are not allowed");
            }
            const auto atype = arg_res.value()->result_type;
            AggregateKind kind = AggregateKind::kCount;
            std::optional<ColumnType> rtype = atype;
            if (fname == "COUNT") {
              kind = AggregateKind::kCount;
              rtype = ColumnType::kInt64;
            } else if (fname == "SUM") {
              kind = AggregateKind::kSum;
              if (atype.has_value() && !IsNumeric(atype)) {
                return BindError(expr.loc, "SUM requires numeric argument");
              }
              rtype = (atype == ColumnType::kFloat64) ? ColumnType::kFloat64 : ColumnType::kInt64;
            } else if (fname == "AVG") {
              kind = AggregateKind::kAvg;
              if (atype.has_value() && !IsNumeric(atype)) {
                return BindError(expr.loc, "AVG requires numeric argument");
              }
              rtype = ColumnType::kFloat64;
            } else if (fname == "MIN") {
              kind = AggregateKind::kMin;
            } else {
              kind = AggregateKind::kMax;
            }
            auto out = std::make_unique<BoundExpr>();
            out->loc = expr.loc;
            out->result_type = rtype;
            out->node = BoundAggregate{kind, std::move(arg_res.value())};
            return out;
          }

          // Scalar functions
          if (node.args.size() != 1) {
            return BindError(expr.loc, "unknown function or invalid argument count: " + node.name);
          }
          auto arg_res = BindExpression(*node.args[0], ctx);
          if (!arg_res.ok()) return arg_res.error();
          const auto atype = arg_res.value()->result_type;

          ScalarFuncKind skind = ScalarFuncKind::kAbs;
          std::optional<ColumnType> rtype = atype;
          if (fname == "ABS") {
            skind = ScalarFuncKind::kAbs;
            if (atype.has_value() && !IsNumeric(atype)) {
              return BindError(expr.loc, "ABS requires numeric argument");
            }
          } else if (fname == "LOWER") {
            skind = ScalarFuncKind::kLower;
            if (atype.has_value() && *atype != ColumnType::kVarchar) {
              return BindError(expr.loc, "LOWER requires VARCHAR argument");
            }
            rtype = ColumnType::kVarchar;
          } else if (fname == "UPPER") {
            skind = ScalarFuncKind::kUpper;
            if (atype.has_value() && *atype != ColumnType::kVarchar) {
              return BindError(expr.loc, "UPPER requires VARCHAR argument");
            }
            rtype = ColumnType::kVarchar;
          } else if (fname == "LENGTH") {
            skind = ScalarFuncKind::kLength;
            if (atype.has_value() && *atype != ColumnType::kVarchar) {
              return BindError(expr.loc, "LENGTH requires VARCHAR argument");
            }
            rtype = ColumnType::kInt64;
          } else {
            return BindError(expr.loc, "unsupported function '" + node.name + "'");
          }

          auto out = std::make_unique<BoundExpr>();
          out->loc = expr.loc;
          out->result_type = rtype;
          out->node = BoundScalarFunc{skind, std::move(arg_res.value())};
          return out;
        }
      },
      expr.node);
}

bool SameBoundExpr(const BoundExpr& a, const BoundExpr& b) {
  if (a.node.index() != b.node.index()) return false;
  if (const auto* ca = std::get_if<BoundColumnRef>(&a.node)) {
    const auto& cb = std::get<BoundColumnRef>(b.node);
    return ca->column_index == cb.column_index;
  }
  if (const auto* la = std::get_if<BoundLiteral>(&a.node)) {
    return la->value == std::get<BoundLiteral>(b.node).value;
  }
  return false;
}

Status ValidateGroupByReferences(const BoundExpr& expr,
                                 const std::vector<BoundExprPtr>& group_by) {
  if (std::holds_alternative<BoundAggregate>(expr.node)) {
    return Status::Ok();
  }
  if (std::holds_alternative<BoundColumnRef>(expr.node)) {
    for (const auto& gb : group_by) {
      if (SameBoundExpr(expr, *gb)) {
        return Status::Ok();
      }
    }
    return Status(BindError(expr.loc,
                            "column must appear in GROUP BY clause or be used in an aggregate"));
  }
  if (const auto* u = std::get_if<BoundUnary>(&expr.node)) {
    return ValidateGroupByReferences(*u->operand, group_by);
  }
  if (const auto* b = std::get_if<BoundBinary>(&expr.node)) {
    if (const Status s = ValidateGroupByReferences(*b->left, group_by); !s.ok()) return s;
    return ValidateGroupByReferences(*b->right, group_by);
  }
  if (const auto* isn = std::get_if<BoundIsNull>(&expr.node)) {
    return ValidateGroupByReferences(*isn->operand, group_by);
  }
  if (const auto* sf = std::get_if<BoundScalarFunc>(&expr.node)) {
    return ValidateGroupByReferences(*sf->arg, group_by);
  }
  return Status::Ok();
}

Result<std::int64_t> BindLimitOffsetExpr(const Expr& expr) {
  BindScope empty_scope;
  BindExprContext ctx{empty_scope, false, false};
  auto bound = BindExpression(expr, ctx);
  if (!bound.ok()) return bound.error();
  const auto val = EvalBoundExpr(*bound.value(), {});
  if (!val.ok()) return val.error();
  if (val.value().IsNull() ||
      (val.value().Type() != ColumnType::kInt32 && val.value().Type() != ColumnType::kInt64)) {
    return BindError(expr.loc, "LIMIT/OFFSET must evaluate to a non-null integer");
  }
  const std::int64_t n = (val.value().Type() == ColumnType::kInt32)
                             ? static_cast<std::int64_t>(val.value().AsInt32())
                             : val.value().AsInt64();
  if (n < 0) {
    return BindError(expr.loc, "LIMIT/OFFSET must be non-negative");
  }
  return n;
}

}  // namespace

BoundExprPtr CloneBoundExpr(const BoundExpr& expr) {
  auto copy = std::make_unique<BoundExpr>();
  copy->result_type = expr.result_type;
  copy->loc = expr.loc;
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, BoundLiteral> || std::is_same_v<T, BoundParam> ||
                      std::is_same_v<T, BoundColumnRef>) {
          copy->node = n;
        } else if constexpr (std::is_same_v<T, BoundUnary>) {
          copy->node = BoundUnary{n.op, CloneBoundExpr(*n.operand)};
        } else if constexpr (std::is_same_v<T, BoundBinary>) {
          copy->node = BoundBinary{n.op, CloneBoundExpr(*n.left), CloneBoundExpr(*n.right)};
        } else if constexpr (std::is_same_v<T, BoundIsNull>) {
          copy->node = BoundIsNull{CloneBoundExpr(*n.operand), n.is_not_null};
        } else if constexpr (std::is_same_v<T, BoundAggregate>) {
          copy->node = BoundAggregate{n.kind, n.arg ? CloneBoundExpr(*n.arg) : nullptr};
        } else if constexpr (std::is_same_v<T, BoundScalarFunc>) {
          copy->node = BoundScalarFunc{n.kind, CloneBoundExpr(*n.arg)};
        }
      },
      expr.node);
  return copy;
}

Result<std::unique_ptr<BoundStatement>> BindStatement(const Statement& stmt,
                                                      const Catalog& catalog) {
  auto out = std::make_unique<BoundStatement>();
  out->param_count = stmt.param_count;

  if (const auto* ct = std::get_if<CreateTableStmt>(&stmt.node)) {
    if (const Status s = ValidateIdentifier(ct->table_name); !s.ok()) return s.error();
    std::vector<Column> cols;
    cols.reserve(ct->columns.size());
    std::optional<std::string> pk_col;
    std::vector<std::string> unique_cols;

    for (const auto& c : ct->columns) {
      if (const Status s = ValidateIdentifier(c.name); !s.ok()) return s.error();
      if (c.primary_key) {
        if (pk_col.has_value()) {
          return BindError(c.loc, "multiple PRIMARY KEY columns are not supported");
        }
        if (!BTreeIndex::IsSupportedKeyType(c.type)) {
          return BindError(c.loc, "PRIMARY KEY only supports INT and BIGINT columns");
        }
        pk_col = c.name;
      } else if (c.unique) {
        if (!BTreeIndex::IsSupportedKeyType(c.type)) {
          return BindError(c.loc, "UNIQUE constraint only supports INT and BIGINT columns");
        }
        unique_cols.push_back(c.name);
      }
      cols.push_back(Column{c.name, c.type, !c.not_null, c.max_length});
    }
    Schema schema(std::move(cols));
    if (const Status s = schema.Validate(); !s.ok()) return s.error();

    out->node = BoundCreateTable{ct->table_name, ct->if_not_exists, std::move(schema), pk_col,
                                 std::move(unique_cols)};
    return out;
  }

  if (const auto* dt = std::get_if<DropTableStmt>(&stmt.node)) {
    out->node = BoundDropTable{dt->table_name, dt->if_exists};
    return out;
  }

  if (const auto* ci = std::get_if<CreateIndexStmt>(&stmt.node)) {
    const auto tmeta = catalog.GetTable(ci->table_name);
    if (!tmeta.ok()) return tmeta.error();
    const auto col_idx = tmeta.value().schema.FindColumn(ci->column_name);
    if (!col_idx.has_value()) {
      return BindError(stmt.loc, "indexed column '" + ci->column_name + "' not found");
    }
    const Column& col = tmeta.value().schema.Columns()[*col_idx];
    if (!BTreeIndex::IsSupportedKeyType(col.type)) {
      return BindError(stmt.loc, "B+ tree index only supports INT and BIGINT columns");
    }
    out->node = BoundCreateIndex{ci->index_name, ci->table_name, ci->column_name, ci->unique,
                                 ci->if_not_exists};
    return out;
  }

  if (const auto* di = std::get_if<DropIndexStmt>(&stmt.node)) {
    out->node = BoundDropIndex{di->index_name, di->if_exists};
    return out;
  }

  if (const auto* ins = std::get_if<InsertStmt>(&stmt.node)) {
    const auto tmeta_res = catalog.GetTable(ins->table_name);
    if (!tmeta_res.ok()) return tmeta_res.error();
    const TableMetadata& tmeta = tmeta_res.value();
    const auto& cols = tmeta.schema.Columns();

    std::vector<std::size_t> col_mapping;
    if (ins->columns.empty()) {
      col_mapping.resize(cols.size());
      for (std::size_t i = 0; i < cols.size(); ++i) col_mapping[i] = i;
    } else {
      std::unordered_set<std::size_t> seen;
      for (const auto& cname : ins->columns) {
        const auto idx = tmeta.schema.FindColumn(cname);
        if (!idx.has_value()) {
          return BindError(stmt.loc, "unknown column '" + cname + "' in INSERT");
        }
        if (!seen.insert(*idx).second) {
          return BindError(stmt.loc, "duplicate column '" + cname + "' in INSERT");
        }
        col_mapping.push_back(*idx);
      }
    }

    BindScope empty_scope;
    BindExprContext ctx{empty_scope, false, false};

    std::vector<std::vector<Value>> bound_rows;
    std::vector<std::vector<BoundExprPtr>> expr_rows;
    if (stmt.param_count == 0) {
      bound_rows.reserve(ins->values_rows.size());
    } else {
      expr_rows.reserve(ins->values_rows.size());
    }

    for (const auto& raw_row : ins->values_rows) {
      if (raw_row.size() != col_mapping.size()) {
        return BindError(stmt.loc, "INSERT value count does not match column count");
      }
      if (stmt.param_count == 0) {
        std::vector<Value> full_row(cols.size(), Value::Null());
        for (std::size_t i = 0; i < raw_row.size(); ++i) {
          auto be = BindExpression(*raw_row[i], ctx);
          if (!be.ok()) return be.error();
          auto val = EvalBoundExpr(*be.value(), {});
          if (!val.ok()) return val.error();

          const std::size_t target_idx = col_mapping[i];
          const Column& target_col = cols[target_idx];
          if (!CanAssign(val.value().Type(), target_col.type)) {
            return BindError(raw_row[i]->loc,
                             "incompatible value type for column '" + target_col.name + "'");
          }
          auto casted = CastValue(val.value(), target_col.type);
          if (!casted.ok()) return casted.error();
          if (casted.value().IsNull() && !target_col.nullable) {
            return BindError(raw_row[i]->loc,
                             "NULL value for NOT NULL column '" + target_col.name + "'");
          }
          full_row[target_idx] = std::move(casted.value());
        }
        // Verify omitted columns are nullable.
        for (std::size_t c = 0; c < cols.size(); ++c) {
          if (full_row[c].IsNull() && !cols[c].nullable) {
            return BindError(stmt.loc,
                             "missing value for NOT NULL column '" + cols[c].name + "'");
          }
        }
        bound_rows.push_back(std::move(full_row));
      } else {
        std::vector<BoundExprPtr> full_expr_row(cols.size());
        for (std::size_t i = 0; i < raw_row.size(); ++i) {
          auto be = BindExpression(*raw_row[i], ctx);
          if (!be.ok()) return be.error();
          const std::size_t target_idx = col_mapping[i];
          const Column& target_col = cols[target_idx];
          if (be.value()->result_type.has_value() &&
              !CanAssign(be.value()->result_type, target_col.type)) {
            return BindError(raw_row[i]->loc,
                             "incompatible value type for column '" + target_col.name + "'");
          }
          full_expr_row[target_idx] = std::move(be.value());
        }
        for (std::size_t c = 0; c < cols.size(); ++c) {
          if (full_expr_row[c] == nullptr && !cols[c].nullable) {
            return BindError(stmt.loc,
                             "missing value for NOT NULL column '" + cols[c].name + "'");
          }
        }
        expr_rows.push_back(std::move(full_expr_row));
      }
    }

    out->node = BoundInsert{tmeta, std::move(bound_rows), std::move(expr_rows)};
    return out;
  }

  if (const auto* upd = std::get_if<UpdateStmt>(&stmt.node)) {
    const auto tmeta_res = catalog.GetTable(upd->table_name);
    if (!tmeta_res.ok()) return tmeta_res.error();
    const TableMetadata& tmeta = tmeta_res.value();

    BindScope scope;
    if (const Status s = scope.AddTable(tmeta, tmeta.name, stmt.loc); !s.ok()) return s.error();
    BindExprContext ctx{scope, false, false};

    std::vector<BoundAssignment> assigns;
    std::unordered_set<std::size_t> seen_cols;
    for (const auto& a : upd->assignments) {
      const auto idx = tmeta.schema.FindColumn(a.column_name);
      if (!idx.has_value()) {
        return BindError(a.loc, "unknown column '" + a.column_name + "' in UPDATE");
      }
      if (!seen_cols.insert(*idx).second) {
        return BindError(a.loc, "duplicate assignment to column '" + a.column_name + "'");
      }
      auto val_expr = BindExpression(*a.value, ctx);
      if (!val_expr.ok()) return val_expr.error();
      const Column& col = tmeta.schema.Columns()[*idx];
      if (!CanAssign(val_expr.value()->result_type, col.type)) {
        return BindError(a.loc, "incompatible type in UPDATE assignment for '" + col.name + "'");
      }
      assigns.push_back(BoundAssignment{*idx, col.name, col.type, col.nullable,
                                        std::move(val_expr.value())});
    }

    BoundExprPtr where;
    if (upd->where != nullptr) {
      auto w = BindExpression(*upd->where, ctx);
      if (!w.ok()) return w.error();
      if (w.value()->result_type.has_value() && *w.value()->result_type != ColumnType::kBoolean) {
        return BindError(upd->where->loc, "WHERE clause must be BOOLEAN");
      }
      where = std::move(w.value());
    }

    out->node = BoundUpdate{tmeta, std::move(assigns), std::move(where)};
    return out;
  }

  if (const auto* del = std::get_if<DeleteStmt>(&stmt.node)) {
    const auto tmeta_res = catalog.GetTable(del->table_name);
    if (!tmeta_res.ok()) return tmeta_res.error();
    const TableMetadata& tmeta = tmeta_res.value();

    BindScope scope;
    if (const Status s = scope.AddTable(tmeta, tmeta.name, stmt.loc); !s.ok()) return s.error();
    BindExprContext ctx{scope, false, false};

    BoundExprPtr where;
    if (del->where != nullptr) {
      auto w = BindExpression(*del->where, ctx);
      if (!w.ok()) return w.error();
      if (w.value()->result_type.has_value() && *w.value()->result_type != ColumnType::kBoolean) {
        return BindError(del->where->loc, "WHERE clause must be BOOLEAN");
      }
      where = std::move(w.value());
    }
    out->node = BoundDelete{tmeta, std::move(where)};
    return out;
  }

  if (const auto* sel = std::get_if<SelectStmt>(&stmt.node)) {
    BoundSelect bsel;
    bsel.distinct = sel->distinct;

    BindScope scope;
    if (sel->from.has_value()) {
      const auto tmeta = catalog.GetTable(sel->from->table_name);
      if (!tmeta.ok()) return tmeta.error();
      const std::string alias = sel->from->alias.value_or(tmeta.value().name);
      if (const Status s = scope.AddTable(tmeta.value(), alias, sel->from->loc); !s.ok()) {
        return s.error();
      }
    }

    for (const auto& j : sel->joins) {
      const auto tmeta = catalog.GetTable(j.right_table.table_name);
      if (!tmeta.ok()) return tmeta.error();
      const std::string alias = j.right_table.alias.value_or(tmeta.value().name);
      if (const Status s = scope.AddTable(tmeta.value(), alias, j.right_table.loc); !s.ok()) {
        return s.error();
      }
      BoundExprPtr on_cond;
      if (j.on_condition != nullptr) {
        BindExprContext on_ctx{scope, false, false};
        auto on_res = BindExpression(*j.on_condition, on_ctx);
        if (!on_res.ok()) return on_res.error();
        if (on_res.value()->result_type.has_value() &&
            *on_res.value()->result_type != ColumnType::kBoolean) {
          return BindError(j.on_condition->loc, "JOIN ON condition must be BOOLEAN");
        }
        on_cond = std::move(on_res.value());
      }
      bsel.joins.push_back(BoundJoin{j.type, scope.tables.back(), std::move(on_cond)});
    }
    bsel.tables = scope.tables;

    if (sel->where != nullptr) {
      BindExprContext w_ctx{scope, false, false};
      auto w = BindExpression(*sel->where, w_ctx);
      if (!w.ok()) return w.error();
      if (w.value()->result_type.has_value() && *w.value()->result_type != ColumnType::kBoolean) {
        return BindError(sel->where->loc, "WHERE clause must be BOOLEAN");
      }
      bsel.where = std::move(w.value());
    }

    for (const auto& gb : sel->group_by) {
      BindExprContext gb_ctx{scope, false, false};
      auto g = BindExpression(*gb, gb_ctx);
      if (!g.ok()) return g.error();
      bsel.group_by.push_back(std::move(g.value()));
    }

    BindExprContext proj_ctx{scope, true, false};
    for (const auto& item : sel->projections) {
      if (const auto* star = std::get_if<StarExpr>(&item.expr->node)) {
        if (scope.tables.empty()) {
          return BindError(item.expr->loc, "SELECT * requires a FROM clause");
        }
        bool matched_table = false;
        for (const auto& t : scope.tables) {
          if (star->table_qualifier.has_value() && t.alias != *star->table_qualifier) {
            continue;
          }
          matched_table = true;
          const auto& cols = t.table.schema.Columns();
          for (std::size_t i = 0; i < cols.size(); ++i) {
            auto col_expr = std::make_unique<BoundExpr>();
            col_expr->loc = item.expr->loc;
            col_expr->result_type = cols[i].type;
            col_expr->node = BoundColumnRef{t.alias, cols[i].name, t.column_offset + i, cols[i].type};
            bsel.projections.push_back(BoundProjection{cols[i].name, std::move(col_expr)});
          }
        }
        if (!matched_table) {
          return BindError(item.expr->loc, "unknown table qualifier in '*'");
        }
        continue;
      }

      auto be = BindExpression(*item.expr, proj_ctx);
      if (!be.ok()) return be.error();
      std::string out_name = item.alias.value_or("");
      if (out_name.empty()) {
        if (const auto* cr = std::get_if<BoundColumnRef>(&be.value()->node)) {
          out_name = cr->column_name;
        } else if (const auto* agg = std::get_if<BoundAggregate>(&be.value()->node)) {
          (void)agg;
          out_name = "agg";
        } else {
          out_name = "expr";
        }
      }
      bsel.projections.push_back(BoundProjection{std::move(out_name), std::move(be.value())});
    }

    if (sel->having != nullptr) {
      auto h = BindExpression(*sel->having, proj_ctx);
      if (!h.ok()) return h.error();
      if (h.value()->result_type.has_value() && *h.value()->result_type != ColumnType::kBoolean) {
        return BindError(sel->having->loc, "HAVING clause must be BOOLEAN");
      }
      bsel.having = std::move(h.value());
    }

    bsel.has_aggregates = proj_ctx.saw_aggregate || !bsel.group_by.empty();
    if (bsel.having != nullptr && !bsel.has_aggregates) {
      return BindError(sel->having->loc, "HAVING requires GROUP BY or aggregate functions");
    }

    if (bsel.has_aggregates) {
      for (const auto& p : bsel.projections) {
        if (const Status s = ValidateGroupByReferences(*p.expr, bsel.group_by); !s.ok()) {
          return s.error();
        }
      }
      if (bsel.having != nullptr) {
        if (const Status s = ValidateGroupByReferences(*bsel.having, bsel.group_by); !s.ok()) {
          return s.error();
        }
      }
    }

    // Bind ORDER BY (resolving projection aliases if unqualified ColumnRef matches an alias).
    for (const auto& ob : sel->order_by) {
      BoundExprPtr bound_ob;
      if (const auto* cr = std::get_if<ColumnRefExpr>(&ob.expr->node)) {
        if (!cr->table_qualifier.has_value()) {
          for (const auto& p : bsel.projections) {
            if (p.output_name == cr->column_name) {
              bound_ob = CloneBoundExpr(*p.expr);
              break;
            }
          }
        }
      }
      if (bound_ob == nullptr) {
        auto ob_res = BindExpression(*ob.expr, proj_ctx);
        if (!ob_res.ok()) return ob_res.error();
        bound_ob = std::move(ob_res.value());
      }
      if (bsel.has_aggregates) {
        if (const Status s = ValidateGroupByReferences(*bound_ob, bsel.group_by); !s.ok()) {
          return s.error();
        }
      }
      bsel.order_by.push_back(BoundOrderBy{std::move(bound_ob), ob.desc});
    }

    if (sel->limit != nullptr) {
      auto lim = BindLimitOffsetExpr(*sel->limit);
      if (!lim.ok()) return lim.error();
      bsel.limit = lim.value();
    }
    if (sel->offset != nullptr) {
      auto off = BindLimitOffsetExpr(*sel->offset);
      if (!off.ok()) return off.error();
      bsel.offset = off.value();
    }

    out->node = std::move(bsel);
    return out;
  }

  if (const auto* ex = std::get_if<ExplainStmt>(&stmt.node)) {
    auto inner = BindStatement(*ex->inner, catalog);
    if (!inner.ok()) return inner.error();
    out->node = BoundExplain{ex->analyze, std::move(inner.value())};
    return out;
  }

  if (std::holds_alternative<BeginStmt>(stmt.node)) {
    out->node = BoundBegin{};
    return out;
  }
  if (std::holds_alternative<CommitStmt>(stmt.node)) {
    out->node = BoundCommit{};
    return out;
  }
  if (std::holds_alternative<RollbackStmt>(stmt.node)) {
    out->node = BoundRollback{};
    return out;
  }
  if (std::holds_alternative<CheckpointStmt>(stmt.node)) {
    out->node = BoundCheckpoint{};
    return out;
  }

  return Result<std::unique_ptr<BoundStatement>>::Err(ErrorCode::kInternalError,
                                                      "unhandled AST statement node");
}

Result<Value> EvalBoundExpr(const BoundExpr& expr, std::span<const Value> row) {
  return std::visit(
      [&](const auto& node) -> Result<Value> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BoundLiteral>) {
          return node.value;
        } else if constexpr (std::is_same_v<T, BoundParam>) {
          return Result<Value>::Err(ErrorCode::kInvalidArgument,
                                    "unbound parameter '?' in SQL statement");
        } else if constexpr (std::is_same_v<T, BoundColumnRef>) {
          if (node.column_index >= row.size()) {
            return Result<Value>::Err(ErrorCode::kOutOfRange, "column index out of row bounds");
          }
          return row[node.column_index];
        } else if constexpr (std::is_same_v<T, BoundUnary>) {
          auto v = EvalBoundExpr(*node.operand, row);
          if (!v.ok()) return v.error();
          return EvalUnaryValue(node.op, v.value());
        } else if constexpr (std::is_same_v<T, BoundBinary>) {
          // Short-circuit / 3VL for AND and OR when one side is known
          auto l = EvalBoundExpr(*node.left, row);
          if (!l.ok()) return l.error();
          if (node.op == BinaryOp::kAnd && !l.value().IsNull() && !l.value().AsBool()) {
            return Value::Bool(false);
          }
          if (node.op == BinaryOp::kOr && !l.value().IsNull() && l.value().AsBool()) {
            return Value::Bool(true);
          }
          auto r = EvalBoundExpr(*node.right, row);
          if (!r.ok()) return r.error();
          return EvalBinaryValue(node.op, l.value(), r.value());
        } else if constexpr (std::is_same_v<T, BoundIsNull>) {
          auto v = EvalBoundExpr(*node.operand, row);
          if (!v.ok()) return v.error();
          const bool is_null = v.value().IsNull();
          return Value::Bool(node.is_not_null ? !is_null : is_null);
        } else if constexpr (std::is_same_v<T, BoundScalarFunc>) {
          auto v = EvalBoundExpr(*node.arg, row);
          if (!v.ok()) return v.error();
          if (v.value().IsNull()) return Value::Null();
          switch (node.kind) {
            case ScalarFuncKind::kAbs:
              if (v.value().Type() == ColumnType::kInt32) {
                const std::int32_t x = v.value().AsInt32();
                if (x == std::numeric_limits<std::int32_t>::min()) {
                  return Result<Value>::Err(ErrorCode::kOverflow, "ABS(INT32_MIN) overflow");
                }
                return Value::Int32(x < 0 ? -x : x);
              }
              if (v.value().Type() == ColumnType::kInt64) {
                const std::int64_t x = v.value().AsInt64();
                if (x == std::numeric_limits<std::int64_t>::min()) {
                  return Result<Value>::Err(ErrorCode::kOverflow, "ABS(INT64_MIN) overflow");
                }
                return Value::Int64(x < 0 ? -x : x);
              }
              return Value::Float64(std::fabs(v.value().AsFloat64()));
            case ScalarFuncKind::kLower: {
              std::string s = v.value().AsVarchar();
              for (char& ch : s) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
              }
              return Value::Varchar(std::move(s));
            }
            case ScalarFuncKind::kUpper: {
              std::string s = v.value().AsVarchar();
              for (char& ch : s) {
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
              }
              return Value::Varchar(std::move(s));
            }
            case ScalarFuncKind::kLength:
              return Value::Int64(static_cast<std::int64_t>(v.value().AsVarchar().size()));
          }
          return Result<Value>::Err(ErrorCode::kInternalError, "unknown scalar function");
        } else {
          return Result<Value>::Err(ErrorCode::kInternalError,
                                    "cannot evaluate aggregate in scalar context");
        }
      },
      expr.node);
}

Result<TriBool> EvalBoundPredicate(const BoundExpr& expr, std::span<const Value> row) {
  auto v = EvalBoundExpr(expr, row);
  if (!v.ok()) return v.error();
  if (v.value().IsNull()) return TriBool::kUnknown;
  if (v.value().Type() != ColumnType::kBoolean) {
    return Result<TriBool>::Err(ErrorCode::kInvalidArgument, "predicate did not return BOOLEAN");
  }
  return v.value().AsBool() ? TriBool::kTrue : TriBool::kFalse;
}

namespace {

Result<BoundExprPtr> SubstituteParamsInExpr(const BoundExpr& expr,
                                            std::span<const Value> params,
                                            std::optional<ColumnType> expected_type) {
  auto copy = std::make_unique<BoundExpr>();
  copy->loc = expr.loc;
  copy->result_type = expr.result_type;

  return std::visit(
      [&](const auto& n) -> Result<BoundExprPtr> {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, BoundLiteral> || std::is_same_v<T, BoundColumnRef>) {
          copy->node = n;
          return std::move(copy);
        } else if constexpr (std::is_same_v<T, BoundParam>) {
          if (n.index >= params.size()) {
            return Result<BoundExprPtr>::Err(ErrorCode::kInvalidArgument,
                                             "parameter index out of range");
          }
          Value val = params[n.index];
          if (expected_type.has_value() && !val.IsNull()) {
            auto casted = CastValue(val, *expected_type);
            if (!casted.ok()) return casted.error();
            val = std::move(casted.value());
          }
          copy->result_type = val.Type();
          copy->node = BoundLiteral{std::move(val)};
          return std::move(copy);
        } else if constexpr (std::is_same_v<T, BoundUnary>) {
          std::optional<ColumnType> op_exp =
              (n.op == UnaryOp::kNot) ? std::optional<ColumnType>(ColumnType::kBoolean) : expected_type;
          auto op = SubstituteParamsInExpr(*n.operand, params, op_exp);
          if (!op.ok()) return op.error();
          if (!copy->result_type.has_value() && n.op != UnaryOp::kNot) {
            copy->result_type = op.value()->result_type;
          }
          copy->node = BoundUnary{n.op, std::move(op.value())};
          return std::move(copy);
        } else if constexpr (std::is_same_v<T, BoundIsNull>) {
          auto op = SubstituteParamsInExpr(*n.operand, params, std::nullopt);
          if (!op.ok()) return op.error();
          copy->node = BoundIsNull{std::move(op.value()), n.is_not_null};
          return std::move(copy);
        } else if constexpr (std::is_same_v<T, BoundAggregate>) {
          BoundExprPtr arg;
          if (n.arg != nullptr) {
            auto a = SubstituteParamsInExpr(*n.arg, params, std::nullopt);
            if (!a.ok()) return a.error();
            arg = std::move(a.value());
          }
          copy->node = BoundAggregate{n.kind, std::move(arg)};
          return std::move(copy);
        } else if constexpr (std::is_same_v<T, BoundScalarFunc>) {
          auto a = SubstituteParamsInExpr(*n.arg, params, std::nullopt);
          if (!a.ok()) return a.error();
          copy->node = BoundScalarFunc{n.kind, std::move(a.value())};
          return std::move(copy);
        } else if constexpr (std::is_same_v<T, BoundBinary>) {
          std::optional<ColumnType> l_exp = n.right->result_type;
          std::optional<ColumnType> r_exp = n.left->result_type;
          if (n.op == BinaryOp::kAnd || n.op == BinaryOp::kOr) {
            l_exp = ColumnType::kBoolean;
            r_exp = ColumnType::kBoolean;
          }
          auto l = SubstituteParamsInExpr(*n.left, params, l_exp);
          if (!l.ok()) return l.error();
          auto r = SubstituteParamsInExpr(*n.right, params, r_exp);
          if (!r.ok()) return r.error();
          copy->node = BoundBinary{n.op, std::move(l.value()), std::move(r.value())};
          return std::move(copy);
        }
        return Result<BoundExprPtr>::Err(ErrorCode::kInternalError, "unhandled BoundExpr");
      },
      expr.node);
}

Result<BoundSelect> SubstituteSelectParams(const BoundSelect& src,
                                           std::span<const Value> params) {
  BoundSelect dst;
  dst.distinct = src.distinct;
  dst.has_aggregates = src.has_aggregates;
  dst.tables = src.tables;
  dst.limit = src.limit;
  dst.offset = src.offset;

  dst.joins.reserve(src.joins.size());
  for (const auto& j : src.joins) {
    BoundExprPtr on_cond;
    if (j.on_condition != nullptr) {
      auto on = SubstituteParamsInExpr(*j.on_condition, params, ColumnType::kBoolean);
      if (!on.ok()) return on.error();
      on_cond = std::move(on.value());
    }
    dst.joins.push_back(BoundJoin{j.type, j.right, std::move(on_cond)});
  }
  dst.projections.reserve(src.projections.size());
  for (const auto& item : src.projections) {
    auto e = SubstituteParamsInExpr(*item.expr, params, std::nullopt);
    if (!e.ok()) return e.error();
    dst.projections.push_back(BoundProjection{item.output_name, std::move(e.value())});
  }
  if (src.where != nullptr) {
    auto w = SubstituteParamsInExpr(*src.where, params, ColumnType::kBoolean);
    if (!w.ok()) return w.error();
    dst.where = std::move(w.value());
  }
  for (const auto& g : src.group_by) {
    auto ge = SubstituteParamsInExpr(*g, params, std::nullopt);
    if (!ge.ok()) return ge.error();
    dst.group_by.push_back(std::move(ge.value()));
  }
  if (src.having != nullptr) {
    auto h = SubstituteParamsInExpr(*src.having, params, ColumnType::kBoolean);
    if (!h.ok()) return h.error();
    dst.having = std::move(h.value());
  }
  for (const auto& ob : src.order_by) {
    auto oe = SubstituteParamsInExpr(*ob.expr, params, std::nullopt);
    if (!oe.ok()) return oe.error();
    dst.order_by.push_back(BoundOrderBy{std::move(oe.value()), ob.desc});
  }
  return dst;
}

}  // namespace

Result<std::unique_ptr<BoundStatement>> BindPreparedParams(const BoundStatement& tmpl,
                                                           std::span<const Value> params) {
  if (params.size() != tmpl.param_count) {
    return Result<std::unique_ptr<BoundStatement>>::Err(
        ErrorCode::kInvalidArgument,
        "prepared statement parameter count mismatch: expected " +
            std::to_string(tmpl.param_count) + ", got " + std::to_string(params.size()));
  }

  auto out = std::make_unique<BoundStatement>();
  out->param_count = 0;

  if (const auto* ins = std::get_if<BoundInsert>(&tmpl.node)) {
    BoundInsert dst;
    dst.table = ins->table;
    if (ins->expr_rows.empty()) {
      dst.rows = ins->rows;
    } else {
      const auto& cols = ins->table.schema.Columns();
      dst.rows.reserve(ins->expr_rows.size());
      for (const auto& erow : ins->expr_rows) {
        std::vector<Value> full_row(cols.size(), Value::Null());
        for (std::size_t c = 0; c < cols.size(); ++c) {
          if (erow[c] == nullptr) continue;
          auto e = SubstituteParamsInExpr(*erow[c], params, cols[c].type);
          if (!e.ok()) return e.error();
          auto val = EvalBoundExpr(*e.value(), {});
          if (!val.ok()) return val.error();
          if (!CanAssign(val.value().Type(), cols[c].type)) {
            return Result<std::unique_ptr<BoundStatement>>::Err(
                ErrorCode::kInvalidArgument,
                "incompatible value type for column '" + cols[c].name + "'");
          }
          auto casted = CastValue(val.value(), cols[c].type);
          if (!casted.ok()) return casted.error();
          if (casted.value().IsNull() && !cols[c].nullable) {
            return Result<std::unique_ptr<BoundStatement>>::Err(
                ErrorCode::kInvalidArgument,
                "NULL value for NOT NULL column '" + cols[c].name + "'");
          }
          full_row[c] = std::move(casted.value());
        }
        dst.rows.push_back(std::move(full_row));
      }
    }
    out->node = std::move(dst);
    return out;
  }

  if (const auto* upd = std::get_if<BoundUpdate>(&tmpl.node)) {
    BoundUpdate dst;
    dst.table = upd->table;
    for (const auto& a : upd->assignments) {
      auto e = SubstituteParamsInExpr(*a.value, params, a.column_type);
      if (!e.ok()) return e.error();
      if (const auto* lit = std::get_if<BoundLiteral>(&e.value()->node)) {
        if (lit->value.IsNull() && !a.nullable) {
          return Result<std::unique_ptr<BoundStatement>>::Err(
              ErrorCode::kInvalidArgument,
              "NULL value for NOT NULL column '" + a.column_name + "'");
        }
      }
      dst.assignments.push_back(
          BoundAssignment{a.column_index, a.column_name, a.column_type, a.nullable, std::move(e.value())});
    }
    if (upd->where != nullptr) {
      auto w = SubstituteParamsInExpr(*upd->where, params, ColumnType::kBoolean);
      if (!w.ok()) return w.error();
      dst.where = std::move(w.value());
    }
    out->node = std::move(dst);
    return out;
  }

  if (const auto* del = std::get_if<BoundDelete>(&tmpl.node)) {
    BoundDelete dst;
    dst.table = del->table;
    if (del->where != nullptr) {
      auto w = SubstituteParamsInExpr(*del->where, params, ColumnType::kBoolean);
      if (!w.ok()) return w.error();
      dst.where = std::move(w.value());
    }
    out->node = std::move(dst);
    return out;
  }

  if (const auto* sel = std::get_if<BoundSelect>(&tmpl.node)) {
    auto s = SubstituteSelectParams(*sel, params);
    if (!s.ok()) return s.error();
    out->node = std::move(s.value());
    return out;
  }

  if (const auto* exp = std::get_if<BoundExplain>(&tmpl.node)) {
    if (exp->inner == nullptr) {
      return Result<std::unique_ptr<BoundStatement>>::Err(ErrorCode::kInvalidArgument,
                                                          "invalid EXPLAIN inner statement");
    }
    auto inner = BindPreparedParams(*exp->inner, params);
    if (!inner.ok()) return inner.error();
    out->node = BoundExplain{exp->analyze, std::move(inner.value())};
    return out;
  }

  return Result<std::unique_ptr<BoundStatement>>::Err(
      ErrorCode::kInvalidArgument, "statement type does not support prepared parameters");
}

}  // namespace reltran::sql
