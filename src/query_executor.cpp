#include "reltran/query_executor.hpp"

#include "reltran/slotted_page.hpp"

#include <chrono>
#include <cstring>

namespace reltran::sql {

namespace {

std::size_t HashSingleValue(const Value& v) noexcept {
  if (v.IsNull()) return 0x9e3779b97f4a7c15ULL;
  switch (*v.Type()) {
    case ColumnType::kBoolean:
      return v.AsBool() ? 1ULL : 2ULL;
    case ColumnType::kInt32:
      return std::hash<std::int32_t>{}(v.AsInt32());
    case ColumnType::kInt64:
      return std::hash<std::int64_t>{}(v.AsInt64());
    case ColumnType::kFloat64: {
      std::uint64_t bits = 0;
      const double d = v.AsFloat64();
      std::memcpy(&bits, &d, sizeof(double));
      return std::hash<std::uint64_t>{}(bits);
    }
    case ColumnType::kVarchar:
      return std::hash<std::string>{}(v.AsVarchar());
  }
  return 0;
}

class ScopedTimer {
 public:
  ScopedTimer(bool enabled, std::uint64_t& out_ns) noexcept
      : enabled_(enabled), out_ns_(out_ns) {
    if (enabled_) {
      start_ = std::chrono::steady_clock::now();
    }
  }
  ~ScopedTimer() {
    if (enabled_) {
      const auto end = std::chrono::steady_clock::now();
      out_ns_ += static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(end - start_).count());
    }
  }

 private:
  bool enabled_;
  std::uint64_t& out_ns_;
  std::chrono::steady_clock::time_point start_;
};

}  // namespace

std::size_t TupleHash::operator()(const std::vector<Value>& row) const noexcept {
  std::size_t h = row.size();
  for (const auto& v : row) {
    const std::size_t hv = HashSingleValue(v);
    h ^= hv + 0x9e3779b9U + (h << 6U) + (h >> 2U);
  }
  return h;
}

bool TupleEqual::operator()(const std::vector<Value>& a,
                            const std::vector<Value>& b) const noexcept {
  return a == b;
}

// ValuesExecutor
ValuesExecutor::ValuesExecutor(ExecutionContext& ctx, std::vector<std::vector<Value>> rows)
    : PhysicalOperator(ctx), rows_(std::move(rows)) {}

Status ValuesExecutor::Init() {
  cursor_ = 0;
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  return Status::Ok();
}

Result<std::optional<Tuple>> ValuesExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  if (cursor_ >= rows_.size()) {
    return std::optional<Tuple>{std::nullopt};
  }
  ++rows_produced_;
  return std::optional<Tuple>{Tuple{rows_[cursor_++], std::nullopt}};
}

void ValuesExecutor::Close() { cursor_ = rows_.size(); }

// SeqScanExecutor
SeqScanExecutor::SeqScanExecutor(ExecutionContext& ctx, TableMetadata table)
    : PhysicalOperator(ctx), table_(std::move(table)) {}

Status SeqScanExecutor::Init() {
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  page_idx_ = 0;
  slot_idx_ = 1;
  page_buffer_.clear();
  page_cursor_ = 0;
  if (ctx_->version_store != nullptr && ctx_->txn != nullptr) {
    if (const Status s =
            ctx_->version_store->EnsureTableLoaded(table_.id, table_.name, ctx_->engine);
        !s.ok()) {
      return s;
    }
    auto visible =
        ctx_->version_store->ScanVisible(table_.id, ctx_->txn->id, ctx_->txn->snapshot_ts);
    page_buffer_.reserve(visible.size());
    for (auto& [_, vals] : visible) {
      page_buffer_.push_back(Tuple{std::move(vals), std::nullopt});
    }
    initialized_ = true;
    return Status::Ok();
  }
  auto ht = ctx_->engine.OpenTable(table_.name);
  if (!ht.ok()) return Status(ht.error());
  heap_ = std::move(ht.value());
  initialized_ = true;
  return Status::Ok();
}

