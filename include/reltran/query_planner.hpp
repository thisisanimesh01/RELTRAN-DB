#pragma once

#include "reltran/catalog.hpp"
#include "reltran/error.hpp"
#include "reltran/query_executor.hpp"
#include "reltran/query_operators_ext.hpp"
#include "reltran/sql_binder.hpp"
#include "reltran/storage_engine.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace reltran::sql {

enum class LogicalPlanKind {
  kEmpty,
  kValues,
  kScan,
  kFilter,
  kJoin,
  kAggregate,
  kSort,
  kProjection,
  kDistinct,
  kOffset,
  kLimit,
};

struct LogicalPlanNode {
  LogicalPlanKind kind{LogicalPlanKind::kEmpty};
  std::string description;
  double estimated_rows{1.0};
  std::vector<LogicalPlanNode> children;
};

enum class PhysicalPlanKind {
  kEmpty,
  kValues,
  kSeqScan,
  kIndexPointScan,
  kIndexRangeScan,
  kFilter,
  kNestedLoopJoin,
  kHashJoin,
  kHashAggregate,
  kSort,
  kProjection,
  kDistinct,
  kOffset,
  kLimit,
};

struct PhysicalPlanNode {
  PhysicalPlanKind kind{PhysicalPlanKind::kEmpty};
  std::string operator_name;
  std::string description;
  double estimated_rows{1.0};
  double estimated_cost{1.0};
  std::vector<PhysicalPlanNode> children;

  // Execution payload fields (populated according to kind)
  std::optional<TableMetadata> table;
  std::optional<IndexMetadata> index;
  std::int64_t index_low{0};
  std::int64_t index_high{0};
  bool index_include_low{true};
  bool index_include_high{true};

  BoundExprPtr predicate;
  JoinType join_type{JoinType::kInner};
  std::size_t right_col_count{0};
  BoundExprPtr left_key;
  BoundExprPtr right_key;
  BoundExprPtr residual_predicate;

  std::vector<BoundExprPtr> group_by;
  BoundExprPtr having;
  std::vector<BoundProjection> projections;
  std::vector<BoundOrderBy> order_by;
  std::int64_t limit_or_offset{0};
};

struct QueryPlan {
  LogicalPlanNode logical_root;
  PhysicalPlanNode physical_root;
  std::vector<std::string> output_column_names;
};

/// Builds a logical plan and an optionally optimized physical plan for a BoundSelect.
[[nodiscard]] Result<QueryPlan> BuildQueryPlan(const BoundSelect& select,
                                               StorageEngine& engine,
                                               bool optimize = true,
                                               bool allow_index_scan = true);

/// Instantiates an executable PhysicalOperator tree from a PhysicalPlanNode.
[[nodiscard]] Result<OperatorPtr> BuildPhysicalOperators(const PhysicalPlanNode& plan,
                                                         ExecutionContext& ctx);

/// Formats a PhysicalPlanNode (and optional executed PhysicalOperator stats) for EXPLAIN.
[[nodiscard]] std::string FormatExplainPlan(const PhysicalPlanNode& plan,
                                            const PhysicalOperator* root_op = nullptr,
                                            bool analyze = false,
                                            double total_ms = 0.0);

}  // namespace reltran::sql
