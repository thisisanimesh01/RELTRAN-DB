#include "reltran/database.hpp"

#if defined(RELTRAN_HAS_SQLITE3)
#include <sqlite3.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <sys/resource.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct CompRow {
  std::string engine;
  std::string workload;
  std::size_t dataset_rows{0};
  std::uint64_t ops{0};
  double elapsed_ms{0.0};
  double ops_per_sec{0.0};
  double p50_us{0.0};
  double p95_us{0.0};
  double p99_us{0.0};
  std::uint64_t db_bytes{0};
  std::uint64_t wal_bytes{0};
};

double Pct(std::vector<double>& v, double p) {
  if (v.empty()) return 0.0;
  return v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))];
}

template <typename Fn>
CompRow MeasureOps(const std::string& engine,
                   const std::string& workload,
                   std::size_t dataset_rows,
                   std::uint64_t warmup,
                   std::uint64_t iters,
                   std::uint64_t db_bytes,
                   std::uint64_t wal_bytes,
                   Fn&& fn) {
  for (std::uint64_t i = 0; i < warmup; ++i) {
    if (!fn(i)) {
      std::cerr << "Warmup failed: " << engine << " / " << workload << '\n';
      std::abort();
    }
  }
  std::vector<double> lats;
  lats.reserve(iters);
  const auto t0 = Clock::now();
  for (std::uint64_t i = 0; i < iters; ++i) {
    const auto s = Clock::now();
    if (!fn(i)) {
      std::cerr << "Iter failed: " << engine << " / " << workload << '\n';
      std::abort();
    }
    const auto e = Clock::now();
    lats.push_back(std::chrono::duration<double, std::micro>(e - s).count());
  }
  const auto t1 = Clock::now();
  std::sort(lats.begin(), lats.end());
  const double elapsed_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  CompRow r;
  r.engine = engine;
  r.workload = workload;
  r.dataset_rows = dataset_rows;
  r.ops = iters;
  r.elapsed_ms = elapsed_ms;
  r.ops_per_sec = elapsed_ms > 0.0 ? (static_cast<double>(iters) * 1000.0 / elapsed_ms) : 0.0;
  r.p50_us = Pct(lats, 0.50);
  r.p95_us = Pct(lats, 0.95);
  r.p99_us = Pct(lats, 0.99);
  r.db_bytes = db_bytes;
  r.wal_bytes = wal_bytes;
  return r;
}

std::uint64_t FileSizeOrZero(const std::filesystem::path& p) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(p, ec);
  return ec ? 0ULL : static_cast<std::uint64_t>(sz);
}

