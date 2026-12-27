#include "reltran/btree_index.hpp"
#include "reltran/buffer_pool.hpp"
#include "reltran/catalog.hpp"
#include "reltran/file_io.hpp"
#include "reltran/heap_table.hpp"
#include "reltran/page_manager.hpp"
#include "reltran/schema.hpp"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace reltran;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_int_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(StorageIntegrationTest, EndToEndCatalogHeapAndBTreeAcrossReopen) {
  ScopedTempDb db{MakeTempDbPath("e2e")};

  Schema schema({
      Column{"id", ColumnType::kInt64, false, 0},
      Column{"score", ColumnType::kFloat64, false, 0},
      Column{"bio", ColumnType::kVarchar, true, 512},
  });

  std::map<std::int64_t, std::string> expected_bios;
  {
    auto dm = DiskManager::Create(db.path, 1024);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    auto cat_res = Catalog::Initialize(pm);
    ASSERT_TRUE(cat_res.ok());
    Catalog cat = std::move(cat_res.value());

    ASSERT_TRUE(cat.CreateTable("profiles", schema).ok());
    auto bt_res = BTreeIndex::Create(pm);
    ASSERT_TRUE(bt_res.ok());
    BTreeIndex bt = std::move(bt_res.value());

    auto imeta = cat.CreateIndex("idx_profiles_id", "profiles", "id", bt.RootPageId());
    ASSERT_TRUE(imeta.ok());

    auto table_res = cat.OpenTable("profiles");
    ASSERT_TRUE(table_res.ok());
    HeapTable table = std::move(table_res.value());

    for (std::int64_t id = 1; id <= 150; ++id) {
      std::string bio = "bio_" + std::to_string(id);
      auto tup = schema.EncodeTuple(std::vector<Value>{
          Value::Int64(id), Value::Float64(static_cast<double>(id) * 1.5), Value::Varchar(bio)});
      ASSERT_TRUE(tup.ok());
      auto rid = table.Insert(tup.value());
      ASSERT_TRUE(rid.ok());
      ASSERT_TRUE(bt.Insert(id, rid.value()).ok());
      expected_bios[id] = bio;
    }

    // Update 30 rows with larger payloads (may relocate) and update B+ tree RecordId.
    for (std::int64_t id = 10; id < 40; ++id) {
      auto old_rid = bt.Get(id);
      ASSERT_TRUE(old_rid.ok());
      std::string new_bio = "updated_" + std::to_string(id) + "_" + std::string(150, 'X');
      auto tup = schema.EncodeTuple(std::vector<Value>{
          Value::Int64(id), Value::Float64(99.9), Value::Varchar(new_bio)});
      ASSERT_TRUE(tup.ok());
      auto new_rid = table.Update(old_rid.value(), tup.value());
      ASSERT_TRUE(new_rid.ok());
      if (new_rid.value() != old_rid.value()) {
        ASSERT_TRUE(bt.Remove(id).ok());
        ASSERT_TRUE(bt.Insert(id, new_rid.value()).ok());
      }
      expected_bios[id] = new_bio;
    }

    // Delete 30 rows from both HeapTable and B+ tree.
    for (std::int64_t id = 100; id < 130; ++id) {
      auto rid = bt.Get(id);
      ASSERT_TRUE(rid.ok());
      ASSERT_TRUE(table.Delete(rid.value()).ok());
      ASSERT_TRUE(bt.Remove(id).ok());
      expected_bios.erase(id);
    }

    ASSERT_TRUE(cat.UpdateIndexRoot(imeta.value().id, bt.RootPageId()).ok());
    ASSERT_TRUE(bt.VerifyInvariants().ok());
    ASSERT_TRUE(pm.Sync().ok());
  }

  // Reopen and verify all 120 surviving rows via B+ tree -> HeapTable lookup.
  {
    auto dm = DiskManager::Open(db.path);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());

    auto cat_res = Catalog::Initialize(pm);
    ASSERT_TRUE(cat_res.ok());
    Catalog cat = std::move(cat_res.value());

    auto imeta = cat.GetIndex("idx_profiles_id");
    ASSERT_TRUE(imeta.ok());
    auto bt_res = BTreeIndex::Open(pm, imeta.value().root_page_id);
    ASSERT_TRUE(bt_res.ok());
    BTreeIndex bt = std::move(bt_res.value());
    ASSERT_TRUE(bt.VerifyInvariants().ok());

    auto table_res = cat.OpenTable("profiles");
    ASSERT_TRUE(table_res.ok());
    HeapTable table = std::move(table_res.value());

    for (const auto& [id, bio] : expected_bios) {
      auto rid = bt.Get(id);
      ASSERT_TRUE(rid.ok());
      auto raw = table.Get(rid.value());
      ASSERT_TRUE(raw.ok());
      auto row = schema.DecodeTuple(raw.value());
      ASSERT_TRUE(row.ok());
      EXPECT_EQ(row.value()[0].AsInt64(), id);
      EXPECT_EQ(row.value()[2].AsVarchar(), bio);
    }
    EXPECT_EQ(bt.Get(105).error().code(), ErrorCode::kNotFound);
  }
}

