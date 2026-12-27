#include "reltran/query_operators_ext.hpp"

#include <algorithm>
#include <chrono>
#include <unordered_map>

namespace reltran::sql {

namespace {

class ScopedOpTimer {
 public:
  ScopedOpTimer(bool enabled, std::uint64_t& out_ns) noexcept
      : enabled_(enabled), out_ns_(out_ns) {
    if (enabled_) start_ = std::chrono::steady_clock::now();
  }
  ~ScopedOpTimer() {
    if (enabled_) {
      out_ns_ += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::steady_clock::now() - start_)
              .count());
    }
  }

 private:
  bool enabled_;
  std::uint64_t& out_ns_;
  std::chrono::steady_clock::time_point start_;
};

struct AggState {
  std::int64_t count_all{0};
  std::int64_t count_non_null{0};
  std::int64_t int_sum{0};
  double float_sum{0.0};
  bool has_float{false};
  std::optional<Value> min_val;
  std::optional<Value> max_val;
};

void CollectAggregates(const BoundExpr& expr, std::vector<const BoundAggregate*>& out) {
  if (const auto* agg = std::get_if<BoundAggregate>(&expr.node)) {
    out.push_back(agg);
    return;
  }
  if (const auto* u = std::get_if<BoundUnary>(&expr.node)) {
    CollectAggregates(*u->operand, out);
  } else if (const auto* b = std::get_if<BoundBinary>(&expr.node)) {
    CollectAggregates(*b->left, out);
    CollectAggregates(*b->right, out);
  } else if (const auto* isn = std::get_if<BoundIsNull>(&expr.node)) {
    CollectAggregates(*isn->operand, out);
  } else if (const auto* sf = std::get_if<BoundScalarFunc>(&expr.node)) {
    CollectAggregates(*sf->arg, out);
  }
}

Status UpdateAggState(AggState& state, const BoundAggregate& agg, std::span<const Value> row) {
  if (agg.kind == AggregateKind::kCountStar) {
    ++state.count_all;
    return Status::Ok();
  }
  auto val_res = EvalBoundExpr(*agg.arg, row);
  if (!val_res.ok()) return Status(val_res.error());
  const Value& v = val_res.value();
  if (v.IsNull()) {
    return Status::Ok();
  }
  ++state.count_non_null;

  if (agg.kind == AggregateKind::kSum || agg.kind == AggregateKind::kAvg) {
    if (v.Type() == ColumnType::kFloat64) {
      state.has_float = true;
      state.float_sum += v.AsFloat64();
    } else if (v.Type() == ColumnType::kInt32) {
      state.int_sum += static_cast<std::int64_t>(v.AsInt32());
      state.float_sum += static_cast<double>(v.AsInt32());
    } else if (v.Type() == ColumnType::kInt64) {
      state.int_sum += v.AsInt64();
      state.float_sum += static_cast<double>(v.AsInt64());
    }
  } else if (agg.kind == AggregateKind::kMin) {
    if (!state.min_val.has_value() || CompareValuesForSort(v, *state.min_val) < 0) {
      state.min_val = v;
    }
  } else if (agg.kind == AggregateKind::kMax) {
    if (!state.max_val.has_value() || CompareValuesForSort(v, *state.max_val) > 0) {
      state.max_val = v;
    }
  }
  return Status::Ok();
}

Value FinalizeAggState(const AggState& state, const BoundAggregate& agg) {
  switch (agg.kind) {
    case AggregateKind::kCountStar:
      return Value::Int64(state.count_all);
    case AggregateKind::kCount:
      return Value::Int64(state.count_non_null);
    case AggregateKind::kSum:
      if (state.count_non_null == 0) return Value::Null();
      return state.has_float ? Value::Float64(state.float_sum) : Value::Int64(state.int_sum);
    case AggregateKind::kAvg:
      if (state.count_non_null == 0) return Value::Null();
      return Value::Float64(state.float_sum / static_cast<double>(state.count_non_null));
    case AggregateKind::kMin:
      return state.min_val.value_or(Value::Null());
    case AggregateKind::kMax:
      return state.max_val.value_or(Value::Null());
  }
  return Value::Null();
}

bool SameGroupExpr(const BoundExpr& a, const BoundExpr& b) {
  if (a.node.index() != b.node.index()) return false;
  if (const auto* ca = std::get_if<BoundColumnRef>(&a.node)) {
    return ca->column_index == std::get<BoundColumnRef>(b.node).column_index;
  }
  if (const auto* la = std::get_if<BoundLiteral>(&a.node)) {
    return la->value == std::get<BoundLiteral>(b.node).value;
  }
  return false;
}

