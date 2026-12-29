#include "reltran/auth.hpp"
#include "reltran/client_sdk.hpp"
#include "reltran/database.hpp"
#include "reltran/db_server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct BenchResult {
  std::string name;
  std::size_t clients{1};
  std::uint64_t attempted{0};
  std::uint64_t succeeded{0};
  std::uint64_t errors{0};
  double elapsed_sec{0.0};
  double p50_ms{0.0};
  double p95_ms{0.0};
  double p99_ms{0.0};
  double max_ms{0.0};
};

double PercentileMs(std::vector<double>& sorted_ms, double p) {
  if (sorted_ms.empty()) return 0.0;
  const std::size_t idx =
      static_cast<std::size_t>(p * static_cast<double>(sorted_ms.size() - 1));
  return sorted_ms[idx];
}

void PrintResult(const BenchResult& r) {
  const double tput = r.elapsed_sec > 0.0 ? static_cast<double>(r.succeeded) / r.elapsed_sec : 0.0;
  std::cout << std::left << std::setw(34) << r.name << " | clients=" << std::setw(2) << r.clients
            << " | att=" << std::setw(5) << r.attempted << " | ok=" << std::setw(5) << r.succeeded
            << " | err=" << std::setw(4) << r.errors << " | " << std::fixed << std::setprecision(1)
            << std::setw(9) << tput << " ops/s"
            << " | p50=" << std::setprecision(3) << r.p50_ms << "ms"
            << " p95=" << r.p95_ms << "ms"
            << " p99=" << r.p99_ms << "ms"
            << " max=" << r.max_ms << "ms\n";
}

reltran::client::ClientConfig MakeClientCfg(std::uint16_t port,
                                            std::string user = "admin",
                                            std::string pass = "AdminBench#123") {
  reltran::client::ClientConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = port;
  cfg.username = std::move(user);
  cfg.password = std::move(pass);
  cfg.request_timeout = std::chrono::milliseconds(10000);
  return cfg;
}

template <typename Fn>
BenchResult RunConcurrentBench(const std::string& name,
                               std::size_t num_clients,
                               std::size_t warmup_per_client,
                               std::size_t iters_per_client,
                               std::uint16_t port,
                               Fn&& op_fn) {
  std::vector<reltran::client::ClientConnection> conns;
  conns.reserve(num_clients);
  for (std::size_t i = 0; i < num_clients; ++i) {
    auto c = reltran::client::ClientConnection::Connect(MakeClientCfg(port));
    if (!c.ok()) {
      std::cerr << "Connect failed in " << name << ": " << c.error().message() << '\n';
      std::abort();
    }
    conns.push_back(std::move(c.value()));
  }

  std::atomic<std::uint64_t> attempted{0};
  std::atomic<std::uint64_t> succeeded{0};
  std::atomic<std::uint64_t> errors{0};
  std::mutex lat_mu;
  std::vector<double> latencies_ms;
  latencies_ms.reserve(num_clients * iters_per_client);

  // Warm-up
  {
    std::vector<std::thread> threads;
    for (std::size_t c = 0; c < num_clients; ++c) {
      threads.emplace_back([&, c]() {
        for (std::size_t i = 0; i < warmup_per_client; ++i) {
          (void)op_fn(conns[c], c, i);
        }
      });
    }
    for (auto& t : threads) t.join();
  }

  // Measured
  const auto t0 = Clock::now();
  {
    std::vector<std::thread> threads;
    for (std::size_t c = 0; c < num_clients; ++c) {
      threads.emplace_back([&, c]() {
        std::vector<double> local_lat;
        local_lat.reserve(iters_per_client);
        for (std::size_t i = 0; i < iters_per_client; ++i) {
          attempted.fetch_add(1, std::memory_order_relaxed);
          const auto s = Clock::now();
          const bool ok = op_fn(conns[c], c, i);
          const auto e = Clock::now();
          const double ms =
              std::chrono::duration<double, std::milli>(e - s).count();
          local_lat.push_back(ms);
          if (ok) {
            succeeded.fetch_add(1, std::memory_order_relaxed);
          } else {
            errors.fetch_add(1, std::memory_order_relaxed);
          }
        }
        std::lock_guard<std::mutex> lk(lat_mu);
        latencies_ms.insert(latencies_ms.end(), local_lat.begin(), local_lat.end());
      });
    }
    for (auto& t : threads) t.join();
  }
  const auto t1 = Clock::now();

  for (auto& c : conns) c.Close();

  std::sort(latencies_ms.begin(), latencies_ms.end());
  BenchResult res;
  res.name = name;
  res.clients = num_clients;
  res.attempted = attempted.load();
  res.succeeded = succeeded.load();
  res.errors = errors.load();
  res.elapsed_sec = std::chrono::duration<double>(t1 - t0).count();
  res.p50_ms = PercentileMs(latencies_ms, 0.50);
  res.p95_ms = PercentileMs(latencies_ms, 0.95);
  res.p99_ms = PercentileMs(latencies_ms, 0.99);
  res.max_ms = latencies_ms.empty() ? 0.0 : latencies_ms.back();
  return res;
}

}  // namespace

