#include "reltran/database.hpp"

#include "reltran/query_executor.hpp"
#include "reltran/query_operators_ext.hpp"
#include "reltran/sql_parser.hpp"

#include <unordered_set>

namespace reltran::sql {

Result<std::unique_ptr<Database>> Database::Create(const std::filesystem::path& db_path,
                                                   std::uint32_t page_size,
                                                   std::size_t buffer_pool_pages) {
  auto eng = StorageEngine::Create(db_path, page_size, buffer_pool_pages);
  if (!eng.ok()) return eng.error();
  return std::unique_ptr<Database>(new Database(std::move(eng.value())));
}

Result<std::unique_ptr<Database>> Database::Open(const std::filesystem::path& db_path,
                                                 std::size_t buffer_pool_pages) {
  auto eng = StorageEngine::Open(db_path, buffer_pool_pages);
  if (!eng.ok()) return eng.error();
  return std::unique_ptr<Database>(new Database(std::move(eng.value())));
}

Result<ExecutionResult> Database::Execute(std::string_view sql) {
  auto ast_res = ParseStatement(sql);
  if (!ast_res.ok()) return ast_res.error();
  auto bound_res = BindStatement(*ast_res.value(), engine_->GetCatalog());
  if (!bound_res.ok()) return bound_res.error();
  return ExecuteBound(*bound_res.value());
}

Result<std::vector<ExecutionResult>> Database::ExecuteScript(std::string_view sql) {
  auto stmts_res = ParseStatements(sql);
  if (!stmts_res.ok()) return stmts_res.error();
  std::vector<ExecutionResult> results;
  results.reserve(stmts_res.value().size());
  for (const auto& stmt : stmts_res.value()) {
    auto bound_res = BindStatement(*stmt, engine_->GetCatalog());
    if (!bound_res.ok()) return bound_res.error();
    auto exec_res = ExecuteBound(*bound_res.value());
    if (!exec_res.ok()) return exec_res.error();
    results.push_back(std::move(exec_res.value()));
  }
  return results;
}

Result<ExecutionResult> Database::ExecuteBound(const BoundStatement& stmt) {
  if (const auto* ct = std::get_if<BoundCreateTable>(&stmt.node)) {
    if (ct->if_not_exists && engine_->GetCatalog().GetTable(ct->table_name).ok()) {
      return ExecutionResult{{}, {}, 0, "Table already exists", {}};
    }
    auto tmeta = engine_->CreateTable(ct->table_name, ct->schema);
    if (!tmeta.ok()) return tmeta.error();

    if (ct->primary_key_column.has_value()) {
      const std::string idx_name = "__pk_" + ct->table_name + "_" + *ct->primary_key_column;
      auto imeta =
          engine_->CreateIndex(idx_name, ct->table_name, *ct->primary_key_column, true, true);
      if (!imeta.ok()) {
        (void)engine_->DropTable(ct->table_name);
        return imeta.error();
      }
    }
    for (const auto& ucol : ct->unique_columns) {
      const std::string idx_name = "__uq_" + ct->table_name + "_" + ucol;
      auto imeta = engine_->CreateIndex(idx_name, ct->table_name, ucol, true, false);
      if (!imeta.ok()) {
        (void)engine_->DropTable(ct->table_name);
        return imeta.error();
      }
    }
    return ExecutionResult{{}, {}, 0, "Table '" + ct->table_name + "' created", {}};
  }

  if (const auto* dt = std::get_if<BoundDropTable>(&stmt.node)) {
    if (dt->if_exists && !engine_->GetCatalog().GetTable(dt->table_name).ok()) {
      return ExecutionResult{{}, {}, 0, "Table does not exist", {}};
    }
    if (const Status s = engine_->DropTable(dt->table_name); !s.ok()) return s.error();
    return ExecutionResult{{}, {}, 0, "Table '" + dt->table_name + "' dropped", {}};
  }

  if (const auto* ci = std::get_if<BoundCreateIndex>(&stmt.node)) {
    if (ci->if_not_exists && engine_->GetCatalog().GetIndex(ci->index_name).ok()) {
      return ExecutionResult{{}, {}, 0, "Index already exists", {}};
    }
    auto imeta =
        engine_->CreateIndex(ci->index_name, ci->table_name, ci->column_name, ci->unique, false);
    if (!imeta.ok()) return imeta.error();
    return ExecutionResult{{}, {}, 0, "Index '" + ci->index_name + "' created", {}};
  }

  if (const auto* di = std::get_if<BoundDropIndex>(&stmt.node)) {
    if (di->if_exists && !engine_->GetCatalog().GetIndex(di->index_name).ok()) {
      return ExecutionResult{{}, {}, 0, "Index does not exist", {}};
    }
    if (const Status s = engine_->DropIndex(di->index_name); !s.ok()) return s.error();
    return ExecutionResult{{}, {}, 0, "Index '" + di->index_name + "' dropped", {}};
  }

  if (const auto* ins = std::get_if<BoundInsert>(&stmt.node)) {
    // Pre-check uniqueness within the batch and against existing index entries before mutating.
    const auto indexes = engine_->GetCatalog().ListIndexesForTable(ins->table.id);
    for (const auto& imeta : indexes) {
      const auto col_idx = ins->table.schema.FindColumn(imeta.column_name);
      if (!col_idx.has_value()) continue;

      auto bt_res = engine_->OpenIndex(imeta.name);
      if (!bt_res.ok()) return bt_res.error();
      std::unordered_set<std::int64_t> batch_keys;
      for (const auto& row : ins->rows) {
        const auto key = BTreeIndex::ExtractKey(row[*col_idx]);
        if (!key.ok()) return key.error();
        if (!batch_keys.insert(key.value()).second) {
          return Result<ExecutionResult>::Err(ErrorCode::kAlreadyExists,
                                              "duplicate key in INSERT batch");
        }
        if (bt_res.value().Get(key.value()).ok()) {
          return Result<ExecutionResult>::Err(ErrorCode::kAlreadyExists,
                                              "duplicate key violates unique constraint");
        }
      }
    }

    std::vector<RecordId> inserted_rids;
    inserted_rids.reserve(ins->rows.size());
    for (const auto& row : ins->rows) {
      auto rid = engine_->InsertRow(ins->table.name, row);
      if (!rid.ok()) {
        for (const RecordId prev_rid : inserted_rids) {
          (void)engine_->DeleteRow(ins->table.name, prev_rid);
        }
        return rid.error();
      }
      inserted_rids.push_back(rid.value());
    }
    return ExecutionResult{{},
                           {},
                           inserted_rids.size(),
                           std::to_string(inserted_rids.size()) + " row(s) inserted",
                           {}};
  }

  if (const auto* upd = std::get_if<BoundUpdate>(&stmt.node)) {
    auto table_res = engine_->OpenTable(upd->table.name);
    if (!table_res.ok()) return table_res.error();

    struct PendingUpdate {
      RecordId rid;
      std::vector<Value> new_row;
    };
    std::vector<PendingUpdate> updates;
    Status scan_err = Status::Ok();

    const Status scan_s =
        table_res.value().Scan([&](RecordId rid, std::span<const std::byte> bytes) {
          auto row_res = upd->table.schema.DecodeTuple(bytes);
          if (!row_res.ok()) {
            scan_err = Status(row_res.error());
            return false;
          }
          if (upd->where != nullptr) {
            auto pred = EvalBoundPredicate(*upd->where, row_res.value());
            if (!pred.ok()) {
              scan_err = Status(pred.error());
              return false;
            }
            if (!IsTrue(pred.value())) {
              return true;
            }
          }
          std::vector<Value> updated = row_res.value();
          for (const auto& a : upd->assignments) {
            auto val = EvalBoundExpr(*a.value, row_res.value());
            if (!val.ok()) {
              scan_err = Status(val.error());
              return false;
            }
            auto casted = CastValue(val.value(), a.column_type);
            if (!casted.ok()) {
              scan_err = Status(casted.error());
              return false;
            }
            if (casted.value().IsNull() && !a.nullable) {
              scan_err = Status::Err(ErrorCode::kInvalidArgument,
                                     "NULL value for NOT NULL column '" + a.column_name + "'");
              return false;
            }
            updated[a.column_index] = std::move(casted.value());
          }
          updates.push_back(PendingUpdate{rid, std::move(updated)});
          return true;
        });
    if (!scan_s.ok()) return scan_s.error();
    if (!scan_err.ok()) return scan_err.error();

    std::size_t count = 0;
    for (const auto& u : updates) {
      auto res = engine_->UpdateRow(upd->table.name, u.rid, u.new_row);
      if (!res.ok()) return res.error();
      ++count;
    }
    return ExecutionResult{{}, {}, count, std::to_string(count) + " row(s) updated", {}};
  }

  if (const auto* del = std::get_if<BoundDelete>(&stmt.node)) {
    auto table_res = engine_->OpenTable(del->table.name);
    if (!table_res.ok()) return table_res.error();

    std::vector<RecordId> to_delete;
    Status scan_err = Status::Ok();
    const Status scan_s =
        table_res.value().Scan([&](RecordId rid, std::span<const std::byte> bytes) {
          if (del->where != nullptr) {
            auto row_res = del->table.schema.DecodeTuple(bytes);
            if (!row_res.ok()) {
              scan_err = Status(row_res.error());
              return false;
            }
            auto pred = EvalBoundPredicate(*del->where, row_res.value());
            if (!pred.ok()) {
              scan_err = Status(pred.error());
              return false;
            }
            if (!IsTrue(pred.value())) {
              return true;
            }
          }
          to_delete.push_back(rid);
          return true;
        });
    if (!scan_s.ok()) return scan_s.error();
    if (!scan_err.ok()) return scan_err.error();

    for (const RecordId rid : to_delete) {
      if (const Status s = engine_->DeleteRow(del->table.name, rid); !s.ok()) {
        return s.error();
      }
    }
    return ExecutionResult{
        {}, {}, to_delete.size(), std::to_string(to_delete.size()) + " row(s) deleted", {}};
  }

  if (const auto* sel = std::get_if<BoundSelect>(&stmt.node)) {
    ExecutionContext ctx{*engine_, QueryLimits{}, false};
    OperatorPtr root;
    if (sel->tables.empty()) {
      root = std::make_unique<ValuesExecutor>(ctx, std::vector<std::vector<Value>>{{}});
    } else {
      root = std::make_unique<SeqScanExecutor>(ctx, sel->tables[0].table);
      for (const auto& j : sel->joins) {
        auto right_scan = std::make_unique<SeqScanExecutor>(ctx, j.right.table);
        BoundExprPtr on_cond = j.on_condition ? CloneBoundExpr(*j.on_condition) : nullptr;
        root = std::make_unique<NestedLoopJoinExecutor>(
            ctx, std::move(root), std::move(right_scan), j.type,
            j.right.table.schema.ColumnCount(), std::move(on_cond));
      }
    }

    if (sel->where != nullptr) {
      root = std::make_unique<FilterExecutor>(ctx, std::move(root), CloneBoundExpr(*sel->where));
    }

    std::vector<std::string> col_names;
    std::vector<BoundProjection> projs;
    col_names.reserve(sel->projections.size());
    projs.reserve(sel->projections.size());
    for (const auto& p : sel->projections) {
      col_names.push_back(p.output_name);
      projs.push_back(BoundProjection{p.output_name, CloneBoundExpr(*p.expr)});
    }

    if (sel->has_aggregates) {
      std::vector<BoundExprPtr> gb;
      gb.reserve(sel->group_by.size());
      for (const auto& g : sel->group_by) {
        gb.push_back(CloneBoundExpr(*g));
      }
      BoundExprPtr having = sel->having ? CloneBoundExpr(*sel->having) : nullptr;
      root = std::make_unique<HashAggregateExecutor>(ctx, std::move(root), std::move(gb),
                                                     std::move(having), std::move(projs));

      if (!sel->order_by.empty()) {
        std::vector<BoundOrderBy> post_ob;
        for (const auto& ob : sel->order_by) {
          std::optional<std::size_t> matched_col;
          for (std::size_t i = 0; i < sel->projections.size(); ++i) {
            const auto& pe = *sel->projections[i].expr;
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
            return Result<ExecutionResult>::Err(
                ErrorCode::kInvalidArgument,
                "ORDER BY in aggregate query must reference a projected column or alias");
          }
          auto ref = std::make_unique<BoundExpr>();
          ref->result_type = sel->projections[*matched_col].expr->result_type;
          ref->node = BoundColumnRef{"", sel->projections[*matched_col].output_name, *matched_col,
                                     ref->result_type};
          post_ob.push_back(BoundOrderBy{std::move(ref), ob.desc});
        }
        root = std::make_unique<SortExecutor>(ctx, std::move(root), std::move(post_ob));
      }
    } else {
      if (!sel->order_by.empty()) {
        std::vector<BoundOrderBy> obs;
        obs.reserve(sel->order_by.size());
        for (const auto& ob : sel->order_by) {
          obs.push_back(BoundOrderBy{CloneBoundExpr(*ob.expr), ob.desc});
        }
        root = std::make_unique<SortExecutor>(ctx, std::move(root), std::move(obs));
      }
      root = std::make_unique<ProjectionExecutor>(ctx, std::move(root), std::move(projs));
    }

    if (sel->distinct) {
      root = std::make_unique<DistinctExecutor>(ctx, std::move(root));
    }
    if (sel->offset.has_value()) {
      root = std::make_unique<OffsetExecutor>(ctx, std::move(root), *sel->offset);
    }
    if (sel->limit.has_value()) {
      root = std::make_unique<LimitExecutor>(ctx, std::move(root), *sel->limit);
    }

    if (const Status s = root->Init(); !s.ok()) {
      root->Close();
      return s.error();
    }
    std::vector<std::vector<Value>> rows;
    while (true) {
      auto next_res = root->Next();
      if (!next_res.ok()) {
        root->Close();
        return next_res.error();
      }
      if (!next_res.value().has_value()) {
        break;
      }
      rows.push_back(std::move(next_res.value()->values));
    }
    root->Close();
    return ExecutionResult{std::move(col_names), std::move(rows), 0, {}, {}};
  }

  return Result<ExecutionResult>::Err(ErrorCode::kInvalidArgument,
                                      "EXPLAIN execution scheduled for P3-M7");
}

}  // namespace reltran::sql