void RunRelTranSuite(std::size_t n_rows,
                     const std::filesystem::path& dir,
                     std::vector<CompRow>& out) {
  const auto db_path = dir / ("reltran_" + std::to_string(n_rows) + ".rtdb");
  const auto wal_path = std::filesystem::path(db_path.string() + ".wal");
  std::filesystem::remove(db_path);
  std::filesystem::remove(wal_path);

  auto db_res = reltran::sql::Database::Create(db_path, 4096, 512);
  if (!db_res.ok()) std::abort();
  auto db = std::move(db_res.value());

  if (!db->Execute("CREATE TABLE depts (id BIGINT PRIMARY KEY, name VARCHAR(32));").ok() ||
      !db->Execute("CREATE TABLE items (id BIGINT PRIMARY KEY, dept_id BIGINT, val BIGINT, "
                   "label VARCHAR(32));")
           .ok()) {
    std::abort();
  }

  // Seed 20 depts
  {
    auto ins = db->Prepare("INSERT INTO depts VALUES (?, ?);");
    if (!ins.ok()) std::abort();
    for (std::int64_t d = 1; d <= 20; ++d) {
      std::vector<reltran::Value> p = {reltran::Value::Int64(d),
                                       reltran::Value::Varchar("dept_" + std::to_string(d))};
      if (!db->ExecutePrepared(ins.value().statement_id, p).ok()) std::abort();
    }
    (void)db->ClosePrepared(ins.value().statement_id);
  }

  // Batched insert of n_rows in 1 explicit transaction
  {
    auto ins = db->Prepare("INSERT INTO items VALUES (?, ?, ?, ?);");
    if (!ins.ok()) std::abort();
    const auto t0 = Clock::now();
    if (!db->Execute("BEGIN;").ok()) std::abort();
    for (std::size_t i = 1; i <= n_rows; ++i) {
      const auto id = static_cast<std::int64_t>(i);
      std::vector<reltran::Value> p = {
          reltran::Value::Int64(id),
          reltran::Value::Int64((id % 20) + 1),
          reltran::Value::Int64(id * 3),
          reltran::Value::Varchar("item_" + std::to_string(id)),
      };
      if (!db->ExecutePrepared(ins.value().statement_id, p).ok()) std::abort();
    }
    if (!db->Execute("COMMIT;").ok()) std::abort();
    const auto t1 = Clock::now();
    (void)db->ClosePrepared(ins.value().statement_id);
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    out.push_back(CompRow{"RelTran-DB",
                          "BatchedInsert",
                          n_rows,
                          n_rows,
                          ms,
                          static_cast<double>(n_rows) * 1000.0 / ms,
                          0.0,
                          0.0,
                          0.0,
                          FileSizeOrZero(db_path),
                          FileSizeOrZero(wal_path)});
  }

  const std::uint64_t db_sz = FileSizeOrZero(db_path);
  const std::uint64_t wal_sz = FileSizeOrZero(wal_path);

  // Indexed Point Lookup (Prepared)
  {
    auto p = db->Prepare("SELECT id, val FROM items WHERE id = ?;");
    if (!p.ok()) std::abort();
    out.push_back(MeasureOps("RelTran-DB", "PointLookup", n_rows, 50, 500, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               const std::int64_t id = static_cast<std::int64_t>((i % n_rows) + 1);
                               std::vector<reltran::Value> params = {reltran::Value::Int64(id)};
                               auto r = db->ExecutePrepared(p.value().statement_id, params);
                               return r.ok() && r.value().rows.size() == 1 &&
                                      r.value().rows[0][0].AsInt64() == id;
                             }));
    (void)db->ClosePrepared(p.value().statement_id);
  }

  // Range Scan (100 rows)
  {
    auto p = db->Prepare("SELECT id, val FROM items WHERE id >= ? AND id <= ?;");
    if (!p.ok()) std::abort();
    out.push_back(MeasureOps("RelTran-DB", "RangeScan100", n_rows, 10, 100, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               const std::int64_t lo =
                                   static_cast<std::int64_t>((i % (n_rows - 100)) + 1);
                               std::vector<reltran::Value> params = {
                                   reltran::Value::Int64(lo), reltran::Value::Int64(lo + 99)};
                               auto r = db->ExecutePrepared(p.value().statement_id, params);
                               return r.ok() && r.value().rows.size() == 100;
                             }));
    (void)db->ClosePrepared(p.value().statement_id);
  }

  // SeqScan COUNT(*)
  out.push_back(MeasureOps("RelTran-DB", "SeqScanCount", n_rows, 5, 50, db_sz, wal_sz,
                           [&](std::uint64_t) {
                             auto r = db->Execute("SELECT COUNT(*) FROM items;");
                             return r.ok() && r.value().rows.size() == 1 &&
                                    static_cast<std::size_t>(r.value().rows[0][0].AsInt64()) == n_rows;
                           }));

  // GroupBy + OrderBy
  out.push_back(MeasureOps("RelTran-DB", "GroupByOrderBy", n_rows, 3, 20, db_sz, wal_sz,
                           [&](std::uint64_t) {
                             auto r = db->Execute(
                                 "SELECT dept_id, COUNT(*), SUM(val) FROM items "
                                 "GROUP BY dept_id ORDER BY dept_id ASC;");
                             return r.ok() && r.value().rows.size() == 20;
                           }));

  // Inner Join + GroupBy
  out.push_back(MeasureOps("RelTran-DB", "InnerJoinGroupBy", n_rows, 3, 20, db_sz, wal_sz,
                           [&](std::uint64_t) {
                             auto r = db->Execute(
                                 "SELECT d.name, COUNT(*) FROM items i INNER JOIN depts d "
                                 "ON i.dept_id = d.id GROUP BY d.name ORDER BY d.name ASC;");
                             return r.ok() && r.value().rows.size() == 20;
                           }));

  // Durable single-row UPDATE
  {
    auto p = db->Prepare("UPDATE items SET val = val + 1 WHERE id = ?;");
    if (!p.ok()) std::abort();
    out.push_back(MeasureOps("RelTran-DB", "DurableUpdate", n_rows, 2, 25, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               std::vector<reltran::Value> params = {
                                   reltran::Value::Int64(static_cast<std::int64_t>((i % n_rows) + 1))};
                               return db->ExecutePrepared(p.value().statement_id, params).ok();
                             }));
    (void)db->ClosePrepared(p.value().statement_id);
  }

  // Durable single-row DELETE
  {
    auto p = db->Prepare("DELETE FROM items WHERE id = ?;");
    if (!p.ok()) std::abort();
    out.push_back(MeasureOps("RelTran-DB", "DurableDelete", n_rows, 2, 25, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               std::vector<reltran::Value> params = {
                                   reltran::Value::Int64(static_cast<std::int64_t>(n_rows - i - 5))};
                               return db->ExecutePrepared(p.value().statement_id, params).ok();
                             }));
    (void)db->ClosePrepared(p.value().statement_id);
  }

  (void)db->Close();

  // Reopen / Startup
  {
    const auto t0 = Clock::now();
    auto reopened = reltran::sql::Database::Open(db_path, 512);
    const auto t1 = Clock::now();
    if (!reopened.ok()) std::abort();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    out.push_back(CompRow{"RelTran-DB", "ReopenOpen", n_rows, 1, ms, 1000.0 / ms, ms * 1000.0,
                          ms * 1000.0, ms * 1000.0, FileSizeOrZero(db_path),
                          FileSizeOrZero(wal_path)});
    (void)reopened.value()->Close();
  }
}