int main() {
  const auto tmp_dir =
      std::filesystem::temp_directory_path() / "reltran_server_bench_tmp";
  std::filesystem::remove_all(tmp_dir);
  std::filesystem::create_directories(tmp_dir);
  const auto db_path = tmp_dir / "bench.rtdb";
  const auto users_path = tmp_dir / "users.json";

  auto db_res = reltran::sql::Database::Create(db_path, 4096, 512);
  if (!db_res.ok()) {
    std::cerr << "DB create failed: " << db_res.error().message() << '\n';
    return 1;
  }
  std::shared_ptr<reltran::sql::Database> db = std::move(db_res.value());

  auto auth_mgr = std::make_shared<reltran::auth::AuthManager>(users_path);
  if (const auto s = auth_mgr->InitializeAdmin("admin", "AdminBench#123"); !s.ok()) {
    std::cerr << "InitializeAdmin failed: " << s.error().message() << '\n';
    return 1;
  }

  // Seed dataset: 1,000 rows
  {
    auto r = db->Execute(
        "CREATE TABLE bench (id BIGINT PRIMARY KEY, val BIGINT, label VARCHAR(64));");
    if (!r.ok()) {
      std::cerr << "Create table failed: " << r.error().message() << '\n';
      return 1;
    }
    auto ins = db->Prepare("INSERT INTO bench VALUES (?, ?, ?);");
    if (!ins.ok()) return 1;
    for (std::int64_t i = 1; i <= 1000; ++i) {
      std::vector<reltran::Value> params = {
          reltran::Value::Int64(i),
          reltran::Value::Int64(i * 10),
          reltran::Value::Varchar("row_" + std::to_string(i)),
      };
      auto er = db->ExecutePrepared(ins.value().statement_id, params);
      if (!er.ok()) {
        std::cerr << "Seed insert failed: " << er.error().message() << '\n';
        return 1;
      }
    }
    (void)db->ClosePrepared(ins.value().statement_id);
  }

  reltran::net::ServerConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;
  cfg.max_connections = 64;
  cfg.worker_threads = 4;
  cfg.max_work_queue_size = 512;
  cfg.idle_timeout = std::chrono::milliseconds(30000);

  reltran::net::DatabaseServer server(db, cfg, auth_mgr);
  if (const auto s = server.Start(); !s.ok()) {
    std::cerr << "Server start failed: " << s.error().message() << '\n';
    return 1;
  }
  const std::uint16_t port = server.BoundPort();
  std::cout << "RelTran-DB Server Benchmark (loopback port " << port
            << ", 4 workers, max_conn=64, 1000-row table)\n";
  std::cout << std::string(118, '-') << '\n';

  // 1. Connection + PBKDF2 Auth Latency
  {
    std::vector<double> lats;
    std::uint64_t ok_cnt = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < 10; ++i) {
      const auto s = Clock::now();
      auto c = reltran::client::ClientConnection::Connect(MakeClientCfg(port));
      const auto e = Clock::now();
      lats.push_back(std::chrono::duration<double, std::milli>(e - s).count());
      if (c.ok()) {
        ++ok_cnt;
        c.value().Close();
      }
    }
    const auto t1 = Clock::now();
    std::sort(lats.begin(), lats.end());
    PrintResult(BenchResult{"Connect+PBKDF2Auth",
                            1,
                            10,
                            ok_cnt,
                            10 - ok_cnt,
                            std::chrono::duration<double>(t1 - t0).count(),
                            PercentileMs(lats, 0.50),
                            PercentileMs(lats, 0.95),
                            PercentileMs(lats, 0.99),
                            lats.back()});
  }

  // 2. Ordinary SQL vs Prepared Point Lookup (1 client)
  PrintResult(RunConcurrentBench(
      "PointLookup (Ordinary SQL)", 1, 20, 200, port,
      [](reltran::client::ClientConnection& c, std::size_t, std::size_t i) {
        const std::int64_t id = static_cast<std::int64_t>((i % 1000) + 1);
        auto r = c.Execute("SELECT id, val FROM bench WHERE id = " + std::to_string(id) + ";");
        return r.ok() && r.value().rows.size() == 1;
      }));

  // Prepared Point Lookup across 1, 2, 4, 8, 16, 32 clients
  for (std::size_t clients : {std::size_t{1}, std::size_t{2}, std::size_t{4},
                              std::size_t{8}, std::size_t{16}, std::size_t{32}}) {
    const std::size_t iters = (clients <= 4) ? 200 : 100;
    std::vector<reltran::client::ClientConnection> conns;
    std::vector<reltran::client::ClientPreparedStatement> stmts;
    for (std::size_t i = 0; i < clients; ++i) {
      auto c = reltran::client::ClientConnection::Connect(MakeClientCfg(port));
      if (!c.ok()) return 1;
      conns.push_back(std::move(c.value()));
    }
    for (std::size_t i = 0; i < clients; ++i) {
      auto p = reltran::client::ClientPreparedStatement::Prepare(
          conns[i], "SELECT id, val FROM bench WHERE id = ?;");
      if (!p.ok()) return 1;
      stmts.push_back(std::move(p.value()));
    }

    std::atomic<std::uint64_t> att{0};
    std::atomic<std::uint64_t> ok{0};
    std::atomic<std::uint64_t> err{0};
    std::mutex mu;
    std::vector<double> lats;
    // warm-up
    for (std::size_t i = 0; i < 10; ++i) {
      std::vector<reltran::Value> params = {reltran::Value::Int64(1)};
      (void)stmts[0].Execute(params);
    }
    const auto t0 = Clock::now();
    std::vector<std::thread> threads;
    for (std::size_t c = 0; c < clients; ++c) {
      threads.emplace_back([&, c]() {
        std::vector<double> local_lat;
        local_lat.reserve(iters);
        for (std::size_t i = 0; i < iters; ++i) {
          att.fetch_add(1, std::memory_order_relaxed);
          const std::int64_t id = static_cast<std::int64_t>(((c * 37 + i) % 1000) + 1);
          std::vector<reltran::Value> params = {reltran::Value::Int64(id)};
          const auto s = Clock::now();
          auto r = stmts[c].Execute(params);
          const auto e = Clock::now();
          local_lat.push_back(std::chrono::duration<double, std::milli>(e - s).count());
          if (r.ok() && r.value().rows.size() == 1) {
            ok.fetch_add(1, std::memory_order_relaxed);
          } else {
            err.fetch_add(1, std::memory_order_relaxed);
          }
        }
        std::lock_guard<std::mutex> lk(mu);
        lats.insert(lats.end(), local_lat.begin(), local_lat.end());
      });
    }
    for (auto& t : threads) t.join();
    const auto t1 = Clock::now();
    for (auto& st : stmts) (void)st.Close();
    for (auto& c : conns) c.Close();
    std::sort(lats.begin(), lats.end());
    PrintResult(BenchResult{"PointLookup (Prepared)",
                            clients,
                            att.load(),
                            ok.load(),
                            err.load(),
                            std::chrono::duration<double>(t1 - t0).count(),
                            PercentileMs(lats, 0.50),
                            PercentileMs(lats, 0.95),
                            PercentileMs(lats, 0.99),
                            lats.empty() ? 0.0 : lats.back()});
  }

  // 3. Sequential Scan
  PrintResult(RunConcurrentBench(
      "SeqScan COUNT(*)", 4, 2, 20, port,
      [](reltran::client::ClientConnection& c, std::size_t, std::size_t) {
        auto r = c.Execute("SELECT COUNT(*) FROM bench;");
        return r.ok() && !r.value().rows.empty();
      }));

  // 4. Durable Concurrent Writes (disjoint rows per client)
  PrintResult(RunConcurrentBench(
      "DurableWrite (Disjoint UPDATE)", 4, 5, 40, port,
      [](reltran::client::ClientConnection& c, std::size_t tid, std::size_t i) {
        const std::int64_t id = static_cast<std::int64_t>(tid * 100 + (i % 50) + 1);
        auto r = c.Execute("UPDATE bench SET val = val + 1 WHERE id = " + std::to_string(id) + ";");
        return r.ok();
      }));

  // 5. Mixed Read/Write (80% read / 20% write)
  PrintResult(RunConcurrentBench(
      "Mixed 80R/20W", 4, 5, 50, port,
      [](reltran::client::ClientConnection& c, std::size_t tid, std::size_t i) {
        const std::int64_t id = static_cast<std::int64_t>(tid * 100 + (i % 50) + 1);
        if (i % 5 == 0) {
          auto r = c.Execute("UPDATE bench SET val = val + 1 WHERE id = " + std::to_string(id) + ";");
          return r.ok();
        }
        auto r = c.Execute("SELECT val FROM bench WHERE id = " + std::to_string(id) + ";");
        return r.ok();
      }));

  // 6. Long-lived Session (1000 sequential pings/queries)
  PrintResult(RunConcurrentBench(
      "LongLivedSession (1000 ops)", 1, 20, 1000, port,
      [](reltran::client::ClientConnection& c, std::size_t, std::size_t i) {
        const std::int64_t id = static_cast<std::int64_t>((i % 1000) + 1);
        auto r = c.Execute("SELECT id FROM bench WHERE id = " + std::to_string(id) + ";");
        return r.ok();
      }));

  const auto metrics = server.Metrics();
  struct rusage ru {};
  (void)::getrusage(RUSAGE_SELF, &ru);
  std::cout << std::string(118, '-') << '\n';
  std::cout << "Server Metrics: completed=" << metrics.completed_requests
            << " failed=" << metrics.failed_requests
            << " bp_hits=" << metrics.buffer_pool_hits
            << " bp_misses=" << metrics.buffer_pool_misses
            << " wal_bytes=" << metrics.wal_bytes
            << " committed_txns=" << metrics.committed_transactions
            << " write_conflicts=" << metrics.write_conflicts << '\n';
#ifdef __APPLE__
  const double rss_mb = static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
#else
  const double rss_mb = static_cast<double>(ru.ru_maxrss) / 1024.0;
#endif
  const double user_s = static_cast<double>(ru.ru_utime.tv_sec) +
                        static_cast<double>(ru.ru_utime.tv_usec) / 1e6;
  const double sys_s = static_cast<double>(ru.ru_stime.tv_sec) +
                       static_cast<double>(ru.ru_stime.tv_usec) / 1e6;
  std::cout << "Process Resources: max_rss=" << std::fixed << std::setprecision(2) << rss_mb
            << " MiB, user_cpu=" << user_s << "s, sys_cpu=" << sys_s << "s\n";

  server.Stop();
  (void)db->Close();
  std::filesystem::remove_all(tmp_dir);
  return 0;
}