Result<Value> EvalAggOutputExpr(
    const BoundExpr& expr,
    const std::vector<BoundExprPtr>& group_by,
    const std::vector<Value>& group_keys,
    const std::unordered_map<const BoundAggregate*, std::size_t>& agg_indices,
    const std::vector<AggState>& agg_states,
    const std::vector<const BoundAggregate*>& all_aggs) {
  if (const auto* agg = std::get_if<BoundAggregate>(&expr.node)) {
    const std::size_t idx = agg_indices.at(agg);
    return FinalizeAggState(agg_states[idx], *all_aggs[idx]);
  }
  if (std::holds_alternative<BoundColumnRef>(expr.node)) {
    for (std::size_t i = 0; i < group_by.size(); ++i) {
      if (SameGroupExpr(expr, *group_by[i])) {
        return group_keys[i];
      }
    }
    return Result<Value>::Err(ErrorCode::kInternalError, "unmatched group column");
  }
  if (const auto* lit = std::get_if<BoundLiteral>(&expr.node)) {
    return lit->value;
  }
  if (const auto* u = std::get_if<BoundUnary>(&expr.node)) {
    auto v = EvalAggOutputExpr(*u->operand, group_by, group_keys, agg_indices, agg_states, all_aggs);
    if (!v.ok()) return v.error();
    return EvalUnaryValue(u->op, v.value());
  }
  if (const auto* b = std::get_if<BoundBinary>(&expr.node)) {
    auto l = EvalAggOutputExpr(*b->left, group_by, group_keys, agg_indices, agg_states, all_aggs);
    if (!l.ok()) return l.error();
    auto r = EvalAggOutputExpr(*b->right, group_by, group_keys, agg_indices, agg_states, all_aggs);
    if (!r.ok()) return r.error();
    return EvalBinaryValue(b->op, l.value(), r.value());
  }
  if (const auto* isn = std::get_if<BoundIsNull>(&expr.node)) {
    auto v = EvalAggOutputExpr(*isn->operand, group_by, group_keys, agg_indices, agg_states, all_aggs);
    if (!v.ok()) return v.error();
    const bool is_null = v.value().IsNull();
    return Value::Bool(isn->is_not_null ? !is_null : is_null);
  }
  if (const auto* sf = std::get_if<BoundScalarFunc>(&expr.node)) {
    auto v = EvalAggOutputExpr(*sf->arg, group_by, group_keys, agg_indices, agg_states, all_aggs);
    if (!v.ok()) return v.error();
    if (v.value().IsNull()) return Value::Null();
    BoundExpr tmp;
    tmp.result_type = expr.result_type;
    tmp.loc = expr.loc;
    auto lit_arg = std::make_unique<BoundExpr>();
    lit_arg->result_type = v.value().Type();
    lit_arg->node = BoundLiteral{v.value()};
    tmp.node = BoundScalarFunc{sf->kind, std::move(lit_arg)};
    return EvalBoundExpr(tmp, {});
  }
  return Result<Value>::Err(ErrorCode::kInternalError, "unsupported expression in aggregate output");
}

}  // namespace

// SortExecutor
SortExecutor::SortExecutor(ExecutionContext& ctx,
                           OperatorPtr child,
                           std::vector<BoundOrderBy> order_by)
    : PhysicalOperator(ctx), child_(std::move(child)), order_by_(std::move(order_by)) {}

Status SortExecutor::Init() {
  sorted_rows_.clear();
  cursor_ = 0;
  rows_produced_ = 0;
  elapsed_ns_ = 0;

  if (const Status s = child_->Init(); !s.ok()) return s;
  struct SortItem {
    Tuple tuple;
    std::vector<Value> keys;
  };
  std::vector<SortItem> items;

  while (true) {
    auto nxt = child_->Next();
    if (!nxt.ok()) return Status(nxt.error());
    if (!nxt.value().has_value()) break;
    if (items.size() >= ctx_->limits.max_materialized_rows) {
      return Status::Err(ErrorCode::kResourceExhausted,
                         "SORT exceeded max_materialized_rows limit");
    }
    std::vector<Value> keys;
    keys.reserve(order_by_.size());
    for (const auto& ob : order_by_) {
      auto kv = EvalBoundExpr(*ob.expr, nxt.value()->values);
      if (!kv.ok()) return Status(kv.error());
      keys.push_back(std::move(kv.value()));
    }
    items.push_back(SortItem{std::move(*nxt.value()), std::move(keys)});
  }

  std::stable_sort(items.begin(), items.end(), [&](const SortItem& a, const SortItem& b) {
    for (std::size_t i = 0; i < order_by_.size(); ++i) {
      const int cmp = CompareValuesForSort(a.keys[i], b.keys[i]);
      if (cmp != 0) {
        return order_by_[i].desc ? (cmp > 0) : (cmp < 0);
      }
    }
    return false;
  });

  sorted_rows_.reserve(items.size());
  for (auto& it : items) {
    sorted_rows_.push_back(std::move(it.tuple));
  }
  return Status::Ok();
}