#if defined(RELTRAN_HAS_SQLITE3)
void ExecSqlite(sqlite3* db, const char* sql) {
  char* err = nullptr;
  if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
    std::cerr << "SQLite error: " << (err ? err : "unknown") << '\n';
    sqlite3_free(err);
    std::abort();
  }
}

void RunSqliteSuite(std::size_t n_rows,
                    const std::filesystem::path& dir,
                    std::vector<CompRow>& out) {
  const auto db_path = dir / ("sqlite_" + std::to_string(n_rows) + ".db");
  const auto wal_path = std::filesystem::path(db_path.string() + "-wal");
  std::filesystem::remove(db_path);
  std::filesystem::remove(wal_path);

  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) std::abort();
  ExecSqlite(db, "PRAGMA journal_mode=WAL;");
  ExecSqlite(db, "PRAGMA synchronous=FULL;");
  ExecSqlite(db, "PRAGMA cache_size=-2048;");
  ExecSqlite(db, "CREATE TABLE depts (id INTEGER PRIMARY KEY, name TEXT);");
  ExecSqlite(db, "CREATE TABLE items (id INTEGER PRIMARY KEY, dept_id INTEGER, val INTEGER, label TEXT);");

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO depts VALUES (?, ?);", -1, &st, nullptr) != SQLITE_OK)
      std::abort();
    for (std::int64_t d = 1; d <= 20; ++d) {
      std::string nm = "dept_" + std::to_string(d);
      sqlite3_bind_int64(st, 1, d);
      sqlite3_bind_text(st, 2, nm.c_str(), static_cast<int>(nm.size()), SQLITE_TRANSIENT);
      if (sqlite3_step(st) != SQLITE_DONE) std::abort();
      sqlite3_reset(st);
    }
    sqlite3_finalize(st);
  }

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "INSERT INTO items VALUES (?, ?, ?, ?);", -1, &st, nullptr) != SQLITE_OK)
      std::abort();
    const auto t0 = Clock::now();
    ExecSqlite(db, "BEGIN;");
    for (std::size_t i = 1; i <= n_rows; ++i) {
      const auto id = static_cast<std::int64_t>(i);
      std::string lbl = "item_" + std::to_string(id);
      sqlite3_bind_int64(st, 1, id);
      sqlite3_bind_int64(st, 2, (id % 20) + 1);
      sqlite3_bind_int64(st, 3, id * 3);
      sqlite3_bind_text(st, 4, lbl.c_str(), static_cast<int>(lbl.size()), SQLITE_TRANSIENT);
      if (sqlite3_step(st) != SQLITE_DONE) std::abort();
      sqlite3_reset(st);
    }
    ExecSqlite(db, "COMMIT;");
    const auto t1 = Clock::now();
    sqlite3_finalize(st);
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    out.push_back(CompRow{"SQLite-WAL-FULL",
                          "BatchedInsert",
                          n_rows,
                          n_rows,
                          ms,
                          static_cast<double>(n_rows) * 1000.0 / ms,
                          0.0,
                          0.0,
                          0.0,
                          FileSizeOrZero(db_path),
                          FileSizeOrZero(wal_path)});
  }

  const std::uint64_t db_sz = FileSizeOrZero(db_path);
  const std::uint64_t wal_sz = FileSizeOrZero(wal_path);

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, val FROM items WHERE id = ?;", -1, &st, nullptr) != SQLITE_OK)
      std::abort();
    out.push_back(MeasureOps("SQLite-WAL-FULL", "PointLookup", n_rows, 50, 500, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               const std::int64_t id = static_cast<std::int64_t>((i % n_rows) + 1);
                               sqlite3_bind_int64(st, 1, id);
                               const bool ok = (sqlite3_step(st) == SQLITE_ROW) &&
                                               (sqlite3_column_int64(st, 0) == id);
                               sqlite3_reset(st);
                               return ok;
                             }));
    sqlite3_finalize(st);
  }

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT id, val FROM items WHERE id >= ? AND id <= ?;", -1, &st,
                           nullptr) != SQLITE_OK)
      std::abort();
    out.push_back(MeasureOps("SQLite-WAL-FULL", "RangeScan100", n_rows, 10, 100, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               const std::int64_t lo =
                                   static_cast<std::int64_t>((i % (n_rows - 100)) + 1);
                               sqlite3_bind_int64(st, 1, lo);
                               sqlite3_bind_int64(st, 2, lo + 99);
                               std::size_t cnt = 0;
                               while (sqlite3_step(st) == SQLITE_ROW) ++cnt;
                               sqlite3_reset(st);
                               return cnt == 100;
                             }));
    sqlite3_finalize(st);
  }

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM items;", -1, &st, nullptr) != SQLITE_OK)
      std::abort();
    out.push_back(MeasureOps("SQLite-WAL-FULL", "SeqScanCount", n_rows, 5, 50, db_sz, wal_sz,
                             [&](std::uint64_t) {
                               const bool ok = (sqlite3_step(st) == SQLITE_ROW) &&
                                               (static_cast<std::size_t>(sqlite3_column_int64(st, 0)) ==
                                                n_rows);
                               sqlite3_reset(st);
                               return ok;
                             }));
    sqlite3_finalize(st);
  }

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT dept_id, COUNT(*), SUM(val) FROM items "
                           "GROUP BY dept_id ORDER BY dept_id ASC;",
                           -1, &st, nullptr) != SQLITE_OK)
      std::abort();
    out.push_back(MeasureOps("SQLite-WAL-FULL", "GroupByOrderBy", n_rows, 3, 20, db_sz, wal_sz,
                             [&](std::uint64_t) {
                               std::size_t cnt = 0;
                               while (sqlite3_step(st) == SQLITE_ROW) ++cnt;
                               sqlite3_reset(st);
                               return cnt == 20;
                             }));
    sqlite3_finalize(st);
  }

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT d.name, COUNT(*) FROM items i INNER JOIN depts d "
                           "ON i.dept_id = d.id GROUP BY d.name ORDER BY d.name ASC;",
                           -1, &st, nullptr) != SQLITE_OK)
      std::abort();
    out.push_back(MeasureOps("SQLite-WAL-FULL", "InnerJoinGroupBy", n_rows, 3, 20, db_sz, wal_sz,
                             [&](std::uint64_t) {
                               std::size_t cnt = 0;
                               while (sqlite3_step(st) == SQLITE_ROW) ++cnt;
                               sqlite3_reset(st);
                               return cnt == 20;
                             }));
    sqlite3_finalize(st);
  }

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "UPDATE items SET val = val + 1 WHERE id = ?;", -1, &st, nullptr) !=
        SQLITE_OK)
      std::abort();
    out.push_back(MeasureOps("SQLite-WAL-FULL", "DurableUpdate", n_rows, 2, 25, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               sqlite3_bind_int64(st, 1, static_cast<std::int64_t>((i % n_rows) + 1));
                               const bool ok = sqlite3_step(st) == SQLITE_DONE;
                               sqlite3_reset(st);
                               return ok;
                             }));
    sqlite3_finalize(st);
  }

  {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db, "DELETE FROM items WHERE id = ?;", -1, &st, nullptr) != SQLITE_OK)
      std::abort();
    out.push_back(MeasureOps("SQLite-WAL-FULL", "DurableDelete", n_rows, 2, 25, db_sz, wal_sz,
                             [&](std::uint64_t i) {
                               sqlite3_bind_int64(st, 1,
                                                  static_cast<std::int64_t>(n_rows - i - 5));
                               const bool ok = sqlite3_step(st) == SQLITE_DONE;
                               sqlite3_reset(st);
                               return ok;
                             }));
    sqlite3_finalize(st);
  }

  sqlite3_close(db);

  {
    const auto t0 = Clock::now();
    sqlite3* db2 = nullptr;
    if (sqlite3_open(db_path.c_str(), &db2) != SQLITE_OK) std::abort();
    ExecSqlite(db2, "SELECT COUNT(*) FROM items;");
    const auto t1 = Clock::now();
    sqlite3_close(db2);
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    out.push_back(CompRow{"SQLite-WAL-FULL", "ReopenOpen", n_rows, 1, ms, 1000.0 / ms, ms * 1000.0,
                          ms * 1000.0, ms * 1000.0, FileSizeOrZero(db_path),
                          FileSizeOrZero(wal_path)});
  }
}
#endif

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path out_dir = "benchmarks/results";
  if (argc > 1) out_dir = argv[1];
  std::filesystem::create_directories(out_dir);

  const auto tmp_dir = std::filesystem::temp_directory_path() / "reltran_p7_m3_comp";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);

  std::vector<CompRow> rows;
  for (std::size_t n_rows : {std::size_t{1000}, std::size_t{10000}}) {
    RunRelTranSuite(n_rows, tmp_dir, rows);
#if defined(RELTRAN_HAS_SQLITE3)
    RunSqliteSuite(n_rows, tmp_dir, rows);
#endif
  }

  std::cout << std::left << std::setw(16) << "Engine" << " | " << std::setw(17) << "Workload"
            << " | " << std::setw(6) << "Rows" << " | " << std::setw(11) << "Ops/s"
            << " | " << std::setw(9) << "p50(us)" << " | " << std::setw(9) << "p95(us)"
            << " | " << std::setw(9) << "DB(B)" << " | WAL(B)\n";
  std::cout << std::string(102, '-') << '\n';
  for (const auto& r : rows) {
    std::cout << std::left << std::setw(16) << r.engine << " | " << std::setw(17) << r.workload
              << " | " << std::setw(6) << r.dataset_rows << " | " << std::fixed
              << std::setprecision(1) << std::setw(11) << r.ops_per_sec << " | "
              << std::setprecision(2) << std::setw(9) << r.p50_us << " | " << std::setw(9)
              << r.p95_us << " | " << std::setw(9) << r.db_bytes << " | " << r.wal_bytes << '\n';
  }

  {
    std::ofstream csv(out_dir / "comparative_results.csv");
    csv << "engine,workload,dataset_rows,ops,elapsed_ms,ops_per_sec,p50_us,p95_us,p99_us,db_bytes,wal_bytes\n";
    for (const auto& r : rows) {
      csv << r.engine << ',' << r.workload << ',' << r.dataset_rows << ',' << r.ops << ','
          << r.elapsed_ms << ',' << r.ops_per_sec << ',' << r.p50_us << ',' << r.p95_us << ','
          << r.p99_us << ',' << r.db_bytes << ',' << r.wal_bytes << '\n';
    }
  }
  {
    std::ofstream js(out_dir / "comparative_results.json");
    js << "[\n";
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const auto& r = rows[i];
      js << "  {\"engine\":\"" << r.engine << "\",\"workload\":\"" << r.workload
         << "\",\"dataset_rows\":" << r.dataset_rows << ",\"ops\":" << r.ops
         << ",\"elapsed_ms\":" << r.elapsed_ms << ",\"ops_per_sec\":" << r.ops_per_sec
         << ",\"p50_us\":" << r.p50_us << ",\"p95_us\":" << r.p95_us
         << ",\"p99_us\":" << r.p99_us << ",\"db_bytes\":" << r.db_bytes
         << ",\"wal_bytes\":" << r.wal_bytes << "}"
         << (i + 1 < rows.size() ? "," : "") << "\n";
    }
    js << "]\n";
  }

  std::filesystem::remove_all(tmp_dir);
  return 0;
}
