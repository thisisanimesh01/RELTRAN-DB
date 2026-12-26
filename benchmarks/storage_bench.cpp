#include "reltran/checksum.hpp"
#include "reltran/disk_manager.hpp"
#include "reltran/page.hpp"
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
  constexpr std::size_t kCrcIterations = 50000;
  std::vector<std::byte> page_buf(reltran::kDefaultPageSize, std::byte{0x5A});

  const auto crc_start = Clock::now();
  std::uint32_t crc_sink = 0;
  for (std::size_t i = 0; i < kCrcIterations; ++i) {
    crc_sink ^= reltran::Crc32c(page_buf);
  }
  const auto crc_end = Clock::now();
  const double crc_sec = ElapsedSeconds(crc_start, crc_end);
  const double crc_mb =
      (static_cast<double>(kCrcIterations) * static_cast<double>(reltran::kDefaultPageSize)) /
      (1024.0 * 1024.0);
  std::cout << std::fixed << std::setprecision(2)
            << "[CRC32C 4KiB] iterations=" << kCrcIterations << " elapsed=" << crc_sec
            << "s throughput=" << (crc_mb / crc_sec) << " MiB/s (sink=" << crc_sink << ")\n";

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
  const auto ser_end = Clock::now();
  const double ser_sec = ElapsedSeconds(ser_start, ser_end);
  std::cout << "[Serialization RoundTrip] iterations=" << kSerIterations
            << " elapsed=" << ser_sec << "s rate="
            << (static_cast<double>(kSerIterations) / ser_sec) << " ops/s (sink=" << ser_sink
            << ")\n";

  const std::filesystem::path db_path =
      std::filesystem::temp_directory_path() / "reltran_p1_m5_bench.reltran";
  std::error_code ec;
  std::filesystem::remove(db_path, ec);

  constexpr std::uint32_t kNumPages = 1000;
  auto dm_res = reltran::DiskManager::Create(db_path, reltran::kDefaultPageSize);
  if (!dm_res.ok()) {
    std::cerr << "DiskManager::Create failed: " << dm_res.error().ToString() << '\n';
    return 1;
  }
  reltran::DiskManager dm = std::move(dm_res.value());

  const auto alloc_start = Clock::now();
  for (std::uint32_t i = 0; i < kNumPages; ++i) {
    if (!dm.AllocatePage().ok()) {
      std::cerr << "AllocatePage failed\n";
      return 1;
    }
  }
  const auto alloc_end = Clock::now();
  std::cout << "[DiskManager Allocate] pages=" << kNumPages
            << " elapsed=" << ElapsedSeconds(alloc_start, alloc_end) << "s\n";

  reltran::Page page(reltran::kDefaultPageSize);
  const auto write_start = Clock::now();
  for (std::uint32_t i = 0; i < kNumPages; ++i) {
    page.Reset(reltran::PageId(i), reltran::PageType::kRaw);
    if (!dm.WritePage(page).ok()) {
      std::cerr << "WritePage failed\n";
      return 1;
    }
  }
  (void)dm.Sync();
  const auto write_end = Clock::now();
  const double write_sec = ElapsedSeconds(write_start, write_end);
  const double disk_mb =
      (static_cast<double>(kNumPages) * static_cast<double>(reltran::kDefaultPageSize)) /
      (1024.0 * 1024.0);
  std::cout << "[DiskManager Write+Sync] pages=" << kNumPages << " elapsed=" << write_sec
            << "s throughput=" << (disk_mb / write_sec) << " MiB/s\n";

  const auto read_start = Clock::now();
  for (std::uint32_t i = 0; i < kNumPages; ++i) {
    if (!dm.ReadPage(reltran::PageId(i), page).ok()) {
      std::cerr << "ReadPage failed\n";
      return 1;
    }
  }
  const auto read_end = Clock::now();
  const double read_sec = ElapsedSeconds(read_start, read_end);
  std::cout << "[DiskManager Read+Verify] pages=" << kNumPages << " elapsed=" << read_sec
            << "s throughput=" << (disk_mb / read_sec) << " MiB/s\n";

  (void)dm.Close();
  std::filesystem::remove(db_path, ec);
  return 0;
}
