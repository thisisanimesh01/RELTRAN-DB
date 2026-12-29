#include "reltran/auth.hpp"
#include "reltran/client_sdk.hpp"
#include "reltran/database.hpp"
#include "reltran/db_server.hpp"
#include "reltran/query_executor.hpp"
#include "reltran/query_planner.hpp"
#include "reltran/sql_binder.hpp"
#include "reltran/sql_parser.hpp"
#include "reltran/wire_protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sys/resource.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

double UsBetween(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::micro>(b - a).count();
}

void PrintStatsLine(const std::string& label, std::vector<double>& samples_us) {
  if (samples_us.empty()) return;
  std::sort(samples_us.begin(), samples_us.end());
  const double sum = std::accumulate(samples_us.begin(), samples_us.end(), 0.0);
  const double avg = sum / static_cast<double>(samples_us.size());
  const double p50 = samples_us[samples_us.size() / 2];
  const double p95 = samples_us[static_cast<std::size_t>(0.95 * static_cast<double>(samples_us.size() - 1))];
  const double p99 = samples_us[static_cast<std::size_t>(0.99 * static_cast<double>(samples_us.size() - 1))];
  std::cout << std::left << std::setw(36) << label
            << " | avg=" << std::fixed << std::setprecision(2) << std::setw(8) << avg << " us"
            << " | p50=" << std::setw(8) << p50 << " us"
            << " | p95=" << std::setw(8) << p95 << " us"
            << " | p99=" << std::setw(8) << p99 << " us\n";
}

}  // namespace

