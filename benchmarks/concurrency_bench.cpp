#include "reltran/database.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct BenchSummary {
  double throughput_tps{0.0};
  double median_us{0.0};
  double p95_us{0.0};
  double p99_us{0.0};
  std::uint64_t committed{0};
  std::uint64_t conflicts{0};
};

BenchSummary Summarize(const std::vector<double>& all_lat_us,
                       double wall_sec,
                       std::uint64_t committed,
                       std::uint64_t conflicts) {
  BenchSummary s;
  s.committed = committed;
  s.conflicts = conflicts;
  s.throughput_tps = (wall_sec > 0.0) ? (static_cast<double>(committed) / wall_sec) : 0.0;
  if (!all_lat_us.empty()) {
    std::vector<double> sorted = all_lat_us;
    std::sort(sorted.begin(), sorted.end());
    s.median_us = sorted[sorted.size() / 2];
    s.p95_us = sorted[std::min(sorted.size() - 1, (sorted.size() * 95) / 100)];
    s.p99_us = sorted[std::min(sorted.size() - 1, (sorted.size() * 99) / 100)];
  }
  return s;
}

BenchSummary RunWorkload(reltran::sql::Database& db,
                         int num_threads,
                         int ops_per_thread,
                         int write_pct,
                         int num_rows) {
  std::vector<std::vector<double>> thread_lats(static_cast<std::size_t>(num_threads));
  std::atomic<std::uint64_t> committed{0};
  std::atomic<std::uint64_t> conflicts{0};

  const auto start = Clock::now();
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(num_threads));

  for (int t = 0; t < num_threads; ++t) {
    threads.emplace_back([&, t]() {
      std::mt19937 rng(static_cast<std::uint32_t>(1000 + t));
      std::uniform_int_distribution<int> id_dist(1, num_rows);
      std::uniform_int_distribution<int> pct_dist(0, 99);
      auto sess = db.CreateSession();
      auto& lats = thread_lats[static_cast<std::size_t>(t)];
      lats.reserve(static_cast<std::size_t>(ops_per_thread));

      for (int i = 0; i < ops_per_thread; ++i) {
        const auto t0 = Clock::now();
        bool ok = false;
        if (pct_dist(rng) >= write_pct) {
          const int id = id_dist(rng);
          ok = sess->Execute("SELECT val FROM bench_kv WHERE id = " + std::to_string(id)).ok();
        } else {
          // Disjoint partition for 100% write, random for mixed
          const int id = (write_pct == 100)
                             ? ((t * (num_rows / num_threads)) + (i % (num_rows / num_threads)) + 1)
                             : id_dist(rng);
          ok = sess->Execute("UPDATE bench_kv SET val = val + 1 WHERE id = " + std::to_string(id))
                   .ok();
        }
        const auto t1 = Clock::now();
        lats.push_back(std::chrono::duration<double, std::micro>(t1 - t0).count());
        if (ok) {
          committed.fetch_add(1, std::memory_order_relaxed);
        } else {
          conflicts.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& th : threads) th.join();
  const double wall_sec = std::chrono::duration<double>(Clock::now() - start).count();

  std::vector<double> merged;
  for (const auto& v : thread_lats) {
    merged.insert(merged.end(), v.begin(), v.end());
  }
  return Summarize(merged, wall_sec, committed.load(), conflicts.load());
}

void PrintRow(const char* name, int threads, const BenchSummary& s) {
  std::cout << std::left << std::setw(18) << name << " threads=" << threads
            << " committed=" << std::setw(6) << s.committed << " conflicts=" << std::setw(4)
            << s.conflicts << " tps=" << std::fixed << std::setprecision(1) << std::setw(9)
            << s.throughput_tps << " p50=" << std::setprecision(1) << s.median_us
            << "us p95=" << s.p95_us << "us p99=" << s.p99_us << "us\n";
}

}  // namespace

int main() {
  const std::filesystem::path db_path =
      std::filesystem::temp_directory_path() / "reltran_conc_bench.db";
  std::error_code ec;
  std::filesystem::remove(db_path, ec);

  auto db_res = reltran::sql::Database::Create(db_path, reltran::kDefaultPageSize, 2048);
  if (!db_res.ok()) {
    std::cerr << "Failed to create bench db: " << db_res.error().message() << '\n';
    return 1;
  }
  auto& db = *db_res.value();

  constexpr int kRows = 1000;
  if (!db.Execute("CREATE TABLE bench_kv (id BIGINT PRIMARY KEY, val INT)").ok()) return 1;
  for (int i = 1; i <= kRows; ++i) {
    if (!db.Execute("INSERT INTO bench_kv VALUES (" + std::to_string(i) + ", 0)").ok()) return 1;
  }

  // Warmup
  (void)RunWorkload(db, 1, 100, 0, kRows);

  for (const int threads : {1, 2, 4, 8}) {
    const auto ro = RunWorkload(db, threads, 500, 0, kRows);
    PrintRow("ReadOnly", threads, ro);
  }
  for (const int threads : {1, 2, 4, 8}) {
    const auto wr = RunWorkload(db, threads, 250, 100, kRows);
    PrintRow("DisjointWrite", threads, wr);
  }
  for (const int threads : {1, 2, 4, 8}) {
    const auto mx = RunWorkload(db, threads, 400, 20, kRows);
    PrintRow("Mixed80R/20W", threads, mx);
  }

  const auto gc_start = Clock::now();
  const std::size_t reclaimed =
      db.Versions().ReclaimVersions(db.TxnManager().OldestActiveSnapshot());
  const double gc_us = std::chrono::duration<double, std::micro>(Clock::now() - gc_start).count();
  const auto vstats = db.Versions().GetStats();
  std::cout << "[VersionReclamation] reclaimed=" << reclaimed
            << " remaining_versions=" << vstats.current_versions << " elapsed=" << gc_us << "us\n";

  (void)db.Close();
  std::filesystem::remove(db_path, ec);
  return 0;
}
