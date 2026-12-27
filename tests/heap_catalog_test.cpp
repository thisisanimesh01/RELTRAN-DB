#include "reltran/buffer_pool.hpp"
#include "reltran/catalog.hpp"

#include "reltran/heap_table.hpp"
#include "reltran/page_manager.hpp"
#include "reltran/schema.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace {

using namespace reltran;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_cat_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(SchemaTest, EncodesAndDecodesTuplesWithNulls) {
  Schema schema({
      Column{"id", ColumnType::kInt64, false, 0},
      Column{"active", ColumnType::kBoolean, false, 0},
      Column{"score", ColumnType::kFloat64, true, 0},
      Column{"name", ColumnType::kVarchar, true, 64},
  });
  ASSERT_TRUE(schema.Validate().ok());

  const std::vector<Value> row = {
      Value::Int64(1001),
      Value::Bool(true),
      Value::Null(),
      Value::Varchar("Animesh"),
  };
  const auto encoded = schema.EncodeTuple(row);
  ASSERT_TRUE(encoded.ok());

  const auto decoded = schema.DecodeTuple(encoded.value());
  ASSERT_TRUE(decoded.ok());
  EXPECT_EQ(decoded.value(), row);

  // Null in non-nullable column rejected.
  const std::vector<Value> bad_row = {
      Value::Null(),
      Value::Bool(false),
      Value::Float64(1.5),
      Value::Varchar("x"),
  };
  EXPECT_EQ(schema.EncodeTuple(bad_row).error().code(), ErrorCode::kInvalidArgument);
}

TEST(HeapAndCatalogTest, PersistsTablesSchemasRowsAndIndexesAcrossReopen) {
  ScopedTempDb db{MakeTempDbPath("persist")};

  Schema users_schema({
      Column{"id", ColumnType::kInt64, false, 0},
      Column{"username", ColumnType::kVarchar, false, 256},
  });

  std::vector<RecordId> rids;
  {
    auto dm = DiskManager::Create(db.path, 512);  // Small pages to force multi-page heap.
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());
    BufferPoolManager bpm(pm, 32, 2);

    auto cat_res = Catalog::Initialize(bpm);
    ASSERT_TRUE(cat_res.ok());
    Catalog cat = std::move(cat_res.value());

    const auto tmeta = cat.CreateTable("users", users_schema);
    ASSERT_TRUE(tmeta.ok());
    EXPECT_EQ(tmeta.value().id, TableId(1));

    // Duplicate table rejected.
    EXPECT_EQ(cat.CreateTable("users", users_schema).error().code(), ErrorCode::kAlreadyExists);

    const auto imeta = cat.CreateIndex("idx_users_id", "users", "id", PageId(99));
    ASSERT_TRUE(imeta.ok());

    auto table_res = cat.OpenTable("users");
    ASSERT_TRUE(table_res.ok());
    HeapTable table = std::move(table_res.value());

    for (int i = 0; i < 40; ++i) {
      const auto tup = users_schema.EncodeTuple(std::vector<Value>{
          Value::Int64(i), Value::Varchar("user_" + std::to_string(i) + "_payload")});
      ASSERT_TRUE(tup.ok());
      const auto rid = table.Insert(tup.value());
      ASSERT_TRUE(rid.ok());
      rids.push_back(rid.value());
    }
    EXPECT_GT(table.PageIds().size(), 1U);

    // Update row 5 with a much larger string (triggers relocation if needed) and delete row 10.
    const auto big_tup = users_schema.EncodeTuple(
        std::vector<Value>{Value::Int64(5), Value::Varchar(std::string(220, 'Z'))});
    ASSERT_TRUE(big_tup.ok());
    const auto updated_rid = table.Update(rids[5], big_tup.value());
    ASSERT_TRUE(updated_rid.ok());
    rids[5] = updated_rid.value();

    ASSERT_TRUE(table.Delete(rids[10]).ok());
    ASSERT_TRUE(bpm.FlushAllPages().ok());
  }

  // Reopen DB and verify catalog, schema, and all 39 remaining rows.
  {
    auto dm = DiskManager::Open(db.path);
    ASSERT_TRUE(dm.ok());
    auto pm_res = PageManager::Initialize(std::move(dm.value()));
    ASSERT_TRUE(pm_res.ok());
    PageManager pm = std::move(pm_res.value());
    BufferPoolManager bpm(pm, 32, 2);

    auto cat_res = Catalog::Initialize(bpm);
    ASSERT_TRUE(cat_res.ok());
    Catalog cat = std::move(cat_res.value());

    const auto tmeta = cat.GetTable("users");
    ASSERT_TRUE(tmeta.ok());
    EXPECT_EQ(tmeta.value().schema, users_schema);

    const auto imeta = cat.GetIndex("idx_users_id");
    ASSERT_TRUE(imeta.ok());
    EXPECT_EQ(imeta.value().root_page_id, PageId(99));

    auto table_res = cat.OpenTable("users");
    ASSERT_TRUE(table_res.ok());
    HeapTable table = std::move(table_res.value());

    std::size_t count = 0;
    ASSERT_TRUE(table
                    .Scan([&](RecordId, std::span<const std::byte> bytes) {
                      const auto row = users_schema.DecodeTuple(bytes);
                      EXPECT_TRUE(row.ok());
                      ++count;
                      return true;
                    })
                    .ok());
    EXPECT_EQ(count, 39U);

    const auto row5 = table.Get(rids[5]);
    ASSERT_TRUE(row5.ok());
    const auto decoded5 = users_schema.DecodeTuple(row5.value());
    ASSERT_TRUE(decoded5.ok());
    EXPECT_EQ(decoded5.value()[1].AsVarchar(), std::string(220, 'Z'));

    // Drop table reclaims pages.
    ASSERT_TRUE(cat.DropTable("users").ok());
    EXPECT_EQ(cat.GetTable("users").error().code(), ErrorCode::kNotFound);
  }
}

}  // namespace
