#include "reltran/query_planner.hpp"

#include "reltran/heap_table.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace reltran::sql {
namespace {

void CollectColumnRefs(const BoundExpr& expr, std::vector<std::size_t>& out) {
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, BoundColumnRef>) {
          out.push_back(n.column_index);
        } else if constexpr (std::is_same_v<T, BoundUnary>) {
          CollectColumnRefs(*n.operand, out);
        } else if constexpr (std::is_same_v<T, BoundBinary>) {
          CollectColumnRefs(*n.left, out);
          CollectColumnRefs(*n.right, out);
        } else if constexpr (std::is_same_v<T, BoundIsNull>) {
          CollectColumnRefs(*n.operand, out);
        } else if constexpr (std::is_same_v<T, BoundAggregate>) {
          if (n.arg != nullptr) {
            CollectColumnRefs(*n.arg, out);
          }
        } else if constexpr (std::is_same_v<T, BoundScalarFunc>) {
          CollectColumnRefs(*n.arg, out);
        }
      },
      expr.node);
}

void RemapColumnRefs(BoundExpr& expr, const std::vector<std::size_t>& col_map) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, BoundColumnRef>) {
          if (n.column_index < col_map.size()) {
            n.column_index = col_map[n.column_index];
          }
        } else if constexpr (std::is_same_v<T, BoundUnary>) {
          RemapColumnRefs(*n.operand, col_map);
        } else if constexpr (std::is_same_v<T, BoundBinary>) {
          RemapColumnRefs(*n.left, col_map);
          RemapColumnRefs(*n.right, col_map);
        } else if constexpr (std::is_same_v<T, BoundIsNull>) {
          RemapColumnRefs(*n.operand, col_map);
        } else if constexpr (std::is_same_v<T, BoundAggregate>) {
          if (n.arg != nullptr) {
            RemapColumnRefs(*n.arg, col_map);
          }
        } else if constexpr (std::is_same_v<T, BoundScalarFunc>) {
          RemapColumnRefs(*n.arg, col_map);
        }
      },
      expr.node);
}

void ShiftColumnRefs(BoundExpr& expr, std::size_t delta_sub) {
  std::visit(
      [&](auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, BoundColumnRef>) {
          n.column_index -= delta_sub;
        } else if constexpr (std::is_same_v<T, BoundUnary>) {
          ShiftColumnRefs(*n.operand, delta_sub);
        } else if constexpr (std::is_same_v<T, BoundBinary>) {
          ShiftColumnRefs(*n.left, delta_sub);
          ShiftColumnRefs(*n.right, delta_sub);
        } else if constexpr (std::is_same_v<T, BoundIsNull>) {
          ShiftColumnRefs(*n.operand, delta_sub);
        } else if constexpr (std::is_same_v<T, BoundAggregate>) {
          if (n.arg != nullptr) {
            ShiftColumnRefs(*n.arg, delta_sub);
          }
        } else if constexpr (std::is_same_v<T, BoundScalarFunc>) {
          ShiftColumnRefs(*n.arg, delta_sub);
        }
      },
      expr.node);
}

bool IsLiteralBool(const BoundExpr& expr, bool expected) {
  if (const auto* lit = std::get_if<BoundLiteral>(&expr.node)) {
    return !lit->value.IsNull() && lit->value.Type() == ColumnType::kBoolean &&
           lit->value.AsBool() == expected;
  }
  return false;
}

bool IsProvablyFalseWhere(const BoundExpr* expr) {
  if (expr == nullptr) {
    return false;
  }
  if (const auto* lit = std::get_if<BoundLiteral>(&expr->node)) {
    if (lit->value.IsNull()) {
      return true;
    }
    if (lit->value.Type() == ColumnType::kBoolean && !lit->value.AsBool()) {
      return true;
    }
  }
  return false;
}

BoundExprPtr MakeBoolLiteral(bool v, SourceLocation loc) {
  auto e = std::make_unique<BoundExpr>();
  e->result_type = ColumnType::kBoolean;
  e->loc = loc;
  e->node = BoundLiteral{Value::Bool(v)};
  return e;
}

BoundExprPtr FoldConstants(BoundExprPtr expr) {
  if (expr == nullptr) {
    return nullptr;
  }

  const SourceLocation loc = expr->loc;
  const std::optional<ColumnType> rtype = expr->result_type;

  if (auto* u = std::get_if<BoundUnary>(&expr->node)) {
    u->operand = FoldConstants(std::move(u->operand));
    if (std::holds_alternative<BoundLiteral>(u->operand->node)) {
      auto res = EvalBoundExpr(*expr, {});
      if (res.ok()) {
        auto out = std::make_unique<BoundExpr>();
        out->result_type = res.value().IsNull() ? std::nullopt : std::optional<ColumnType>{res.value().Type()};
        out->loc = loc;
        out->node = BoundLiteral{std::move(res.value())};
        return out;
      }
    }
    return expr;
  }

  if (auto* b = std::get_if<BoundBinary>(&expr->node)) {
    b->left = FoldConstants(std::move(b->left));
    b->right = FoldConstants(std::move(b->right));

    if (b->op == BinaryOp::kAnd) {
      if (IsLiteralBool(*b->left, false) || IsLiteralBool(*b->right, false)) {
        return MakeBoolLiteral(false, loc);
      }
      if (IsLiteralBool(*b->left, true)) {
        return std::move(b->right);
      }
      if (IsLiteralBool(*b->right, true)) {
        return std::move(b->left);
      }
    } else if (b->op == BinaryOp::kOr) {
      if (IsLiteralBool(*b->left, true) || IsLiteralBool(*b->right, true)) {
        return MakeBoolLiteral(true, loc);
      }
      if (IsLiteralBool(*b->left, false)) {
        return std::move(b->right);
      }
      if (IsLiteralBool(*b->right, false)) {
        return std::move(b->left);
      }
    }

    if (std::holds_alternative<BoundLiteral>(b->left->node) &&
        std::holds_alternative<BoundLiteral>(b->right->node)) {
      auto res = EvalBoundExpr(*expr, {});
      if (res.ok()) {
        auto out = std::make_unique<BoundExpr>();
        out->result_type = res.value().IsNull() ? rtype : std::optional<ColumnType>{res.value().Type()};
        out->loc = loc;
        out->node = BoundLiteral{std::move(res.value())};
        return out;
      }
    }
    return expr;
  }

  if (auto* n = std::get_if<BoundIsNull>(&expr->node)) {
    n->operand = FoldConstants(std::move(n->operand));
    if (const auto* lit = std::get_if<BoundLiteral>(&n->operand->node)) {
      const bool result = lit->value.IsNull() ? !n->is_not_null : n->is_not_null;
      return MakeBoolLiteral(result, loc);
    }
    return expr;
  }

  if (auto* a = std::get_if<BoundAggregate>(&expr->node)) {
    if (a->arg != nullptr) {
      a->arg = FoldConstants(std::move(a->arg));
    }
    return expr;
  }

  if (auto* f = std::get_if<BoundScalarFunc>(&expr->node)) {
    f->arg = FoldConstants(std::move(f->arg));
    if (std::holds_alternative<BoundLiteral>(f->arg->node)) {
      auto res = EvalBoundExpr(*expr, {});
      if (res.ok()) {
        auto out = std::make_unique<BoundExpr>();
        out->result_type = res.value().IsNull() ? rtype : std::optional<ColumnType>{res.value().Type()};
        out->loc = loc;
        out->node = BoundLiteral{std::move(res.value())};
        return out;
      }
    }
    return expr;
  }

  return expr;
}