Result<std::optional<Tuple>> SeqScanExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  if (!initialized_) {
    return Result<std::optional<Tuple>>::Err(ErrorCode::kInvalidArgument,
                                             "SeqScanExecutor not initialized");
  }
  if (ctx_->version_store != nullptr && ctx_->txn != nullptr) {
    if (page_cursor_ < page_buffer_.size()) {
      ++rows_produced_;
      return std::optional<Tuple>{std::move(page_buffer_[page_cursor_++])};
    }
    return std::optional<Tuple>{std::nullopt};
  }
  if (!heap_.has_value()) {
    return Result<std::optional<Tuple>>::Err(ErrorCode::kInvalidArgument,
                                             "SeqScanExecutor not initialized");
  }
  while (true) {
    if (page_cursor_ < page_buffer_.size()) {
      ++rows_produced_;
      return std::optional<Tuple>{std::move(page_buffer_[page_cursor_++])};
    }
    page_buffer_.clear();
    page_cursor_ = 0;
    const auto& pids = heap_->PageIds();
    if (page_idx_ >= pids.size()) {
      return std::optional<Tuple>{std::nullopt};
    }
    const PageId pid = pids[page_idx_++];
    auto guard_res = ctx_->engine.BufferPool().FetchPageRead(pid);
    if (!guard_res.ok()) return guard_res.error();
    ReadPageGuard guard = std::move(guard_res.value());
    auto sp_res = SlottedPage::Open(const_cast<Page&>(guard.GetPage()));
    if (!sp_res.ok()) return sp_res.error();
    const auto& sp = sp_res.value();
    const std::uint16_t num_slots = sp.NumSlots();
    for (std::uint16_t s = 1; s < num_slots; ++s) {
      const auto rec = sp.Get(SlotId(s));
      if (rec.ok()) {
        auto row = table_.schema.DecodeTuple(rec.value());
        if (!row.ok()) return row.error();
        page_buffer_.push_back(Tuple{std::move(row.value()), RecordId{pid, SlotId(s)}});
      } else if (rec.error().code() != ErrorCode::kNotFound) {
        return rec.error();
      }
    }
  }
}

void SeqScanExecutor::Close() {
  page_buffer_.clear();
  heap_.reset();
  initialized_ = false;
}

// IndexPointScanExecutor
IndexPointScanExecutor::IndexPointScanExecutor(ExecutionContext& ctx,
                                               TableMetadata table,
                                               IndexMetadata index,
                                               std::int64_t key)
    : PhysicalOperator(ctx),
      table_(std::move(table)),
      index_(std::move(index)),
      key_(key) {}

Status IndexPointScanExecutor::Init() {
  done_ = false;
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  return Status::Ok();
}

Result<std::optional<Tuple>> IndexPointScanExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  if (done_) {
    return std::optional<Tuple>{std::nullopt};
  }
  done_ = true;

  auto bt_res = ctx_->engine.OpenIndex(index_.name);
  if (!bt_res.ok()) return bt_res.error();
  const auto rid_res = bt_res.value().Get(key_);
  if (!rid_res.ok()) {
    if (rid_res.error().code() == ErrorCode::kNotFound) {
      return std::optional<Tuple>{std::nullopt};
    }
    return rid_res.error();
  }

  if (ctx_->version_store != nullptr && ctx_->txn != nullptr) {
    if (const Status s =
            ctx_->version_store->EnsureTableLoaded(table_.id, table_.name, ctx_->engine);
        !s.ok()) {
      return s.error();
    }
    const auto row_id = ctx_->version_store->FindRowByRecordId(table_.id, rid_res.value());
    if (!row_id.has_value()) {
      return std::optional<Tuple>{std::nullopt};
    }
    auto vis = ctx_->version_store->ReadVisible(table_.id, *row_id, ctx_->txn->id,
                                                ctx_->txn->snapshot_ts);
    if (!vis.has_value()) {
      return std::optional<Tuple>{std::nullopt};
    }
    ++rows_produced_;
    return std::optional<Tuple>{Tuple{std::move(*vis), rid_res.value()}};
  }

  auto ht_res = ctx_->engine.OpenTable(table_.name);
  if (!ht_res.ok()) return ht_res.error();
  const auto raw_res = ht_res.value().Get(rid_res.value());
  if (!raw_res.ok()) return raw_res.error();
  auto row_res = table_.schema.DecodeTuple(raw_res.value());
  if (!row_res.ok()) return row_res.error();

  ++rows_produced_;
  return std::optional<Tuple>{Tuple{std::move(row_res.value()), rid_res.value()}};
}

