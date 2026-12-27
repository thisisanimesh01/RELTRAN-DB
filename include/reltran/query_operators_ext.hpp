#pragma once

#include "reltran/query_executor.hpp"

#include <cstddef>
#include <vector>

namespace reltran::sql {

/// Multi-column in-memory sort operator (bounded by QueryLimits::max_materialized_rows).
/// Deterministic ordering: NULLs sort first in ASC order and last in DESC order.
class SortExecutor final : public PhysicalOperator {
 public:
  SortExecutor(ExecutionContext& ctx, OperatorPtr child, std::vector<BoundOrderBy> order_by);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "Sort"; }
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {child_.get()};
  }

 private:
  OperatorPtr child_;
  std::vector<BoundOrderBy> order_by_;
  std::vector<Tuple> sorted_rows_;
  std::size_t cursor_{0};
};

/// Hash-based GROUP BY + HAVING + aggregate operator (COUNT(*), COUNT(col), SUM, AVG, MIN, MAX).
class HashAggregateExecutor final : public PhysicalOperator {
 public:
  HashAggregateExecutor(ExecutionContext& ctx,
                        OperatorPtr child,
                        std::vector<BoundExprPtr> group_by,
                        BoundExprPtr having,
                        std::vector<BoundProjection> projections);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "HashAggregate"; }
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {child_.get()};
  }

 private:
  OperatorPtr child_;
  std::vector<BoundExprPtr> group_by_;
  BoundExprPtr having_;
  std::vector<BoundProjection> projections_;
  std::vector<Tuple> output_rows_;
  std::size_t cursor_{0};
};

/// Nested-loop join supporting INNER, LEFT OUTER, and CROSS joins.
class NestedLoopJoinExecutor final : public PhysicalOperator {
 public:
  NestedLoopJoinExecutor(ExecutionContext& ctx,
                         OperatorPtr left,
                         OperatorPtr right,
                         JoinType join_type,
                         std::size_t right_col_count,
                         BoundExprPtr on_condition);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "NestedLoopJoin"; }
  [[nodiscard]] std::string Describe() const override;
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {left_.get(), right_.get()};
  }

 private:
  OperatorPtr left_;
  OperatorPtr right_;
  JoinType join_type_;
  std::size_t right_col_count_;
  BoundExprPtr on_condition_;
  std::vector<Tuple> right_rows_;
  std::optional<Tuple> current_left_;
  std::size_t right_cursor_{0};
  bool left_matched_{false};
};

/// Hash join supporting INNER and LEFT OUTER joins on an equality key pair (left_key = right_key).
class HashJoinExecutor final : public PhysicalOperator {
 public:
  HashJoinExecutor(ExecutionContext& ctx,
                   OperatorPtr left,
                   OperatorPtr right,
                   JoinType join_type,
                   std::size_t right_col_count,
                   BoundExprPtr left_key,
                   BoundExprPtr right_key,
                   BoundExprPtr residual_predicate = nullptr);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "HashJoin"; }
  [[nodiscard]] std::string Describe() const override;
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {left_.get(), right_.get()};
  }

 private:
  OperatorPtr left_;
  OperatorPtr right_;
  JoinType join_type_;
  std::size_t right_col_count_;
  BoundExprPtr left_key_;
  BoundExprPtr right_key_;
  BoundExprPtr residual_predicate_;

  std::vector<Tuple> right_rows_;
  std::vector<Value> right_keys_;
  std::unordered_map<std::size_t, std::vector<std::size_t>> hash_table_;

  std::optional<Tuple> current_left_;
  std::vector<std::size_t> current_matches_;
  std::size_t match_cursor_{0};
  bool left_matched_{false};
};

}  // namespace reltran::sql