void SplitAndConjuncts(BoundExprPtr expr, std::vector<BoundExprPtr>& out) {
  if (expr == nullptr) {
    return;
  }
  if (auto* b = std::get_if<BoundBinary>(&expr->node)) {
    if (b->op == BinaryOp::kAnd) {
      SplitAndConjuncts(std::move(b->left), out);
      SplitAndConjuncts(std::move(b->right), out);
      return;
    }
  }
  out.push_back(std::move(expr));
}

BoundExprPtr CombineWithAnd(std::vector<BoundExprPtr> conjuncts) {
  if (conjuncts.empty()) {
    return nullptr;
  }
  BoundExprPtr acc = std::move(conjuncts[0]);
  for (std::size_t i = 1; i < conjuncts.size(); ++i) {
    auto combined = std::make_unique<BoundExpr>();
    combined->result_type = ColumnType::kBoolean;
    combined->loc = acc->loc;
    combined->node = BoundBinary{BinaryOp::kAnd, std::move(acc), std::move(conjuncts[i])};
    acc = std::move(combined);
  }
  return acc;
}

double EstimateTableRows(StorageEngine& engine, const TableMetadata& table) {
  auto heap_res = engine.OpenTable(table.name);
  if (!heap_res.ok()) {
    return 1.0;
  }
  std::size_t count = 0;
  const Status s = heap_res.value().Scan([&](RecordId, std::span<const std::byte>) {
    ++count;
    return true;
  });
  if (!s.ok()) {
    return 1.0;
  }
  return static_cast<double>(count);
}

std::optional<std::int64_t> ExtractInt64Literal(const BoundExpr& expr) {
  const auto* lit = std::get_if<BoundLiteral>(&expr.node);
  if (lit == nullptr || lit->value.IsNull()) {
    return std::nullopt;
  }
  if (lit->value.Type() == ColumnType::kInt32) {
    return static_cast<std::int64_t>(lit->value.AsInt32());
  }
  if (lit->value.Type() == ColumnType::kInt64) {
    return lit->value.AsInt64();
  }
  return std::nullopt;
}

BinaryOp FlipComparisonOp(BinaryOp op) {
  switch (op) {
    case BinaryOp::kLt:
      return BinaryOp::kGt;
    case BinaryOp::kLe:
      return BinaryOp::kGe;
    case BinaryOp::kGt:
      return BinaryOp::kLt;
    case BinaryOp::kGe:
      return BinaryOp::kLe;
    default:
      return op;
  }
}

struct IndexPredicateMatch {
  std::size_t col_index{0};
  BinaryOp op{BinaryOp::kEq};
  std::int64_t value{0};
};

std::optional<IndexPredicateMatch> MatchSimpleIntPredicate(const BoundExpr& expr) {
  const auto* b = std::get_if<BoundBinary>(&expr.node);
  if (b == nullptr) {
    return std::nullopt;
  }
  if (b->op != BinaryOp::kEq && b->op != BinaryOp::kLt && b->op != BinaryOp::kLe &&
      b->op != BinaryOp::kGt && b->op != BinaryOp::kGe) {
    return std::nullopt;
  }
  if (const auto* col = std::get_if<BoundColumnRef>(&b->left->node)) {
    if (const auto val = ExtractInt64Literal(*b->right); val.has_value()) {
      return IndexPredicateMatch{col->column_index, b->op, *val};
    }
  }
  if (const auto* col = std::get_if<BoundColumnRef>(&b->right->node)) {
    if (const auto val = ExtractInt64Literal(*b->left); val.has_value()) {
      return IndexPredicateMatch{col->column_index, FlipComparisonOp(b->op), *val};
    }
  }
  return std::nullopt;
}

