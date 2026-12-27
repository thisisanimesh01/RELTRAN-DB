#include "reltran/page_manager.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>

namespace {

using namespace reltran;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_pm_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(PageManagerTest, AllocatesDeallocatesAndReusesPagesAcrossReopen) {
  ScopedTempDb db{MakeTempDbPath("reuse")};

  PageId p1, p2, p3;
  {
    auto dm = DiskManager::Create(db.path, kDefaultPageSize);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    p1 = pm.AllocatePage(PageType::kHeap, 4000).value();
    p2 = pm.AllocatePage(PageType::kHeap, 1200).value();
    p3 = pm.AllocatePage(PageType::kBTreeLeaf, 3500).value();
    EXPECT_EQ(p1, PageId(1));
    EXPECT_EQ(p2, PageId(2));
    EXPECT_EQ(p3, PageId(3));
    EXPECT_EQ(pm.TotalPages(), 4U);

    // Deallocate p2 and p1; LIFO free list should reuse p1 then p2.
    ASSERT_TRUE(pm.DeallocatePage(p2).ok());
    ASSERT_TRUE(pm.DeallocatePage(p1).ok());
    EXPECT_EQ(pm.FreePageCount(), 2U);

    // Double free is rejected.
    EXPECT_EQ(pm.DeallocatePage(p1).code(), ErrorCode::kInvalidArgument);
    // Reserved PageId(0) cannot be freed.
    EXPECT_EQ(pm.DeallocatePage(PageId(0)).code(), ErrorCode::kOutOfRange);

    ASSERT_TRUE(pm.Sync().ok());
    ASSERT_TRUE(pm.Close().ok());
  }

  // Reopen and verify freed pages are reused without growing total page count.
  {
    auto dm = DiskManager::Open(db.path);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    EXPECT_EQ(pm.FreePageCount(), 2U);
    EXPECT_EQ(pm.TotalPages(), 4U);

    const auto reused1 = pm.AllocatePage(PageType::kHeap, 2000);
    ASSERT_TRUE(reused1.ok());
    EXPECT_EQ(reused1.value(), p1);

    const auto reused2 = pm.AllocatePage(PageType::kHeap, 500);
    ASSERT_TRUE(reused2.ok());
    EXPECT_EQ(reused2.value(), p2);

    EXPECT_EQ(pm.FreePageCount(), 0U);
    EXPECT_EQ(pm.TotalPages(), 4U);
  }
}

TEST(PageManagerTest, PersistsFreeSpaceMapAndCatalogRoot) {
  ScopedTempDb db{MakeTempDbPath("fsm")};

  {
    auto dm = DiskManager::Create(db.path, kDefaultPageSize);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    const auto p1 = pm.AllocatePage(PageType::kHeap, 100).value();
    const auto p2 = pm.AllocatePage(PageType::kHeap, 2500).value();
    ASSERT_TRUE(pm.UpdateFreeSpace(p1, 50).ok());
    ASSERT_TRUE(pm.SetCatalogRootPage(p2).ok());
    ASSERT_TRUE(pm.Sync().ok());
  }

  {
    auto dm = DiskManager::Open(db.path);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    EXPECT_EQ(pm.CatalogRootPage(), PageId(2));
    EXPECT_EQ(pm.GetFreeSpace(PageId(1)).value(), 50U);
    EXPECT_EQ(pm.GetFreeSpace(PageId(2)).value(), 2500U);

    const auto found = pm.FindPageWithSpace(1000);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found.value(), PageId(2));
    EXPECT_FALSE(pm.FindPageWithSpace(3000).has_value());
  }
}

}  // namespace