Result<std::optional<Tuple>> SortExecutor::Next() {
  ScopedOpTimer timer(ctx_->collect_stats, elapsed_ns_);
  if (cursor_ >= sorted_rows_.size()) {
    return std::optional<Tuple>{std::nullopt};
  }
  ++rows_produced_;
  return std::optional<Tuple>{std::move(sorted_rows_[cursor_++])};
}

void SortExecutor::Close() {
  sorted_rows_.clear();
  child_->Close();
}

// HashAggregateExecutor
HashAggregateExecutor::HashAggregateExecutor(ExecutionContext& ctx,
                                             OperatorPtr child,
                                             std::vector<BoundExprPtr> group_by,
                                             BoundExprPtr having,
                                             std::vector<BoundProjection> projections)
    : PhysicalOperator(ctx),
      child_(std::move(child)),
      group_by_(std::move(group_by)),
      having_(std::move(having)),
      projections_(std::move(projections)) {}

Status HashAggregateExecutor::Init() {
  output_rows_.clear();
  cursor_ = 0;
  rows_produced_ = 0;
  elapsed_ns_ = 0;

  if (const Status s = child_->Init(); !s.ok()) return s;

  std::vector<const BoundAggregate*> all_aggs;
  std::unordered_map<const BoundAggregate*, std::size_t> agg_indices;
  for (const auto& p : projections_) {
    std::vector<const BoundAggregate*> found;
    CollectAggregates(*p.expr, found);
    for (const auto* a : found) {
      agg_indices[a] = all_aggs.size();
      all_aggs.push_back(a);
    }
  }
  if (having_ != nullptr) {
    std::vector<const BoundAggregate*> found;
    CollectAggregates(*having_, found);
    for (const auto* a : found) {
      agg_indices[a] = all_aggs.size();
      all_aggs.push_back(a);
    }
  }

  struct GroupBucket {
    std::vector<Value> keys;
    std::vector<AggState> states;
  };
  std::vector<GroupBucket> groups;
  std::unordered_map<std::size_t, std::vector<std::size_t>> index_map;

  while (true) {
    auto nxt = child_->Next();
    if (!nxt.ok()) return Status(nxt.error());
    if (!nxt.value().has_value()) break;

    const auto& row = nxt.value()->values;
    std::vector<Value> gkeys;
    gkeys.reserve(group_by_.size());
    for (const auto& ge : group_by_) {
      auto kv = EvalBoundExpr(*ge, row);
      if (!kv.ok()) return Status(kv.error());
      gkeys.push_back(std::move(kv.value()));
    }

    const std::size_t h = TupleHash{}(gkeys);
    auto& bucket_list = index_map[h];
    std::optional<std::size_t> matched_idx;
    for (const std::size_t gi : bucket_list) {
      if (groups[gi].keys == gkeys) {
        matched_idx = gi;
        break;
      }
    }
    if (!matched_idx.has_value()) {
      if (groups.size() >= ctx_->limits.max_materialized_rows) {
        return Status::Err(ErrorCode::kResourceExhausted,
                           "GROUP BY exceeded max_materialized_rows limit");
      }
      matched_idx = groups.size();
      bucket_list.push_back(*matched_idx);
      groups.push_back(GroupBucket{std::move(gkeys), std::vector<AggState>(all_aggs.size())});
    }

    auto& states = groups[*matched_idx].states;
    for (std::size_t i = 0; i < all_aggs.size(); ++i) {
      if (const Status s = UpdateAggState(states[i], *all_aggs[i], row); !s.ok()) {
        return s;
      }
    }
  }

  // Empty input without GROUP BY still emits 1 aggregate row.
  if (groups.empty() && group_by_.empty()) {
    groups.push_back(GroupBucket{{}, std::vector<AggState>(all_aggs.size())});
  }

  for (const auto& g : groups) {
    if (having_ != nullptr) {
      auto hv = EvalAggOutputExpr(*having_, group_by_, g.keys, agg_indices, g.states, all_aggs);
      if (!hv.ok()) return Status(hv.error());
      if (hv.value().IsNull() || !hv.value().AsBool()) {
        continue;
      }
    }
    std::vector<Value> out;
    out.reserve(projections_.size());
    for (const auto& p : projections_) {
      auto pv = EvalAggOutputExpr(*p.expr, group_by_, g.keys, agg_indices, g.states, all_aggs);
      if (!pv.ok()) return Status(pv.error());
      out.push_back(std::move(pv.value()));
    }
    output_rows_.push_back(Tuple{std::move(out), std::nullopt});
  }

  return Status::Ok();
}