PhysicalPlanNode BuildTableScanPlan(const TableMetadata& table,
                                    double base_rows,
                                    std::vector<BoundExprPtr> pushed_conjuncts,
                                    StorageEngine& engine,
                                    bool optimize,
                                    bool allow_index_scan) {
  const std::vector<IndexMetadata> indexes = engine.GetCatalog().ListIndexesForTable(table.id);

  if (optimize && allow_index_scan && !indexes.empty() && !pushed_conjuncts.empty()) {
    // 1. Try IndexPointScan (col = const)
    for (const auto& idx : indexes) {
      const auto col_idx_opt = table.schema.FindColumn(idx.column_name);
      if (!col_idx_opt.has_value()) continue;
      const std::size_t idx_col = *col_idx_opt;
      const Column& col_def = table.schema.Columns()[idx_col];
      if (col_def.type != ColumnType::kInt32 && col_def.type != ColumnType::kInt64) {
        continue;
      }
      for (std::size_t ci = 0; ci < pushed_conjuncts.size(); ++ci) {
        const auto m = MatchSimpleIntPredicate(*pushed_conjuncts[ci]);
        if (m.has_value() && m->col_index == idx_col && m->op == BinaryOp::kEq) {
          if (col_def.type == ColumnType::kInt32 &&
              (m->value < std::numeric_limits<std::int32_t>::min() ||
               m->value > std::numeric_limits<std::int32_t>::max())) {
            continue;
          }
          PhysicalPlanNode scan;
          scan.kind = PhysicalPlanKind::kIndexPointScan;
          scan.operator_name = "IndexPointScan";
          scan.description = "IndexPointScan(" + table.name + " USING " + idx.name +
                             ", key=" + std::to_string(m->value) + ")";
          scan.estimated_rows = idx.unique ? 1.0 : std::max(1.0, base_rows * 0.1);
          scan.estimated_cost = 2.0 + scan.estimated_rows;
          scan.table = table;
          scan.index = idx;
          scan.index_low = m->value;

          // Remove the exact point predicate from residual filter
          pushed_conjuncts.erase(pushed_conjuncts.begin() + static_cast<std::ptrdiff_t>(ci));
          if (!pushed_conjuncts.empty()) {
            PhysicalPlanNode filter;
            filter.kind = PhysicalPlanKind::kFilter;
            filter.operator_name = "Filter";
            filter.description = "Filter";
            filter.estimated_rows = std::max(1.0, scan.estimated_rows * 0.5);
            filter.estimated_cost = scan.estimated_cost + scan.estimated_rows * 0.1;
            filter.predicate = CombineWithAnd(std::move(pushed_conjuncts));
            filter.children.push_back(std::move(scan));
            return filter;
          }
          return scan;
        }
      }
    }

    // 2. Try IndexRangeScan (col >/>=/</<= const)
    for (const auto& idx : indexes) {
      const auto col_idx_opt = table.schema.FindColumn(idx.column_name);
      if (!col_idx_opt.has_value()) continue;
      const std::size_t idx_col = *col_idx_opt;
      const Column& col_def = table.schema.Columns()[idx_col];
      if (col_def.type != ColumnType::kInt32 && col_def.type != ColumnType::kInt64) {
        continue;
      }
      bool has_range = false;
      std::int64_t low = std::numeric_limits<std::int64_t>::min();
      std::int64_t high = std::numeric_limits<std::int64_t>::max();
      bool inc_low = true;
      bool inc_high = true;

      for (const auto& conj : pushed_conjuncts) {
        const auto m = MatchSimpleIntPredicate(*conj);
        if (m.has_value() && m->col_index == idx_col && m->op != BinaryOp::kEq) {
          has_range = true;
          if (m->op == BinaryOp::kGt) {
            if (m->value >= low) {
              low = m->value;
              inc_low = false;
            }
          } else if (m->op == BinaryOp::kGe) {
            if (m->value > low) {
              low = m->value;
              inc_low = true;
            }
          } else if (m->op == BinaryOp::kLt) {
            if (m->value <= high) {
              high = m->value;
              inc_high = false;
            }
          } else if (m->op == BinaryOp::kLe) {
            if (m->value < high) {
              high = m->value;
              inc_high = true;
            }
          }
        }
      }

      if (has_range) {
        std::vector<BoundExprPtr> residual;
        for (auto& conj : pushed_conjuncts) {
          const auto m = MatchSimpleIntPredicate(*conj);
          if (!(m.has_value() && m->col_index == idx_col && m->op != BinaryOp::kEq)) {
            residual.push_back(std::move(conj));
          }
        }
        PhysicalPlanNode scan;
        scan.kind = PhysicalPlanKind::kIndexRangeScan;
        scan.operator_name = "IndexRangeScan";
        scan.description = "IndexRangeScan(" + table.name + " USING " + idx.name + ")";
        scan.estimated_rows = std::max(1.0, base_rows * 0.25);
        scan.estimated_cost = 3.0 + scan.estimated_rows;
        scan.table = table;
        scan.index = idx;
        scan.index_low = low;
        scan.index_high = high;
        scan.index_include_low = inc_low;
        scan.index_include_high = inc_high;

        if (!residual.empty()) {
          PhysicalPlanNode filter;
          filter.kind = PhysicalPlanKind::kFilter;
          filter.operator_name = "Filter";
          filter.description = "Filter";
          filter.estimated_rows = std::max(1.0, scan.estimated_rows * 0.5);
          filter.estimated_cost = scan.estimated_cost + scan.estimated_rows * 0.1;
          filter.predicate = CombineWithAnd(std::move(residual));
          filter.children.push_back(std::move(scan));
          return filter;
        }
        return scan;
      }
    }
  }

  PhysicalPlanNode seq;
  seq.kind = PhysicalPlanKind::kSeqScan;
  seq.operator_name = "SeqScan";
  seq.description = "SeqScan(" + table.name + ")";
  seq.estimated_rows = std::max(0.0, base_rows);
  seq.estimated_cost = std::max(1.0, base_rows);
  seq.table = table;

  if (!pushed_conjuncts.empty()) {
    PhysicalPlanNode filter;
    filter.kind = PhysicalPlanKind::kFilter;
    filter.operator_name = "Filter";
    filter.description = "Filter";
    filter.estimated_rows = std::max(1.0, base_rows * 0.3);
    filter.estimated_cost = seq.estimated_cost + base_rows * 0.1;
    filter.predicate = CombineWithAnd(std::move(pushed_conjuncts));
    filter.children.push_back(std::move(seq));
    return filter;
  }
  return seq;
}

bool ReferencesOnlyRange(const BoundExpr& expr, std::size_t lo, std::size_t hi) {
  std::vector<std::size_t> refs;
  CollectColumnRefs(expr, refs);
  for (const std::size_t idx : refs) {
    if (idx < lo || idx >= hi) {
      return false;
    }
  }
  return true;
}