void IndexPointScanExecutor::Close() { done_ = true; }

// IndexRangeScanExecutor
IndexRangeScanExecutor::IndexRangeScanExecutor(ExecutionContext& ctx,
                                               TableMetadata table,
                                               IndexMetadata index,
                                               std::int64_t low,
                                               std::int64_t high,
                                               bool include_low,
                                               bool include_high)
    : PhysicalOperator(ctx),
      table_(std::move(table)),
      index_(std::move(index)),
      low_(low),
      high_(high),
      include_low_(include_low),
      include_high_(include_high) {}

Status IndexRangeScanExecutor::Init() {
  rids_.clear();
  cursor_ = 0;
  rows_produced_ = 0;
  elapsed_ns_ = 0;

  if (low_ > high_) {
    return Status::Ok();
  }
  auto bt_res = ctx_->engine.OpenIndex(index_.name);
  if (!bt_res.ok()) return Status(bt_res.error());
  auto scan_res = bt_res.value().RangeScan(low_, high_);
  if (!scan_res.ok()) return Status(scan_res.error());

  for (const auto& [k, rid] : scan_res.value()) {
    if (!include_low_ && k == low_) continue;
    if (!include_high_ && k == high_) continue;
    rids_.push_back(rid);
  }
  if (ctx_->version_store != nullptr && ctx_->txn != nullptr) {
    if (const Status s =
            ctx_->version_store->EnsureTableLoaded(table_.id, table_.name, ctx_->engine);
        !s.ok()) {
      return s;
    }
  }

  auto ht_res = ctx_->engine.OpenTable(table_.name);
  if (!ht_res.ok()) return Status(ht_res.error());
  heap_ = std::move(ht_res.value());
  return Status::Ok();
}

Result<std::optional<Tuple>> IndexRangeScanExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  while (cursor_ < rids_.size()) {
    if (!heap_.has_value()) {
      return std::optional<Tuple>{std::nullopt};
    }
    const RecordId rid = rids_[cursor_++];
    if (ctx_->version_store != nullptr && ctx_->txn != nullptr) {
      const auto row_id = ctx_->version_store->FindRowByRecordId(table_.id, rid);
      if (!row_id.has_value()) continue;
      auto vis = ctx_->version_store->ReadVisible(table_.id, *row_id, ctx_->txn->id,
                                                  ctx_->txn->snapshot_ts);
      if (!vis.has_value()) continue;
      ++rows_produced_;
      return std::optional<Tuple>{Tuple{std::move(*vis), rid}};
    }
    const auto raw_res = heap_->Get(rid);
    if (!raw_res.ok()) return raw_res.error();
    auto row_res = table_.schema.DecodeTuple(raw_res.value());
    if (!row_res.ok()) return row_res.error();

    ++rows_produced_;
    return std::optional<Tuple>{Tuple{std::move(row_res.value()), rid}};
  }
  return std::optional<Tuple>{std::nullopt};
}

void IndexRangeScanExecutor::Close() {
  rids_.clear();
  heap_.reset();
}

// FilterExecutor
FilterExecutor::FilterExecutor(ExecutionContext& ctx, OperatorPtr child, BoundExprPtr predicate)
    : PhysicalOperator(ctx), child_(std::move(child)), predicate_(std::move(predicate)) {}

Status FilterExecutor::Init() {
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  return child_->Init();
}

Result<std::optional<Tuple>> FilterExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  while (true) {
    auto next_res = child_->Next();
    if (!next_res.ok()) return next_res.error();
    if (!next_res.value().has_value()) {
      return std::optional<Tuple>{std::nullopt};
    }
    const auto pred = EvalBoundPredicate(*predicate_, next_res.value()->values);
    if (!pred.ok()) return pred.error();
    if (IsTrue(pred.value())) {
      ++rows_produced_;
      return next_res;
    }
  }
}

void FilterExecutor::Close() { child_->Close(); }