TEST(StorageIntegrationTest, RandomizedBTreeOracleStressTest) {
  ScopedTempDb db{MakeTempDbPath("oracle")};
  auto dm = DiskManager::Create(db.path, 512);
  ASSERT_TRUE(dm.ok());
  auto pm_res = PageManager::Initialize(std::move(dm.value()));
  ASSERT_TRUE(pm_res.ok());
  PageManager pm = std::move(pm_res.value());

  auto bt_res = BTreeIndex::Create(pm);
  ASSERT_TRUE(bt_res.ok());
  BTreeIndex bt = std::move(bt_res.value());

  std::map<std::int64_t, RecordId> oracle;
  std::mt19937_64 rng(20261227ULL);
  std::uniform_int_distribution<std::int64_t> key_dist(1, 250);
  std::uniform_int_distribution<int> op_dist(0, 99);

  for (int step = 0; step < 500; ++step) {
    const std::int64_t k = key_dist(rng);
    const int op = op_dist(rng);
    if (op < 55) {
      const RecordId rid{PageId(static_cast<std::uint32_t>(k)),
                         SlotId(static_cast<std::uint16_t>(step % 50 + 1))};
      const Status s = bt.Insert(k, rid);
      if (oracle.contains(k)) {
        EXPECT_EQ(s.code(), ErrorCode::kAlreadyExists);
      } else {
        ASSERT_TRUE(s.ok());
        oracle[k] = rid;
      }
    } else if (op < 85) {
      const Status s = bt.Remove(k);
      if (oracle.contains(k)) {
        ASSERT_TRUE(s.ok());
        oracle.erase(k);
      } else {
        EXPECT_EQ(s.code(), ErrorCode::kNotFound);
      }
    } else {
      const auto res = bt.Get(k);
      if (oracle.contains(k)) {
        ASSERT_TRUE(res.ok());
        EXPECT_EQ(res.value(), oracle[k]);
      } else {
        EXPECT_EQ(res.error().code(), ErrorCode::kNotFound);
      }
    }

    if (step % 100 == 0) {
      ASSERT_TRUE(bt.VerifyInvariants().ok());
    }
  }
  ASSERT_TRUE(bt.VerifyInvariants().ok());
}

TEST(StorageIntegrationTest, BufferPoolDetectsCorruptedPageOnDisk) {
  ScopedTempDb db{MakeTempDbPath("bpm_corrupt")};
  PageId pid = PageId::Invalid();
  {
    auto dm = DiskManager::Create(db.path, kDefaultPageSize);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());
    BufferPoolManager bpm(pm, 2, 2);
    auto g = bpm.NewPage(PageType::kRaw);
    ASSERT_TRUE(g.ok());
    pid = g.value().Id();
    g.value().MarkDirty();
    g.value().Drop();
    ASSERT_TRUE(bpm.FlushAllPages().ok());
  }

  // Flip a byte inside pid on disk.
  {
    auto fh = FileHandle::Open(db.path, false);
    ASSERT_TRUE(fh.ok());
    const std::uint64_t off =
        static_cast<std::uint64_t>(1 + pid.value()) * kDefaultPageSize + 64;
    std::array<std::byte, 1> b{};
    ASSERT_TRUE(fh.value().ReadExact(FileOffset(off), b).ok());
    b[0] ^= std::byte{0x55};
    ASSERT_TRUE(fh.value().WriteExact(FileOffset(off), b).ok());
    ASSERT_TRUE(fh.value().Sync().ok());
  }

  {
    auto dm = DiskManager::Open(db.path);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());
    BufferPoolManager bpm(pm, 2, 2);
    EXPECT_EQ(bpm.FetchPage(pid).error().code(), ErrorCode::kChecksumMismatch);
  }
}

}  // namespace