bool ReferencesAnyInRange(const BoundExpr& expr, std::size_t lo, std::size_t hi) {
  std::vector<std::size_t> refs;
  CollectColumnRefs(expr, refs);
  for (const std::size_t idx : refs) {
    if (idx >= lo && idx < hi) {
      return true;
    }
  }
  return false;
}

PhysicalPlanNode BuildJoinNode(PhysicalPlanNode left,
                               PhysicalPlanNode right,
                               JoinType join_type,
                               std::size_t left_col_count,
                               std::size_t right_col_count,
                               std::vector<BoundExprPtr> on_conjuncts,
                               bool optimize) {
  if (optimize && (join_type == JoinType::kInner || join_type == JoinType::kLeft)) {
    for (std::size_t i = 0; i < on_conjuncts.size(); ++i) {
      auto* b = std::get_if<BoundBinary>(&on_conjuncts[i]->node);
      if (b == nullptr || b->op != BinaryOp::kEq) {
        continue;
      }
      const bool left_is_l = ReferencesOnlyRange(*b->left, 0, left_col_count) &&
                             ReferencesAnyInRange(*b->left, 0, left_col_count);
      const bool right_is_r = ReferencesOnlyRange(*b->right, left_col_count,
                                                  left_col_count + right_col_count) &&
                              ReferencesAnyInRange(*b->right, left_col_count,
                                                   left_col_count + right_col_count);

      const bool left_is_r = ReferencesOnlyRange(*b->left, left_col_count,
                                                 left_col_count + right_col_count) &&
                             ReferencesAnyInRange(*b->left, left_col_count,
                                                  left_col_count + right_col_count);
      const bool right_is_l = ReferencesOnlyRange(*b->right, 0, left_col_count) &&
                              ReferencesAnyInRange(*b->right, 0, left_col_count);

      BoundExprPtr lkey;
      BoundExprPtr rkey;
      if (left_is_l && right_is_r) {
        lkey = CloneBoundExpr(*b->left);
        rkey = CloneBoundExpr(*b->right);
      } else if (left_is_r && right_is_l) {
        lkey = CloneBoundExpr(*b->right);
        rkey = CloneBoundExpr(*b->left);
      }

      if (lkey != nullptr && rkey != nullptr && lkey->result_type.has_value() &&
          lkey->result_type == rkey->result_type) {
        ShiftColumnRefs(*rkey, left_col_count);
        on_conjuncts.erase(on_conjuncts.begin() + static_cast<std::ptrdiff_t>(i));

        PhysicalPlanNode hj;
        hj.kind = PhysicalPlanKind::kHashJoin;
        hj.operator_name = "HashJoin";
        hj.description =
            std::string("HashJoin(") + (join_type == JoinType::kLeft ? "LEFT" : "INNER") + ")";
        hj.estimated_rows =
            std::max(1.0, std::max(left.estimated_rows, right.estimated_rows));
        hj.estimated_cost =
            left.estimated_cost + right.estimated_cost + left.estimated_rows + right.estimated_rows * 1.5;
        hj.join_type = join_type;
        hj.right_col_count = right_col_count;
        hj.left_key = std::move(lkey);
        hj.right_key = std::move(rkey);
        hj.residual_predicate = CombineWithAnd(std::move(on_conjuncts));
        hj.children.push_back(std::move(left));
        hj.children.push_back(std::move(right));
        return hj;
      }
    }
  }

  PhysicalPlanNode nlj;
  nlj.kind = PhysicalPlanKind::kNestedLoopJoin;
  nlj.operator_name = "NestedLoopJoin";
  const char* jname = "INNER";
  if (join_type == JoinType::kLeft) jname = "LEFT";
  else if (join_type == JoinType::kCross) jname = "CROSS";
  nlj.description = std::string("NestedLoopJoin(") + jname + ")";
  nlj.estimated_rows =
      std::max(1.0, left.estimated_rows * std::max(1.0, right.estimated_rows) * 0.2);
  nlj.estimated_cost =
      left.estimated_cost + right.estimated_cost + left.estimated_rows * std::max(1.0, right.estimated_rows);
  nlj.join_type = join_type;
  nlj.right_col_count = right_col_count;
  nlj.predicate = CombineWithAnd(std::move(on_conjuncts));
  nlj.children.push_back(std::move(left));
  nlj.children.push_back(std::move(right));
  return nlj;
}

LogicalPlanNode PhysicalToLogicalSummary(const PhysicalPlanNode& p) {
  LogicalPlanNode l;
  switch (p.kind) {
    case PhysicalPlanKind::kEmpty:
      l.kind = LogicalPlanKind::kEmpty;
      break;
    case PhysicalPlanKind::kValues:
      l.kind = LogicalPlanKind::kValues;
      break;
    case PhysicalPlanKind::kSeqScan:
    case PhysicalPlanKind::kIndexPointScan:
    case PhysicalPlanKind::kIndexRangeScan:
      l.kind = LogicalPlanKind::kScan;
      break;
    case PhysicalPlanKind::kFilter:
      l.kind = LogicalPlanKind::kFilter;
      break;
    case PhysicalPlanKind::kNestedLoopJoin:
    case PhysicalPlanKind::kHashJoin:
      l.kind = LogicalPlanKind::kJoin;
      break;
    case PhysicalPlanKind::kHashAggregate:
      l.kind = LogicalPlanKind::kAggregate;
      break;
    case PhysicalPlanKind::kSort:
      l.kind = LogicalPlanKind::kSort;
      break;
    case PhysicalPlanKind::kProjection:
      l.kind = LogicalPlanKind::kProjection;
      break;
    case PhysicalPlanKind::kDistinct:
      l.kind = LogicalPlanKind::kDistinct;
      break;
    case PhysicalPlanKind::kOffset:
      l.kind = LogicalPlanKind::kOffset;
      break;
    case PhysicalPlanKind::kLimit:
      l.kind = LogicalPlanKind::kLimit;
      break;
  }
  l.description = p.description;
  l.estimated_rows = p.estimated_rows;
  l.children.reserve(p.children.size());
  for (const auto& c : p.children) {
    l.children.push_back(PhysicalToLogicalSummary(c));
  }
  return l;
}