// ProjectionExecutor
ProjectionExecutor::ProjectionExecutor(ExecutionContext& ctx,
                                       OperatorPtr child,
                                       std::vector<BoundProjection> projections)
    : PhysicalOperator(ctx),
      child_(std::move(child)),
      projections_(std::move(projections)) {}

Status ProjectionExecutor::Init() {
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  return child_->Init();
}

Result<std::optional<Tuple>> ProjectionExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  auto next_res = child_->Next();
  if (!next_res.ok()) return next_res.error();
  if (!next_res.value().has_value()) {
    return std::optional<Tuple>{std::nullopt};
  }
  std::vector<Value> out;
  out.reserve(projections_.size());
  for (const auto& p : projections_) {
    auto v = EvalBoundExpr(*p.expr, next_res.value()->values);
    if (!v.ok()) return v.error();
    out.push_back(std::move(v.value()));
  }
  ++rows_produced_;
  return std::optional<Tuple>{Tuple{std::move(out), next_res.value()->rid}};
}

void ProjectionExecutor::Close() { child_->Close(); }

// OffsetExecutor
OffsetExecutor::OffsetExecutor(ExecutionContext& ctx, OperatorPtr child, std::int64_t offset)
    : PhysicalOperator(ctx), child_(std::move(child)), offset_(offset) {}

Status OffsetExecutor::Init() {
  skipped_ = 0;
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  return child_->Init();
}

Result<std::optional<Tuple>> OffsetExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  while (skipped_ < offset_) {
    auto next_res = child_->Next();
    if (!next_res.ok()) return next_res.error();
    if (!next_res.value().has_value()) {
      return std::optional<Tuple>{std::nullopt};
    }
    ++skipped_;
  }
  auto next_res = child_->Next();
  if (!next_res.ok()) return next_res.error();
  if (next_res.value().has_value()) {
    ++rows_produced_;
  }
  return next_res;
}

void OffsetExecutor::Close() { child_->Close(); }

// LimitExecutor
LimitExecutor::LimitExecutor(ExecutionContext& ctx, OperatorPtr child, std::int64_t limit)
    : PhysicalOperator(ctx), child_(std::move(child)), limit_(limit) {}

Status LimitExecutor::Init() {
  emitted_ = 0;
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  return child_->Init();
}

Result<std::optional<Tuple>> LimitExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  if (emitted_ >= limit_) {
    return std::optional<Tuple>{std::nullopt};
  }
  auto next_res = child_->Next();
  if (!next_res.ok()) return next_res.error();
  if (next_res.value().has_value()) {
    ++emitted_;
    ++rows_produced_;
  }
  return next_res;
}

void LimitExecutor::Close() { child_->Close(); }

// DistinctExecutor
DistinctExecutor::DistinctExecutor(ExecutionContext& ctx, OperatorPtr child)
    : PhysicalOperator(ctx), child_(std::move(child)) {}

Status DistinctExecutor::Init() {
  seen_rows_.clear();
  buckets_.clear();
  rows_produced_ = 0;
  elapsed_ns_ = 0;
  return child_->Init();
}

Result<std::optional<Tuple>> DistinctExecutor::Next() {
  ScopedTimer timer(ctx_->collect_stats, elapsed_ns_);
  while (true) {
    auto next_res = child_->Next();
    if (!next_res.ok()) return next_res.error();
    if (!next_res.value().has_value()) {
      return std::optional<Tuple>{std::nullopt};
    }
    const auto& vals = next_res.value()->values;
    const std::size_t h = TupleHash{}(vals);
    auto& bucket = buckets_[h];
    bool duplicate = false;
    for (const std::size_t idx : bucket) {
      if (seen_rows_[idx] == vals) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) {
      if (seen_rows_.size() >= ctx_->limits.max_materialized_rows) {
        return Result<std::optional<Tuple>>::Err(
            ErrorCode::kResourceExhausted, "DISTINCT exceeded max_materialized_rows limit");
      }
      bucket.push_back(seen_rows_.size());
      seen_rows_.push_back(vals);
      ++rows_produced_;
      return next_res;
    }
  }
}

void DistinctExecutor::Close() {
  seen_rows_.clear();
  buckets_.clear();
  child_->Close();
}

}  // namespace reltran::sql
