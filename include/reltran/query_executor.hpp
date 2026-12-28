#pragma once

#include "reltran/btree_index.hpp"
#include "reltran/error.hpp"
#include "reltran/heap_table.hpp"
#include "reltran/schema.hpp"
#include "reltran/sql_binder.hpp"
#include "reltran/storage_engine.hpp"
#include "reltran/transaction_manager.hpp"
#include "reltran/types.hpp"
#include "reltran/version_store.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace reltran::sql {

struct Tuple {
  std::vector<Value> values;
  std::optional<RecordId> rid;
};

struct QueryLimits {
  std::size_t max_materialized_rows{100000U};
};

struct ExecutionContext {
  StorageEngine& engine;
  QueryLimits limits{};
  bool collect_stats{false};
  VersionStore* version_store{nullptr};
  const TransactionContext* txn{nullptr};
};

struct TupleHash {
  std::size_t operator()(const std::vector<Value>& row) const noexcept;
};

struct TupleEqual {
  bool operator()(const std::vector<Value>& a, const std::vector<Value>& b) const noexcept;
};

/// Volcano-style iterator base class for physical query execution operators.
class PhysicalOperator {
 public:
  explicit PhysicalOperator(ExecutionContext& ctx) noexcept : ctx_(&ctx) {}
  virtual ~PhysicalOperator() = default;

  PhysicalOperator(const PhysicalOperator&) = delete;
  PhysicalOperator& operator=(const PhysicalOperator&) = delete;

  virtual Status Init() = 0;
  virtual Result<std::optional<Tuple>> Next() = 0;
  virtual void Close() = 0;

  [[nodiscard]] virtual std::string Name() const = 0;
  [[nodiscard]] virtual std::string Describe() const { return Name(); }
  [[nodiscard]] virtual std::vector<const PhysicalOperator*> Children() const { return {}; }

  [[nodiscard]] std::size_t RowsProduced() const noexcept { return rows_produced_; }
  [[nodiscard]] std::uint64_t ElapsedNs() const noexcept { return elapsed_ns_; }

 protected:
  ExecutionContext* ctx_;
  std::size_t rows_produced_{0};
  std::uint64_t elapsed_ns_{0};
};

using OperatorPtr = std::unique_ptr<PhysicalOperator>;

class ValuesExecutor final : public PhysicalOperator {
 public:
  ValuesExecutor(ExecutionContext& ctx, std::vector<std::vector<Value>> rows);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "Values"; }

 private:
  std::vector<std::vector<Value>> rows_;
  std::size_t cursor_{0};
};

class SeqScanExecutor final : public PhysicalOperator {
 public:
  SeqScanExecutor(ExecutionContext& ctx, TableMetadata table);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "SeqScan"; }
  [[nodiscard]] std::string Describe() const override { return "SeqScan(" + table_.name + ")"; }

 private:
  TableMetadata table_;
  std::optional<HeapTable> heap_;
  std::size_t page_idx_{0};
  std::uint16_t slot_idx_{1};
  std::vector<Tuple> page_buffer_;
  std::size_t page_cursor_{0};
  bool initialized_{false};
};

class IndexPointScanExecutor final : public PhysicalOperator {
 public:
  IndexPointScanExecutor(ExecutionContext& ctx,
                         TableMetadata table,
                         IndexMetadata index,
                         std::int64_t key);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "IndexPointScan"; }
  [[nodiscard]] std::string Describe() const override {
    return "IndexPointScan(" + table_.name + " USING " + index_.name + ")";
  }

 private:
  TableMetadata table_;
  IndexMetadata index_;
  std::int64_t key_;
  bool done_{false};
};

class IndexRangeScanExecutor final : public PhysicalOperator {
 public:
  IndexRangeScanExecutor(ExecutionContext& ctx,
                         TableMetadata table,
                         IndexMetadata index,
                         std::int64_t low,
                         std::int64_t high,
                         bool include_low = true,
                         bool include_high = true);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "IndexRangeScan"; }
  [[nodiscard]] std::string Describe() const override {
    return "IndexRangeScan(" + table_.name + " USING " + index_.name + ")";
  }

 private:
  TableMetadata table_;
  IndexMetadata index_;
  std::int64_t low_;
  std::int64_t high_;
  bool include_low_;
  bool include_high_;
  std::vector<RecordId> rids_;
  std::optional<HeapTable> heap_;
  std::size_t cursor_{0};
};

class FilterExecutor final : public PhysicalOperator {
 public:
  FilterExecutor(ExecutionContext& ctx, OperatorPtr child, BoundExprPtr predicate);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "Filter"; }
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {child_.get()};
  }

 private:
  OperatorPtr child_;
  BoundExprPtr predicate_;
};

class ProjectionExecutor final : public PhysicalOperator {
 public:
  ProjectionExecutor(ExecutionContext& ctx,
                     OperatorPtr child,
                     std::vector<BoundProjection> projections);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "Projection"; }
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {child_.get()};
  }

 private:
  OperatorPtr child_;
  std::vector<BoundProjection> projections_;
};

class OffsetExecutor final : public PhysicalOperator {
 public:
  OffsetExecutor(ExecutionContext& ctx, OperatorPtr child, std::int64_t offset);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "Offset"; }
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {child_.get()};
  }

 private:
  OperatorPtr child_;
  std::int64_t offset_;
  std::int64_t skipped_{0};
};

class LimitExecutor final : public PhysicalOperator {
 public:
  LimitExecutor(ExecutionContext& ctx, OperatorPtr child, std::int64_t limit);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "Limit"; }
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {child_.get()};
  }

 private:
  OperatorPtr child_;
  std::int64_t limit_;
  std::int64_t emitted_{0};
};

class DistinctExecutor final : public PhysicalOperator {
 public:
  DistinctExecutor(ExecutionContext& ctx, OperatorPtr child);

  Status Init() override;
  Result<std::optional<Tuple>> Next() override;
  void Close() override;
  [[nodiscard]] std::string Name() const override { return "Distinct"; }
  [[nodiscard]] std::vector<const PhysicalOperator*> Children() const override {
    return {child_.get()};
  }

 private:
  OperatorPtr child_;
  std::vector<std::vector<Value>> seen_rows_;
  std::unordered_map<std::size_t, std::vector<std::size_t>> buckets_;
};

}  // namespace reltran::sql