Result<std::optional<Tuple>> HashAggregateExecutor::Next() {
  ScopedOpTimer timer(ctx_->collect_stats, elapsed_ns_);
  if (cursor_ >= output_rows_.size()) {
    return std::optional<Tuple>{std::nullopt};
  }
  ++rows_produced_;
  return std::optional<Tuple>{std::move(output_rows_[cursor_++])};
}

void HashAggregateExecutor::Close() {
  output_rows_.clear();
  child_->Close();
}

// NestedLoopJoinExecutor
NestedLoopJoinExecutor::NestedLoopJoinExecutor(ExecutionContext& ctx,
                                               OperatorPtr left,
                                               OperatorPtr right,
                                               JoinType join_type,
                                               std::size_t right_col_count,
                                               BoundExprPtr on_condition)
    : PhysicalOperator(ctx),
      left_(std::move(left)),
      right_(std::move(right)),
      join_type_(join_type),
      right_col_count_(right_col_count),
      on_condition_(std::move(on_condition)) {}

std::string NestedLoopJoinExecutor::Describe() const {
  if (join_type_ == JoinType::kLeft) return "NestedLoopJoin(LEFT)";
  if (join_type_ == JoinType::kCross) return "NestedLoopJoin(CROSS)";
  return "NestedLoopJoin(INNER)";
}

Status NestedLoopJoinExecutor::Init() {
  right_rows_.clear();
  current_left_.reset();
  right_cursor_ = 0;
  left_matched_ = false;
  rows_produced_ = 0;
  elapsed_ns_ = 0;

  if (const Status s = left_->Init(); !s.ok()) return s;
  if (const Status s = right_->Init(); !s.ok()) return s;

  while (true) {
    auto r = right_->Next();
    if (!r.ok()) return Status(r.error());
    if (!r.value().has_value()) break;
    if (right_rows_.size() >= ctx_->limits.max_materialized_rows) {
      return Status::Err(ErrorCode::kResourceExhausted,
                         "NestedLoopJoin right side exceeded max_materialized_rows");
    }
    right_rows_.push_back(std::move(*r.value()));
  }
  return Status::Ok();
}

Result<std::optional<Tuple>> NestedLoopJoinExecutor::Next() {
  ScopedOpTimer timer(ctx_->collect_stats, elapsed_ns_);
  while (true) {
    if (!current_left_.has_value()) {
      auto l = left_->Next();
      if (!l.ok()) return l.error();
      if (!l.value().has_value()) {
        return std::optional<Tuple>{std::nullopt};
      }
      current_left_ = std::move(*l.value());
      right_cursor_ = 0;
      left_matched_ = false;
    }

    if (right_cursor_ < right_rows_.size()) {
      const auto& rrow = right_rows_[right_cursor_++];
      std::vector<Value> combined = current_left_->values;
      combined.insert(combined.end(), rrow.values.begin(), rrow.values.end());

      if (on_condition_ != nullptr) {
        const auto pred = EvalBoundPredicate(*on_condition_, combined);
        if (!pred.ok()) return pred.error();
        if (!IsTrue(pred.value())) {
          continue;
        }
      }
      left_matched_ = true;
      ++rows_produced_;
      return std::optional<Tuple>{Tuple{std::move(combined), std::nullopt}};
    }

    const bool emit_null_ext = (join_type_ == JoinType::kLeft && !left_matched_);
    std::vector<Value> null_row;
    if (emit_null_ext) {
      null_row = std::move(current_left_->values);
      null_row.resize(null_row.size() + right_col_count_, Value::Null());
    }
    current_left_.reset();
    if (emit_null_ext) {
      ++rows_produced_;
      return std::optional<Tuple>{Tuple{std::move(null_row), std::nullopt}};
    }
  }
}

void NestedLoopJoinExecutor::Close() {
  right_rows_.clear();
  current_left_.reset();
  left_->Close();
  right_->Close();
}

