#include "reltran/buffer_pool.hpp"

#include "reltran/lru_k_replacer.hpp"
#include "reltran/serialization.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace reltran;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_bpm_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(LruKReplacerTest, ScanResistantEvictionOrder) {
  LruKReplacer replacer(4, 2);

  // Frame 0 and 1 are hot (2 accesses each); frame 2 and 3 are scan pages (1 access each).
  replacer.RecordAccess(0);
  replacer.RecordAccess(0);
  replacer.RecordAccess(1);
  replacer.RecordAccess(1);
  replacer.RecordAccess(2);
  replacer.RecordAccess(3);

  replacer.SetEvictable(0, true);
  replacer.SetEvictable(1, true);
  replacer.SetEvictable(2, true);
  replacer.SetEvictable(3, true);
  EXPECT_EQ(replacer.EvictableCount(), 4U);

  // Frames with < K accesses (+inf backward K-distance) must be evicted first in FIFO order.
  EXPECT_EQ(replacer.Evict(), 2U);
  EXPECT_EQ(replacer.Evict(), 3U);

  // Then frames with K accesses by oldest K-th access timestamp (0 before 1).
  EXPECT_EQ(replacer.Evict(), 0U);
  EXPECT_EQ(replacer.Evict(), 1U);
  EXPECT_EQ(replacer.Evict(), std::nullopt);
}

TEST(BufferPoolTest, PinEvictFlushAndPersist) {
  ScopedTempDb db{MakeTempDbPath("evict")};

  PageId p1, p2, p3;
  {
    auto dm = DiskManager::Create(db.path, kDefaultPageSize);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    BufferPoolManager bpm(pm, 2, 2);  // Small 2-frame pool to force eviction.
    {
      auto g1 = bpm.NewPage(PageType::kRaw);
      auto g2 = bpm.NewPage(PageType::kRaw);
      ASSERT_TRUE(g1.ok() && g2.ok());
      p1 = g1.value().Id();
      p2 = g2.value().Id();

      SpanWriter w1(g1.value().GetPage().Payload());
      ASSERT_TRUE(w1.WriteString("FrameOne").ok());
      g1.value().MarkDirty();

      SpanWriter w2(g2.value().GetPage().Payload());
      ASSERT_TRUE(w2.WriteString("FrameTwo").ok());
      g2.value().MarkDirty();

      // Pool is full and both pages are pinned -> NewPage must fail.
      EXPECT_EQ(bpm.NewPage(PageType::kRaw).error().code(), ErrorCode::kResourceExhausted);
    }  // g1 and g2 unpinned on scope exit.

    // Creating p3 evicts one dirty frame and flushes it to disk.
    auto g3 = bpm.NewPage(PageType::kRaw);
    ASSERT_TRUE(g3.ok());
    p3 = g3.value().Id();
    SpanWriter w3(g3.value().GetPage().Payload());
    ASSERT_TRUE(w3.WriteString("FrameThree").ok());
    g3.value().MarkDirty();
    g3.value().Drop();

    ASSERT_TRUE(bpm.FlushAllPages().ok());
  }

  // Reopen and verify all 3 pages persisted.
  {
    auto dm = DiskManager::Open(db.path);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    BufferPoolManager bpm(pm, 4, 2);
    auto g1 = bpm.FetchPage(p1);
    auto g2 = bpm.FetchPage(p2);
    auto g3 = bpm.FetchPage(p3);
    ASSERT_TRUE(g1.ok() && g2.ok() && g3.ok());

    EXPECT_EQ(BinaryReader(g1.value().GetPage().Payload()).ReadString().value(), "FrameOne");
    EXPECT_EQ(BinaryReader(g2.value().GetPage().Payload()).ReadString().value(), "FrameTwo");
    EXPECT_EQ(BinaryReader(g3.value().GetPage().Payload()).ReadString().value(), "FrameThree");
  }
}

TEST(BufferPoolTest, ConcurrentFetchAndUnpin) {
  ScopedTempDb db{MakeTempDbPath("concurrent")};

  auto dm = DiskManager::Create(db.path, kDefaultPageSize);
  ASSERT_TRUE(dm.ok());
  auto pm_res = PageManager::Initialize(std::move(dm.value()));
  ASSERT_TRUE(pm_res.ok());
  PageManager pm = std::move(pm_res.value());

  std::vector<PageId> pids;
  for (int i = 0; i < 12; ++i) {
    pids.push_back(pm.AllocatePage(PageType::kRaw).value());
  }

  BufferPoolManager bpm(pm, 6, 2);
  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t]() {
      for (int iter = 0; iter < 50; ++iter) {
        const PageId pid = pids[static_cast<std::size_t>((t * 7 + iter) % 12)];
        auto guard = bpm.FetchPage(pid);
        ASSERT_TRUE(guard.ok());
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
}

}  // namespace