void FormatPlanRecursive(const PhysicalPlanNode& plan,
                         const PhysicalOperator* op,
                         bool analyze,
                         int indent,
                         std::ostringstream& oss) {
  for (int i = 0; i < indent; ++i) {
    oss << "  ";
  }
  if (indent > 0) {
    oss << "-> ";
  }
  oss << plan.description << " (est_rows=" << std::fixed << std::setprecision(1)
      << plan.estimated_rows << ", est_cost=" << plan.estimated_cost;
  if (analyze && op != nullptr) {
    const double ms = static_cast<double>(op->ElapsedNs()) / 1e6;
    oss << ", actual_rows=" << op->RowsProduced() << ", actual_ms=" << std::setprecision(3) << ms;
  }
  oss << ")\n";

  const auto op_children = (op != nullptr) ? op->Children() : std::vector<const PhysicalOperator*>{};
  for (std::size_t i = 0; i < plan.children.size(); ++i) {
    const PhysicalOperator* child_op = (i < op_children.size()) ? op_children[i] : nullptr;
    FormatPlanRecursive(plan.children[i], child_op, analyze, indent + 1, oss);
  }
}

}  // namespace

Result<QueryPlan> BuildQueryPlan(const BoundSelect& select,
                                 StorageEngine& engine,
                                 bool optimize,
                                 bool allow_index_scan) {
  std::vector<std::string> col_names;
  std::vector<BoundProjection> projs;
  col_names.reserve(select.projections.size());
  projs.reserve(select.projections.size());
  for (const auto& p : select.projections) {
    col_names.push_back(p.output_name);
    BoundExprPtr pe = CloneBoundExpr(*p.expr);
    if (optimize) {
      pe = FoldConstants(std::move(pe));
    }
    projs.push_back(BoundProjection{p.output_name, std::move(pe)});
  }

  BoundExprPtr where_expr = select.where ? CloneBoundExpr(*select.where) : nullptr;
  if (optimize && where_expr != nullptr) {
    where_expr = FoldConstants(std::move(where_expr));
  }

  std::vector<BoundExprPtr> group_by;
  group_by.reserve(select.group_by.size());
  for (const auto& g : select.group_by) {
    BoundExprPtr ge = CloneBoundExpr(*g);
    if (optimize) {
      ge = FoldConstants(std::move(ge));
    }
    group_by.push_back(std::move(ge));
  }

  BoundExprPtr having_expr = select.having ? CloneBoundExpr(*select.having) : nullptr;
  if (optimize && having_expr != nullptr) {
    having_expr = FoldConstants(std::move(having_expr));
  }

  std::vector<BoundOrderBy> order_by;
  order_by.reserve(select.order_by.size());
  for (const auto& ob : select.order_by) {
    BoundExprPtr oe = CloneBoundExpr(*ob.expr);
    if (optimize) {
      oe = FoldConstants(std::move(oe));
    }
    order_by.push_back(BoundOrderBy{std::move(oe), ob.desc});
  }

  // Scan elimination for provably false WHERE on non-aggregate queries
  PhysicalPlanNode root;
  if (optimize && !select.has_aggregates && IsProvablyFalseWhere(where_expr.get())) {
    root.kind = PhysicalPlanKind::kEmpty;
    root.operator_name = "Empty";
    root.description = "Empty(provably false WHERE)";
    root.estimated_rows = 0.0;
    root.estimated_cost = 0.0;
  } else if (select.tables.empty()) {
    root.kind = PhysicalPlanKind::kValues;
    root.operator_name = "Values";
    root.description = "Values(1 row)";
    root.estimated_rows = 1.0;
    root.estimated_cost = 1.0;
    if (where_expr != nullptr && !(optimize && IsLiteralBool(*where_expr, true))) {
      PhysicalPlanNode filter;
      filter.kind = PhysicalPlanKind::kFilter;
      filter.operator_name = "Filter";
      filter.description = "Filter";
      filter.estimated_rows = 1.0;
      filter.estimated_cost = 1.1;
      filter.predicate = std::move(where_expr);
      filter.children.push_back(std::move(root));
      root = std::move(filter);
    }
  } else {
    // Collect tables and joins
    struct TableEntry {
      TableMetadata table;
      std::size_t old_offset{0};
      std::size_t col_count{0};
      double est_rows{1.0};
      std::size_t orig_idx{0};
    };

    std::vector<TableEntry> entries;
    entries.push_back(TableEntry{select.tables[0].table, select.tables[0].column_offset,
                                 select.tables[0].table.schema.ColumnCount(),
                                 EstimateTableRows(engine, select.tables[0].table), 0});
    for (std::size_t i = 0; i < select.joins.size(); ++i) {
      const auto& t = select.joins[i].right;
      entries.push_back(TableEntry{t.table, t.column_offset, t.table.schema.ColumnCount(),
                                   EstimateTableRows(engine, t.table), i + 1});
    }

    const bool all_inner =
        optimize && !select.joins.empty() &&
        std::all_of(select.joins.begin(), select.joins.end(),
                    [](const BoundJoin& j) { return j.type == JoinType::kInner; });

    std::vector<BoundExprPtr> where_conjuncts;
    if (where_expr != nullptr && !(optimize && IsLiteralBool(*where_expr, true))) {
      SplitAndConjuncts(std::move(where_expr), where_conjuncts);
    }

    if (all_inner) {
      // Order tables by estimated row count ascending (stable tie-break by orig_idx)
      std::vector<std::size_t> perm(entries.size());
      for (std::size_t i = 0; i < perm.size(); ++i) perm[i] = i;
      std::stable_sort(perm.begin(), perm.end(), [&](std::size_t a, std::size_t b) {
        return entries[a].est_rows < entries[b].est_rows;
      });

      std::size_t total_cols = 0;
      for (const auto& e : entries) total_cols += e.col_count;

      std::vector<std::size_t> col_map(total_cols, 0);
      std::vector<TableEntry> ordered;
      ordered.reserve(entries.size());
      std::size_t running_offset = 0;
      for (const std::size_t idx : perm) {
        const auto& e = entries[idx];
        for (std::size_t c = 0; c < e.col_count; ++c) {
          col_map[e.old_offset + c] = running_offset + c;
        }
        TableEntry ne = e;
        ne.old_offset = running_offset;
        running_offset += e.col_count;
        ordered.push_back(std::move(ne));
      }

      // Remap all expressions to new column layout
      for (auto& p : projs) RemapColumnRefs(*p.expr, col_map);
      for (auto& g : group_by) RemapColumnRefs(*g, col_map);
      if (having_expr != nullptr) RemapColumnRefs(*having_expr, col_map);
      for (auto& ob : order_by) RemapColumnRefs(*ob.expr, col_map);
      for (auto& wc : where_conjuncts) RemapColumnRefs(*wc, col_map);

      // Move all INNER JOIN ON conditions into join_conjuncts
      std::vector<BoundExprPtr> join_conjuncts;
      for (const auto& j : select.joins) {
        if (j.on_condition != nullptr) {
          BoundExprPtr jc = FoldConstants(CloneBoundExpr(*j.on_condition));
          RemapColumnRefs(*jc, col_map);
          SplitAndConjuncts(std::move(jc), join_conjuncts);
        }
      }
      // Combine where_conjuncts and join_conjuncts for inner joins
      for (auto& jc : join_conjuncts) {
        where_conjuncts.push_back(std::move(jc));
      }

      // Push single-table conjuncts to base scans
      std::vector<std::vector<BoundExprPtr>> per_table_preds(ordered.size());
      std::vector<BoundExprPtr> remaining_preds;
      for (auto& pred : where_conjuncts) {
        bool pushed = false;
        for (std::size_t ti = 0; ti < ordered.size(); ++ti) {
          const std::size_t lo = ordered[ti].old_offset;
          const std::size_t hi = lo + ordered[ti].col_count;
          if (ReferencesOnlyRange(*pred, lo, hi) && ReferencesAnyInRange(*pred, lo, hi)) {
            ShiftColumnRefs(*pred, lo);
            per_table_preds[ti].push_back(std::move(pred));
            pushed = true;
            break;
          }
        }
        if (!pushed) {
          remaining_preds.push_back(std::move(pred));
        }
      }

      root = BuildTableScanPlan(ordered[0].table, ordered[0].est_rows,
                                std::move(per_table_preds[0]), engine, optimize,
                                allow_index_scan);
      std::size_t left_cols = ordered[0].col_count;
      for (std::size_t ti = 1; ti < ordered.size(); ++ti) {
        PhysicalPlanNode right = BuildTableScanPlan(ordered[ti].table, ordered[ti].est_rows,
                                                    std::move(per_table_preds[ti]), engine,
                                                    optimize, allow_index_scan);
        const std::size_t right_cols = ordered[ti].col_count;
        const std::size_t total_so_far = left_cols + right_cols;

        std::vector<BoundExprPtr> step_on;
        std::vector<BoundExprPtr> still_remaining;
        for (auto& pred : remaining_preds) {
          if (ReferencesOnlyRange(*pred, 0, total_so_far)) {
            step_on.push_back(std::move(pred));
          } else {
            still_remaining.push_back(std::move(pred));
          }
        }
        remaining_preds = std::move(still_remaining);
        root = BuildJoinNode(std::move(root), std::move(right), JoinType::kInner, left_cols,
                             right_cols, std::move(step_on), optimize);
        left_cols = total_so_far;
      }

      if (!remaining_preds.empty()) {
        PhysicalPlanNode filter;
        filter.kind = PhysicalPlanKind::kFilter;
        filter.operator_name = "Filter";
        filter.description = "Filter";
        filter.estimated_rows = std::max(1.0, root.estimated_rows * 0.3);
        filter.estimated_cost = root.estimated_cost + root.estimated_rows * 0.1;
        filter.predicate = CombineWithAnd(std::move(remaining_preds));
        filter.children.push_back(std::move(root));
        root = std::move(filter);
      }
    } else {
      // Preserve join order (single table or contains LEFT/CROSS joins)
      std::vector<bool> can_push_where(entries.size(), false);
      can_push_where[0] = true;
      for (std::size_t i = 0; i < select.joins.size(); ++i) {
        if (select.joins[i].type == JoinType::kInner && can_push_where[i]) {
          can_push_where[i + 1] = true;
        }
      }

      std::vector<std::vector<BoundExprPtr>> per_table_preds(entries.size());
      std::vector<BoundExprPtr> top_preds;
      if (optimize) {
        for (auto& pred : where_conjuncts) {
          bool pushed = false;
          for (std::size_t ti = 0; ti < entries.size(); ++ti) {
            if (!can_push_where[ti]) continue;
            const std::size_t lo = entries[ti].old_offset;
            const std::size_t hi = lo + entries[ti].col_count;
            if (ReferencesOnlyRange(*pred, lo, hi) && ReferencesAnyInRange(*pred, lo, hi)) {
              ShiftColumnRefs(*pred, lo);
              per_table_preds[ti].push_back(std::move(pred));
              pushed = true;
              break;
            }
          }
          if (!pushed) {
            top_preds.push_back(std::move(pred));
          }
        }
      } else {
        top_preds = std::move(where_conjuncts);
      }

      root = BuildTableScanPlan(entries[0].table, entries[0].est_rows,
                                std::move(per_table_preds[0]), engine, optimize,
                                allow_index_scan);
      std::size_t left_cols = entries[0].col_count;
      for (std::size_t i = 0; i < select.joins.size(); ++i) {
        const auto& j = select.joins[i];
        PhysicalPlanNode right = BuildTableScanPlan(entries[i + 1].table, entries[i + 1].est_rows,
                                                    std::move(per_table_preds[i + 1]), engine,
                                                    optimize, allow_index_scan);
        std::vector<BoundExprPtr> on_conj;
        if (j.on_condition != nullptr) {
          BoundExprPtr oc = CloneBoundExpr(*j.on_condition);
          if (optimize) oc = FoldConstants(std::move(oc));
          SplitAndConjuncts(std::move(oc), on_conj);
        }
        root = BuildJoinNode(std::move(root), std::move(right), j.type, left_cols,
                             entries[i + 1].col_count, std::move(on_conj), optimize);
        left_cols += entries[i + 1].col_count;
      }

      if (!top_preds.empty()) {
        PhysicalPlanNode filter;
        filter.kind = PhysicalPlanKind::kFilter;
        filter.operator_name = "Filter";
        filter.description = "Filter";
        filter.estimated_rows = std::max(1.0, root.estimated_rows * 0.3);
        filter.estimated_cost = root.estimated_cost + root.estimated_rows * 0.1;
        filter.predicate = CombineWithAnd(std::move(top_preds));
        filter.children.push_back(std::move(root));
        root = std::move(filter);
      }
    }
  }

  // Aggregation / Sort / Projection
  if (select.has_aggregates) {
    PhysicalPlanNode agg;
    agg.kind = PhysicalPlanKind::kHashAggregate;
    agg.operator_name = "HashAggregate";
    agg.description = "HashAggregate";
    agg.estimated_rows = group_by.empty() ? 1.0 : std::max(1.0, root.estimated_rows * 0.25);
    agg.estimated_cost = root.estimated_cost + root.estimated_rows;
    agg.group_by = std::move(group_by);
    agg.having = std::move(having_expr);
    agg.projections = std::move(projs);
    agg.children.push_back(std::move(root));
    root = std::move(agg);

    if (!order_by.empty()) {
      std::vector<BoundOrderBy> post_ob;
      for (const auto& ob : order_by) {
        std::optional<std::size_t> matched_col;
        for (std::size_t i = 0; i < root.projections.size(); ++i) {
          const auto& pe = *root.projections[i].expr;
          if (ob.expr->node.index() == pe.node.index()) {
            if (const auto* oc = std::get_if<BoundColumnRef>(&ob.expr->node)) {
              if (oc->column_index == std::get<BoundColumnRef>(pe.node).column_index) {
                matched_col = i;
                break;
              }
            } else if (const auto* oa = std::get_if<BoundAggregate>(&ob.expr->node)) {
              const auto& pa = std::get<BoundAggregate>(pe.node);
              if (oa->kind == pa.kind) {
                matched_col = i;
                break;
              }
            }
          }
        }
        if (!matched_col.has_value()) {
          return Result<QueryPlan>::Err(
              ErrorCode::kInvalidArgument,
              "ORDER BY in aggregate query must reference a projected column or alias");
        }
        auto ref = std::make_unique<BoundExpr>();
        ref->result_type = root.projections[*matched_col].expr->result_type;
        ref->node = BoundColumnRef{"", root.projections[*matched_col].output_name, *matched_col,
                                   ref->result_type};
        post_ob.push_back(BoundOrderBy{std::move(ref), ob.desc});
      }
      PhysicalPlanNode sort;
      sort.kind = PhysicalPlanKind::kSort;
      sort.operator_name = "Sort";
      sort.description = "Sort";
      sort.estimated_rows = root.estimated_rows;
      sort.estimated_cost = root.estimated_cost + root.estimated_rows * std::log2(std::max(2.0, root.estimated_rows));
      sort.order_by = std::move(post_ob);
      sort.children.push_back(std::move(root));
      root = std::move(sort);
    }
  } else {
    if (!order_by.empty()) {
      PhysicalPlanNode sort;
      sort.kind = PhysicalPlanKind::kSort;
      sort.operator_name = "Sort";
      sort.description = "Sort";
      sort.estimated_rows = root.estimated_rows;
      sort.estimated_cost = root.estimated_cost + root.estimated_rows * std::log2(std::max(2.0, root.estimated_rows));
      sort.order_by = std::move(order_by);
      sort.children.push_back(std::move(root));
      root = std::move(sort);
    }

    PhysicalPlanNode proj;
    proj.kind = PhysicalPlanKind::kProjection;
    proj.operator_name = "Projection";
    proj.description = "Projection(" + std::to_string(projs.size()) + " cols)";
    proj.estimated_rows = root.estimated_rows;
    proj.estimated_cost = root.estimated_cost + root.estimated_rows * 0.05;
    proj.projections = std::move(projs);
    proj.children.push_back(std::move(root));
    root = std::move(proj);
  }

  if (select.distinct) {
    PhysicalPlanNode dist;
    dist.kind = PhysicalPlanKind::kDistinct;
    dist.operator_name = "Distinct";
    dist.description = "Distinct";
    dist.estimated_rows = std::max(1.0, root.estimated_rows * 0.5);
    dist.estimated_cost = root.estimated_cost + root.estimated_rows * 0.2;
    dist.children.push_back(std::move(root));
    root = std::move(dist);
  }

  if (select.offset.has_value()) {
    PhysicalPlanNode off;
    off.kind = PhysicalPlanKind::kOffset;
    off.operator_name = "Offset";
    off.description = "Offset(" + std::to_string(*select.offset) + ")";
    off.estimated_rows = std::max(0.0, root.estimated_rows - static_cast<double>(*select.offset));
    off.estimated_cost = root.estimated_cost;
    off.limit_or_offset = *select.offset;
    off.children.push_back(std::move(root));
    root = std::move(off);
  }

  if (select.limit.has_value()) {
    PhysicalPlanNode lim;
    lim.kind = PhysicalPlanKind::kLimit;
    lim.operator_name = "Limit";
    lim.description = "Limit(" + std::to_string(*select.limit) + ")";
    lim.estimated_rows = std::min(root.estimated_rows, static_cast<double>(*select.limit));
    lim.estimated_cost = root.estimated_cost;
    lim.limit_or_offset = *select.limit;
    lim.children.push_back(std::move(root));
    root = std::move(lim);
  }

  QueryPlan plan;
  plan.logical_root = PhysicalToLogicalSummary(root);
  plan.physical_root = std::move(root);
  plan.output_column_names = std::move(col_names);
  return plan;
}

