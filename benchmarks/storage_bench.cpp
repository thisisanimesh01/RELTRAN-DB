#include "reltran/btree_index.hpp"
#include "reltran/buffer_pool.hpp"
#include "reltran/checksum.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/heap_table.hpp"
#include "reltran/page.hpp"
#include "reltran/page_manager.hpp"
#include "reltran/serialization.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

double ElapsedSeconds(Clock::time_point start, Clock::time_point end) {
  return std::chrono::duration<double>(end - start).count();
}

}  // namespace

int main() {
  // 1. CRC32C 4 KiB throughput
  constexpr std::size_t kCrcIterations = 50000;
  std::vector<std::byte> page_buf(reltran::kDefaultPageSize, std::byte{0x5A});
  const auto crc_start = Clock::now();
  std::uint32_t crc_sink = 0;
  for (std::size_t i = 0; i < kCrcIterations; ++i) {
    crc_sink ^= reltran::Crc32c(page_buf);
  }
  const double crc_sec = ElapsedSeconds(crc_start, Clock::now());
  const double crc_mb =
      (static_cast<double>(kCrcIterations) * static_cast<double>(reltran::kDefaultPageSize)) /
      (1024.0 * 1024.0);
  std::cout << std::fixed << std::setprecision(2)
            << "[CRC32C 4KiB] iterations=" << kCrcIterations << " elapsed=" << crc_sec
            << "s throughput=" << (crc_mb / crc_sec) << " MiB/s (sink=" << crc_sink << ")\n";

  // 2. Serialization round-trip
  constexpr std::size_t kSerIterations = 200000;
  const auto ser_start = Clock::now();
  std::uint64_t ser_sink = 0;
  std::vector<std::byte> ser_buf(64);
  for (std::size_t i = 0; i < kSerIterations; ++i) {
    reltran::SpanWriter writer(ser_buf);
    (void)writer.WriteU64(static_cast<std::uint64_t>(i));
    (void)writer.WriteU32(static_cast<std::uint32_t>(i));
    (void)writer.WriteString("reltran_benchmark_row");

    reltran::BinaryReader reader(ser_buf);
    ser_sink += reader.ReadU64().value();
    ser_sink += reader.ReadU32().value();
    ser_sink += reader.ReadString().value().size();
  }
  const double ser_sec = ElapsedSeconds(ser_start, Clock::now());
  std::cout << "[Serialization RoundTrip] iterations=" << kSerIterations
            << " elapsed=" << ser_sec << "s rate="
            << (static_cast<double>(kSerIterations) / ser_sec) << " ops/s (sink=" << ser_sink
            << ")\n";

  // 3. DiskManager + PageManager + HeapTable + BTreeIndex + BufferPoolManager
  const std::filesystem::path db_path =
      std::filesystem::temp_directory_path() / "reltran_p2_m6_bench.reltran";
  std::error_code ec;
  std::filesystem::remove(db_path, ec);

  auto dm_res = reltran::DiskManager::Create(db_path, reltran::kDefaultPageSize);
  if (!dm_res.ok()) return 1;
  auto pm_res = reltran::PageManager::Initialize(std::move(dm_res.value()));
  if (!pm_res.ok()) return 1;
  reltran::PageManager pm = std::move(pm_res.value());
  reltran::BufferPoolManager bpm(pm, 64, 2);

  // HeapTable insert + scan
  constexpr int kHeapRows = 2000;
  auto table_res = reltran::HeapTable::Create(bpm);
  if (!table_res.ok()) return 1;
  reltran::HeapTable table = std::move(table_res.value());

  const std::vector<std::byte> row_bytes(64, std::byte{0x33});
  const auto heap_ins_start = Clock::now();
  for (int i = 0; i < kHeapRows; ++i) {
    if (!table.Insert(row_bytes).ok()) return 1;
  }
  const double heap_ins_sec = ElapsedSeconds(heap_ins_start, Clock::now());
  std::cout << "[HeapTable Insert] rows=" << kHeapRows << " elapsed=" << heap_ins_sec
            << "s rate=" << (static_cast<double>(kHeapRows) / heap_ins_sec) << " rows/s\n";

  const auto heap_scan_start = Clock::now();
  std::size_t scanned = 0;
  (void)table.Scan([&](reltran::RecordId, std::span<const std::byte>) {
    ++scanned;
    return true;
  });
  const double heap_scan_sec = ElapsedSeconds(heap_scan_start, Clock::now());
  std::cout << "[HeapTable Scan] rows=" << scanned << " elapsed=" << heap_scan_sec
            << "s rate=" << (static_cast<double>(scanned) / heap_scan_sec) << " rows/s\n";

  // BTreeIndex insert + lookup
  constexpr int kBTreeKeys = 2000;
  auto bt_res = reltran::BTreeIndex::Create(bpm);
  if (!bt_res.ok()) return 1;
  reltran::BTreeIndex bt = std::move(bt_res.value());

  const auto bt_ins_start = Clock::now();
  for (int i = 1; i <= kBTreeKeys; ++i) {
    if (!bt.Insert(i, reltran::RecordId{reltran::PageId(1), reltran::SlotId(1)}).ok()) return 1;
  }
  const double bt_ins_sec = ElapsedSeconds(bt_ins_start, Clock::now());
  std::cout << "[BTreeIndex Insert] keys=" << kBTreeKeys << " elapsed=" << bt_ins_sec
            << "s rate=" << (static_cast<double>(kBTreeKeys) / bt_ins_sec) << " ops/s\n";

  const auto bt_get_start = Clock::now();
  std::size_t hits = 0;
  for (int i = 1; i <= kBTreeKeys; ++i) {
    if (bt.Get(i).ok()) ++hits;
  }
  const double bt_get_sec = ElapsedSeconds(bt_get_start, Clock::now());
  std::cout << "[BTreeIndex Get] keys=" << hits << " elapsed=" << bt_get_sec
            << "s rate=" << (static_cast<double>(hits) / bt_get_sec) << " ops/s\n";

  // BufferPoolManager hot cache hit
  const reltran::PageId hot_pid = bt.RootPageId();
  constexpr int kBpmHits = 100000;
  const auto bpm_start = Clock::now();
  for (int i = 0; i < kBpmHits; ++i) {
    auto g = bpm.FetchPage(hot_pid);
    if (!g.ok()) return 1;
  }
  const double bpm_sec = ElapsedSeconds(bpm_start, Clock::now());
  std::cout << "[BufferPool HotHit] fetches=" << kBpmHits << " elapsed=" << bpm_sec
            << "s rate=" << (static_cast<double>(kBpmHits) / bpm_sec) << " fetches/s\n";

  (void)pm.Close();
  std::filesystem::remove(db_path, ec);
  return 0;
}