int main() {
  const auto tmp_dir = std::filesystem::temp_directory_path() / "reltran_p7_m1_profile";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  const auto db_path = tmp_dir / "prof.rtdb";
  const auto users_path = tmp_dir / "users.json";

  auto db_res = reltran::sql::Database::Create(db_path, 4096, 512);
  if (!db_res.ok()) return 1;
  std::shared_ptr<reltran::sql::Database> db = std::move(db_res.value());

  if (!db->Execute("CREATE TABLE prof (id BIGINT PRIMARY KEY, val BIGINT, name VARCHAR(64));").ok()) {
    return 1;
  }
  {
    auto ins = db->Prepare("INSERT INTO prof VALUES (?, ?, ?);");
    if (!ins.ok()) return 1;
    for (std::int64_t i = 1; i <= 1000; ++i) {
      std::vector<reltran::Value> p = {reltran::Value::Int64(i), reltran::Value::Int64(i * 10),
                                       reltran::Value::Varchar("item_" + std::to_string(i))};
      if (!db->ExecutePrepared(ins.value().statement_id, p).ok()) return 1;
    }
    (void)db->ClosePrepared(ins.value().statement_id);
  }

  std::cout << "=== 1. Embedded Pipeline Breakdown (1,000-row table, 500 iterations) ===\n";
  {
    std::vector<double> parse_us, bind_us, plan_us, exec_us, e2e_us, prep_us;
    auto prep = db->Prepare("SELECT id, val, name FROM prof WHERE id = ?;");
    if (!prep.ok()) return 1;

    for (int i = 0; i < 500; ++i) {
      const std::string sql = "SELECT id, val, name FROM prof WHERE id = " +
                              std::to_string((i % 1000) + 1) + ";";
      const auto t0 = Clock::now();
      auto stmt = reltran::sql::ParseStatement(sql);
      const auto t1 = Clock::now();
      if (!stmt.ok()) return 1;
      auto bound = reltran::sql::BindStatement(*stmt.value(), db->Engine().GetCatalog());
      const auto t2 = Clock::now();
      if (!bound.ok()) return 1;
      const auto* bsel = std::get_if<reltran::sql::BoundSelect>(&bound.value()->node);
      auto plan = reltran::sql::BuildQueryPlan(*bsel, db->Engine(), true, true);
      const auto t3 = Clock::now();
      if (!plan.ok()) return 1;
      reltran::sql::ExecutionContext ctx{db->Engine(), reltran::sql::QueryLimits{}, false, nullptr, nullptr};
      auto op = reltran::sql::BuildPhysicalOperators(plan.value().physical_root, ctx);
      if (!op.ok()) return 1;
      (void)op.value()->Init();
      while (true) {
        auto r = op.value()->Next();
        if (!r.ok() || !r.value().has_value()) break;
      }
      op.value()->Close();
      const auto t4 = Clock::now();

      parse_us.push_back(UsBetween(t0, t1));
      bind_us.push_back(UsBetween(t1, t2));
      plan_us.push_back(UsBetween(t2, t3));
      exec_us.push_back(UsBetween(t3, t4));

      const auto e0 = Clock::now();
      auto er = db->Execute(sql);
      const auto e1 = Clock::now();
      if (!er.ok()) return 1;
      e2e_us.push_back(UsBetween(e0, e1));

      std::vector<reltran::Value> params = {reltran::Value::Int64((i % 1000) + 1)};
      const auto p0 = Clock::now();
      auto pr = db->ExecutePrepared(prep.value().statement_id, params);
      const auto p1 = Clock::now();
      if (!pr.ok()) return 1;
      prep_us.push_back(UsBetween(p0, p1));
    }
    (void)db->ClosePrepared(prep.value().statement_id);

    PrintStatsLine("Embed Lex+Parse", parse_us);
    PrintStatsLine("Embed SemanticBind", bind_us);
    PrintStatsLine("Embed QueryPlan", plan_us);
    PrintStatsLine("Embed PhysicalExec (no txn)", exec_us);
    PrintStatsLine("Embed Execute() (autocommit)", e2e_us);
    PrintStatsLine("Embed ExecutePrepared() (autocommit)", prep_us);
  }

  std::cout << "\n=== 2. Wire Serialization Breakdown (500 iterations) ===\n";
  {
    std::vector<double> enc_us, dec_us;
    reltran::net::QueryResultPayload qr;
    qr.column_names = {"id", "val", "name"};
    qr.rows = {{reltran::Value::Int64(42), reltran::Value::Int64(420), reltran::Value::Varchar("item_42")}};
    for (int i = 0; i < 500; ++i) {
      const auto t0 = Clock::now();
      auto enc = reltran::net::EncodeQueryResult(qr);
      auto frame = reltran::net::EncodeFrame(reltran::net::WireMessageType::kQueryResult,
                                              static_cast<std::uint64_t>(i + 1), enc.value());
      const auto t1 = Clock::now();
      reltran::net::FrameDecoder fdec;
      auto step = fdec.DecodeOne(frame.value());
      auto res = reltran::net::DecodeQueryResult(step.frame.payload);
      const auto t2 = Clock::now();
      if (!res.ok()) return 1;
      enc_us.push_back(UsBetween(t0, t1));
      dec_us.push_back(UsBetween(t1, t2));
    }
    PrintStatsLine("Wire EncodeFrame+QueryResult", enc_us);
    PrintStatsLine("Wire DecodeFrame+QueryResult", dec_us);
  }

  std::cout << "\n=== 3. Client-Server Loopback Breakdown (500 iterations) ===\n";
  {
    auto auth_mgr = std::make_shared<reltran::auth::AuthManager>(users_path);
    if (!auth_mgr->InitializeAdmin("admin", "AdminProf#123").ok()) return 1;
    reltran::net::ServerConfig cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.worker_threads = 4;
    reltran::net::DatabaseServer server(db, cfg, auth_mgr);
    if (!server.Start().ok()) return 1;

    reltran::client::ClientConfig ccfg;
    ccfg.host = "127.0.0.1";
    ccfg.port = server.BoundPort();
    ccfg.username = "admin";
    ccfg.password = "AdminProf#123";
    auto conn = reltran::client::ClientConnection::Connect(ccfg);
    if (!conn.ok()) return 1;

    auto prep = reltran::client::ClientPreparedStatement::Prepare(
        conn.value(), "SELECT id, val, name FROM prof WHERE id = ?;");
    if (!prep.ok()) return 1;

    // Warmup
    for (int i = 0; i < 20; ++i) {
      std::vector<reltran::Value> p = {reltran::Value::Int64(1)};
      (void)prep.value().Execute(p);
    }

    const auto m0 = server.Metrics();
    std::vector<double> cli_ping_us, cli_sql_us, cli_prep_us;
    for (int i = 0; i < 200; ++i) {
      const auto t0 = Clock::now();
      (void)conn.value().Ping();
      const auto t1 = Clock::now();
      cli_ping_us.push_back(UsBetween(t0, t1));
    }
    for (int i = 0; i < 200; ++i) {
      const auto t0 = Clock::now();
      (void)conn.value().Execute("SELECT id, val, name FROM prof WHERE id = " +
                                 std::to_string((i % 1000) + 1) + ";");
      const auto t1 = Clock::now();
      cli_sql_us.push_back(UsBetween(t0, t1));
    }
    for (int i = 0; i < 200; ++i) {
      std::vector<reltran::Value> p = {reltran::Value::Int64((i % 1000) + 1)};
      const auto t0 = Clock::now();
      (void)prep.value().Execute(p);
      const auto t1 = Clock::now();
      cli_prep_us.push_back(UsBetween(t0, t1));
    }
    const auto m1 = server.Metrics();
    const double server_avg_us =
        static_cast<double>(m1.total_latency_us - m0.total_latency_us) / 400.0;

    PrintStatsLine("Client Ping RTT", cli_ping_us);
    PrintStatsLine("Client Ordinary SQL RTT", cli_sql_us);
    PrintStatsLine("Client Prepared SQL RTT", cli_prep_us);
    std::cout << "Server-side avg execution latency (400 queries): " << std::fixed
              << std::setprecision(2) << server_avg_us << " us\n";

    (void)prep.value().Close();
    conn.value().Close();
    server.Stop();
  }

  (void)db->Close();
  std::filesystem::remove_all(tmp_dir);
  return 0;
}
