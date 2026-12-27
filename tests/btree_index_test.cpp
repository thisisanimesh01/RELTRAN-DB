#include "reltran/btree_index.hpp"
#include "reltran/buffer_pool.hpp"

#include "reltran/page_manager.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <numeric>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace reltran;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_bt_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(BTreeIndexTest, InsertLookupRangeScanAndReopenWithSplits) {
  ScopedTempDb db{MakeTempDbPath("splits")};
  PageId root_pid = PageId::Invalid();

  // 512-byte pages => LeafMaxKeys=34, InternalMaxKeys=40. 600 keys forces 3-level tree!
  constexpr int kCount = 600;
  {
    auto dm = DiskManager::Create(db.path, 512);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());
    BufferPoolManager bpm(pm, 64, 2);

    auto bt_res = BTreeIndex::Create(bpm);
    ASSERT_TRUE(bt_res.ok());
    BTreeIndex bt = std::move(bt_res.value());

    std::vector<int> keys(kCount);
    std::iota(keys.begin(), keys.end(), 1);
    std::mt19937 rng(42);
    std::shuffle(keys.begin(), keys.end(), rng);

    for (int k : keys) {
      const RecordId rid{PageId(static_cast<std::uint32_t>(k)),
                         SlotId(static_cast<std::uint16_t>(k % 100))};
      ASSERT_TRUE(bt.Insert(k, rid).ok());
    }
    EXPECT_EQ(bt.Insert(1, RecordId{PageId(1), SlotId(1)}).code(), ErrorCode::kAlreadyExists);
    ASSERT_TRUE(bt.VerifyInvariants().ok());

    root_pid = bt.RootPageId();
    ASSERT_TRUE(pm.SetCatalogRootPage(root_pid).ok());
    ASSERT_TRUE(bpm.FlushAllPages().ok());
  }

  {
    auto dm = DiskManager::Open(db.path);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());
    BufferPoolManager bpm(pm, 64, 2);

    auto bt_res = BTreeIndex::Open(bpm, pm.CatalogRootPage());
    ASSERT_TRUE(bt_res.ok());
    BTreeIndex bt = std::move(bt_res.value());
    ASSERT_TRUE(bt.VerifyInvariants().ok());

    for (int k = 1; k <= kCount; ++k) {
      const auto res = bt.Get(k);
      ASSERT_TRUE(res.ok());
      EXPECT_EQ(res.value().page_id, PageId(static_cast<std::uint32_t>(k)));
      EXPECT_EQ(res.value().slot_id, SlotId(static_cast<std::uint16_t>(k % 100)));
    }
    EXPECT_EQ(bt.Get(99999).error().code(), ErrorCode::kNotFound);

    const auto range = bt.RangeScan(150, 225);
    ASSERT_TRUE(range.ok());
    ASSERT_EQ(range.value().size(), 76U);
    EXPECT_EQ(range.value().front().first, 150);
    EXPECT_EQ(range.value().back().first, 225);
  }
}

TEST(BTreeIndexTest, DeleteRedistributeMergeAndCollapseRoot) {
  ScopedTempDb db{MakeTempDbPath("delete")};

  auto dm = DiskManager::Create(db.path, 512);
  ASSERT_TRUE(dm.ok());
  auto pm_res = PageManager::Initialize(std::move(dm.value()));
  ASSERT_TRUE(pm_res.ok());
  PageManager pm = std::move(pm_res.value());
  BufferPoolManager bpm(pm, 64, 2);

  auto bt_res = BTreeIndex::Create(bpm);
  ASSERT_TRUE(bt_res.ok());
  BTreeIndex bt = std::move(bt_res.value());

  constexpr int kCount = 400;
  for (int k = 1; k <= kCount; ++k) {
    ASSERT_TRUE(bt.Insert(k, RecordId{PageId(static_cast<std::uint32_t>(k)), SlotId(1)}).ok());
  }
  ASSERT_TRUE(bt.VerifyInvariants().ok());

  // Delete 380 keys in shuffled order to exercise borrow, merge, and root collapse.
  std::vector<int> keys(kCount);
  std::iota(keys.begin(), keys.end(), 1);
  std::mt19937 rng(123);
  std::shuffle(keys.begin(), keys.end(), rng);

  for (int i = 0; i < 380; ++i) {
    ASSERT_TRUE(bt.Remove(keys[static_cast<std::size_t>(i)]).ok());
    if (i % 50 == 0) {
      ASSERT_TRUE(bt.VerifyInvariants().ok());
    }
  }
  ASSERT_TRUE(bt.VerifyInvariants().ok());

  // Remaining 20 keys must still be found; deleted keys must return kNotFound.
  for (int i = 0; i < 380; ++i) {
    EXPECT_EQ(bt.Get(keys[static_cast<std::size_t>(i)]).error().code(), ErrorCode::kNotFound);
  }
  for (int i = 380; i < kCount; ++i) {
    EXPECT_TRUE(bt.Get(keys[static_cast<std::size_t>(i)]).ok());
  }

  // Delete remaining 20 keys down to empty tree.
  for (int i = 380; i < kCount; ++i) {
    ASSERT_TRUE(bt.Remove(keys[static_cast<std::size_t>(i)]).ok());
  }
  ASSERT_TRUE(bt.VerifyInvariants().ok());
  EXPECT_EQ(bt.RangeScan(0, 1000).value().size(), 0U);
}

}  // namespace