// HashJoinExecutor
HashJoinExecutor::HashJoinExecutor(ExecutionContext& ctx,
                                   OperatorPtr left,
                                   OperatorPtr right,
                                   JoinType join_type,
                                   std::size_t right_col_count,
                                   BoundExprPtr left_key,
                                   BoundExprPtr right_key,
                                   BoundExprPtr residual_predicate)
    : PhysicalOperator(ctx),
      left_(std::move(left)),
      right_(std::move(right)),
      join_type_(join_type),
      right_col_count_(right_col_count),
      left_key_(std::move(left_key)),
      right_key_(std::move(right_key)),
      residual_predicate_(std::move(residual_predicate)) {}

std::string HashJoinExecutor::Describe() const {
  return (join_type_ == JoinType::kLeft) ? "HashJoin(LEFT)" : "HashJoin(INNER)";
}

Status HashJoinExecutor::Init() {
  right_rows_.clear();
  right_keys_.clear();
  hash_table_.clear();
  current_left_.reset();
  current_matches_.clear();
  match_cursor_ = 0;
  left_matched_ = false;
  rows_produced_ = 0;
  elapsed_ns_ = 0;

  if (const Status s = left_->Init(); !s.ok()) return s;
  if (const Status s = right_->Init(); !s.ok()) return s;

  while (true) {
    auto r = right_->Next();
    if (!r.ok()) return Status(r.error());
    if (!r.value().has_value()) break;
    if (right_rows_.size() >= ctx_->limits.max_materialized_rows) {
      return Status::Err(ErrorCode::kResourceExhausted,
                         "HashJoin build side exceeded max_materialized_rows");
    }
    auto rk = EvalBoundExpr(*right_key_, r.value()->values);
    if (!rk.ok()) return Status(rk.error());
    const std::size_t idx = right_rows_.size();
    if (!rk.value().IsNull()) {
      const std::size_t h = TupleHash{}(std::vector<Value>{rk.value()});
      hash_table_[h].push_back(idx);
    }
    right_keys_.push_back(std::move(rk.value()));
    right_rows_.push_back(std::move(*r.value()));
  }
  return Status::Ok();
}

Result<std::optional<Tuple>> HashJoinExecutor::Next() {
  ScopedOpTimer timer(ctx_->collect_stats, elapsed_ns_);
  while (true) {
    if (!current_left_.has_value()) {
      auto l = left_->Next();
      if (!l.ok()) return l.error();
      if (!l.value().has_value()) {
        return std::optional<Tuple>{std::nullopt};
      }
      current_left_ = std::move(*l.value());
      current_matches_.clear();
      match_cursor_ = 0;
      left_matched_ = false;

      auto lk = EvalBoundExpr(*left_key_, current_left_->values);
      if (!lk.ok()) return lk.error();
      if (!lk.value().IsNull()) {
        const std::size_t h = TupleHash{}(std::vector<Value>{lk.value()});
        if (const auto it = hash_table_.find(h); it != hash_table_.end()) {
          for (const std::size_t ridx : it->second) {
            const auto eq = EvalBinaryValue(BinaryOp::kEq, lk.value(), right_keys_[ridx]);
            if (eq.ok() && !eq.value().IsNull() && eq.value().AsBool()) {
              current_matches_.push_back(ridx);
            }
          }
        }
      }
    }

    if (match_cursor_ < current_matches_.size()) {
      const std::size_t ridx = current_matches_[match_cursor_++];
      std::vector<Value> combined = current_left_->values;
      combined.insert(combined.end(), right_rows_[ridx].values.begin(),
                      right_rows_[ridx].values.end());

      if (residual_predicate_ != nullptr) {
        const auto pred = EvalBoundPredicate(*residual_predicate_, combined);
        if (!pred.ok()) return pred.error();
        if (!IsTrue(pred.value())) {
          continue;
        }
      }
      left_matched_ = true;
      ++rows_produced_;
      return std::optional<Tuple>{Tuple{std::move(combined), std::nullopt}};
    }

    const bool emit_null_ext = (join_type_ == JoinType::kLeft && !left_matched_);
    std::vector<Value> null_row;
    if (emit_null_ext) {
      null_row = std::move(current_left_->values);
      null_row.resize(null_row.size() + right_col_count_, Value::Null());
    }
    current_left_.reset();
    if (emit_null_ext) {
      ++rows_produced_;
      return std::optional<Tuple>{Tuple{std::move(null_row), std::nullopt}};
    }
  }
}

void HashJoinExecutor::Close() {
  right_rows_.clear();
  right_keys_.clear();
  hash_table_.clear();
  current_left_.reset();
  current_matches_.clear();
  left_->Close();
  right_->Close();
}

}  // namespace reltran::sql
