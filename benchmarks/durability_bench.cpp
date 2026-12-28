#include "reltran/backup.hpp"
#include "reltran/database.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/recovery_manager.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <string>
#include <thread>
#include <vector>

namespace {

double PercentileMs(std::vector<double> samples, double pct) {
  if (samples.empty()) return 0.0;
  std::sort(samples.begin(), samples.end());
  const std::size_t idx = static_cast<std::size_t>(
      std::min<double>(static_cast<double>(samples.size() - 1),
                       pct * static_cast<double>(samples.size() - 1)));
  return samples[idx];
}

void RunCommitBench(int num_threads, int txns_per_thread) {
  const auto dir = std::filesystem::temp_directory_path() / "reltran_durability_bench";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto db_path = dir / "bench.db";

  auto db_res = reltran::sql::Database::Create(db_path);
  if (!db_res.ok()) {
    std::cerr << "Create failed: " << db_res.error().message() << "\n";
    return;
  }
  auto& db = *db_res.value();
  db.SetAutoCheckpointThreshold(0);
  (void)db.Execute("CREATE TABLE kv (id BIGINT PRIMARY KEY, val INT);");
  for (int t = 0; t < num_threads; ++t) {
    for (int i = 0; i < txns_per_thread; ++i) {
      const std::int64_t key = static_cast<std::int64_t>(t) * 100000 + i;
      (void)db.Execute("INSERT INTO kv VALUES (" + std::to_string(key) + ", 0);");
    }
  }
  (void)db.Checkpoint();
  const std::uint64_t wal_before = db.Engine().Wal()->FileSizeBytes();

  std::vector<std::vector<double>> thread_latencies(static_cast<std::size_t>(num_threads));
  std::vector<std::thread> workers;
  workers.reserve(static_cast<std::size_t>(num_threads));

  const auto wall_start = std::chrono::steady_clock::now();
  for (int t = 0; t < num_threads; ++t) {
    workers.emplace_back([&, t]() {
      auto session = db.CreateSession();
      auto& lats = thread_latencies[static_cast<std::size_t>(t)];
      lats.reserve(static_cast<std::size_t>(txns_per_thread));
      for (int i = 0; i < txns_per_thread; ++i) {
        const std::int64_t key = static_cast<std::int64_t>(t) * 100000 + i;
        const auto t0 = std::chrono::steady_clock::now();
        (void)session->Execute("UPDATE kv SET val = val + 1 WHERE id = " +
                               std::to_string(key) + ";");
        const auto t1 = std::chrono::steady_clock::now();
        lats.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
      }
    });
  }
  for (auto& w : workers) w.join();
  const auto wall_end = std::chrono::steady_clock::now();

  const std::uint64_t wal_after = db.Engine().Wal()->FileSizeBytes();
  const double total_sec = std::chrono::duration<double>(wall_end - wall_start).count();
  const int total_txns = num_threads * txns_per_thread;
  const double tps = static_cast<double>(total_txns) / total_sec;
  const double wal_bytes_per_txn =
      static_cast<double>(wal_after - wal_before) / static_cast<double>(total_txns);

  std::vector<double> all_lats;
  for (const auto& v : thread_latencies) {
    all_lats.insert(all_lats.end(), v.begin(), v.end());
  }

  std::cout << "DurableCommit threads=" << num_threads
            << " txns=" << total_txns
            << " throughput=" << std::fixed << std::setprecision(2) << tps << " txns/s"
            << " p50=" << PercentileMs(all_lats, 0.50) << "ms"
            << " p95=" << PercentileMs(all_lats, 0.95) << "ms"
            << " p99=" << PercentileMs(all_lats, 0.99) << "ms"
            << " wal_bytes/txn=" << std::setprecision(0) << wal_bytes_per_txn << "\n";

  if (num_threads == 1) {
    const auto ck0 = std::chrono::steady_clock::now();
    (void)db.Checkpoint();
    const auto ck1 = std::chrono::steady_clock::now();
    std::cout << "Checkpoint (after " << total_txns << " txns): "
              << std::fixed << std::setprecision(3)
              << std::chrono::duration<double, std::milli>(ck1 - ck0).count() << " ms\n";

    const auto bak_dir = dir / "bak";
    const auto b0 = std::chrono::steady_clock::now();
    (void)db.Backup(bak_dir);
    const auto b1 = std::chrono::steady_clock::now();
    std::cout << "Backup: "
              << std::chrono::duration<double, std::milli>(b1 - b0).count() << " ms\n";

    const auto rest_db = dir / "restored.db";
    const auto r0 = std::chrono::steady_clock::now();
    (void)reltran::sql::Database::Restore(bak_dir, rest_db);
    const auto r1 = std::chrono::steady_clock::now();
    std::cout << "Restore: "
              << std::chrono::duration<double, std::milli>(r1 - r0).count() << " ms\n";
  }

  (void)db.Close();

  if (num_threads == 1) {
    // Measure RecoveryManager::Recover on a 50-txn WAL.
    const auto rec_db = dir / "rec.db";
    {
      auto rdb = reltran::sql::Database::Create(rec_db);
      rdb.value()->SetAutoCheckpointThreshold(0);
      (void)rdb.value()->Execute("CREATE TABLE r (id BIGINT PRIMARY KEY, v INT);");
      for (int i = 0; i < 50; ++i) {
        (void)rdb.value()->Execute("INSERT INTO r VALUES (" + std::to_string(i) + ", " +
                                   std::to_string(i) + ");");
      }
      (void)rdb.value()->Close();
    }
    const auto rec0 = std::chrono::steady_clock::now();
    auto reopened = reltran::sql::Database::Open(rec_db);
    const auto rec1 = std::chrono::steady_clock::now();
    std::cout << "Recovery+Open (50 txns in WAL): "
              << std::chrono::duration<double, std::milli>(rec1 - rec0).count() << " ms\n";
    if (reopened.ok()) (void)reopened.value()->Close();
  }

  std::filesystem::remove_all(dir);
}

}  // namespace

int main() {
  std::cout << "=== RelTran-DB Phase 5 Durability Benchmarks ===\n";
  for (int threads : {1, 2, 4, 8}) {
    RunCommitBench(threads, 25);
  }
  return 0;
}