Result<OperatorPtr> BuildPhysicalOperators(const PhysicalPlanNode& plan, ExecutionContext& ctx) {
  switch (plan.kind) {
    case PhysicalPlanKind::kEmpty:
      return OperatorPtr(std::make_unique<ValuesExecutor>(ctx, std::vector<std::vector<Value>>{}));
    case PhysicalPlanKind::kValues:
      return OperatorPtr(std::make_unique<ValuesExecutor>(ctx, std::vector<std::vector<Value>>{{}}));
    case PhysicalPlanKind::kSeqScan:
      return OperatorPtr(std::make_unique<SeqScanExecutor>(ctx, *plan.table));
    case PhysicalPlanKind::kIndexPointScan:
      return OperatorPtr(std::make_unique<IndexPointScanExecutor>(ctx, *plan.table, *plan.index,
                                                                  plan.index_low));
    case PhysicalPlanKind::kIndexRangeScan:
      return OperatorPtr(std::make_unique<IndexRangeScanExecutor>(
          ctx, *plan.table, *plan.index, plan.index_low, plan.index_high,
          plan.index_include_low, plan.index_include_high));
    case PhysicalPlanKind::kFilter: {
      auto child = BuildPhysicalOperators(plan.children[0], ctx);
      if (!child.ok()) return child.error();
      return OperatorPtr(std::make_unique<FilterExecutor>(
          ctx, std::move(child.value()), CloneBoundExpr(*plan.predicate)));
    }
    case PhysicalPlanKind::kNestedLoopJoin: {
      auto left = BuildPhysicalOperators(plan.children[0], ctx);
      if (!left.ok()) return left.error();
      auto right = BuildPhysicalOperators(plan.children[1], ctx);
      if (!right.ok()) return right.error();
      BoundExprPtr pred = plan.predicate ? CloneBoundExpr(*plan.predicate) : nullptr;
      return OperatorPtr(std::make_unique<NestedLoopJoinExecutor>(
          ctx, std::move(left.value()), std::move(right.value()), plan.join_type,
          plan.right_col_count, std::move(pred)));
    }
    case PhysicalPlanKind::kHashJoin: {
      auto left = BuildPhysicalOperators(plan.children[0], ctx);
      if (!left.ok()) return left.error();
      auto right = BuildPhysicalOperators(plan.children[1], ctx);
      if (!right.ok()) return right.error();
      BoundExprPtr res = plan.residual_predicate ? CloneBoundExpr(*plan.residual_predicate) : nullptr;
      return OperatorPtr(std::make_unique<HashJoinExecutor>(
          ctx, std::move(left.value()), std::move(right.value()), plan.join_type,
          plan.right_col_count, CloneBoundExpr(*plan.left_key), CloneBoundExpr(*plan.right_key),
          std::move(res)));
    }
    case PhysicalPlanKind::kHashAggregate: {
      auto child = BuildPhysicalOperators(plan.children[0], ctx);
      if (!child.ok()) return child.error();
      std::vector<BoundExprPtr> gb;
      gb.reserve(plan.group_by.size());
      for (const auto& g : plan.group_by) gb.push_back(CloneBoundExpr(*g));
      BoundExprPtr having = plan.having ? CloneBoundExpr(*plan.having) : nullptr;
      std::vector<BoundProjection> projs;
      projs.reserve(plan.projections.size());
      for (const auto& p : plan.projections) {
        projs.push_back(BoundProjection{p.output_name, CloneBoundExpr(*p.expr)});
      }
      return OperatorPtr(std::make_unique<HashAggregateExecutor>(
          ctx, std::move(child.value()), std::move(gb), std::move(having), std::move(projs)));
    }
    case PhysicalPlanKind::kSort: {
      auto child = BuildPhysicalOperators(plan.children[0], ctx);
      if (!child.ok()) return child.error();
      std::vector<BoundOrderBy> obs;
      obs.reserve(plan.order_by.size());
      for (const auto& ob : plan.order_by) {
        obs.push_back(BoundOrderBy{CloneBoundExpr(*ob.expr), ob.desc});
      }
      return OperatorPtr(std::make_unique<SortExecutor>(ctx, std::move(child.value()), std::move(obs)));
    }
    case PhysicalPlanKind::kProjection: {
      auto child = BuildPhysicalOperators(plan.children[0], ctx);
      if (!child.ok()) return child.error();
      std::vector<BoundProjection> projs;
      projs.reserve(plan.projections.size());
      for (const auto& p : plan.projections) {
        projs.push_back(BoundProjection{p.output_name, CloneBoundExpr(*p.expr)});
      }
      return OperatorPtr(std::make_unique<ProjectionExecutor>(
          ctx, std::move(child.value()), std::move(projs)));
    }
    case PhysicalPlanKind::kDistinct: {
      auto child = BuildPhysicalOperators(plan.children[0], ctx);
      if (!child.ok()) return child.error();
      return OperatorPtr(std::make_unique<DistinctExecutor>(ctx, std::move(child.value())));
    }
    case PhysicalPlanKind::kOffset: {
      auto child = BuildPhysicalOperators(plan.children[0], ctx);
      if (!child.ok()) return child.error();
      return OperatorPtr(std::make_unique<OffsetExecutor>(ctx, std::move(child.value()),
                                                          plan.limit_or_offset));
    }
    case PhysicalPlanKind::kLimit: {
      auto child = BuildPhysicalOperators(plan.children[0], ctx);
      if (!child.ok()) return child.error();
      return OperatorPtr(std::make_unique<LimitExecutor>(ctx, std::move(child.value()),
                                                         plan.limit_or_offset));
    }
  }
  return Result<OperatorPtr>::Err(ErrorCode::kInternalError, "Unsupported PhysicalPlanKind");
}

std::string FormatExplainPlan(const PhysicalPlanNode& plan,
                              const PhysicalOperator* root_op,
                              bool analyze,
                              double total_ms) {
  std::ostringstream oss;
  FormatPlanRecursive(plan, root_op, analyze, 0, oss);
  if (analyze) {
    oss << "Execution time: " << std::fixed << std::setprecision(3) << total_ms << " ms\n";
  }
  return oss.str();
}

}  // namespace reltran::sql
