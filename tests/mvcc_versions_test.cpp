#include "reltran/database.hpp"
#include "reltran/version_store.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

namespace reltran {
namespace {

class TempDir {
 public:
  explicit TempDir(const std::string& name)
      : path_(std::filesystem::temp_directory_path() / ("reltran_" + name)) {
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }
  ~TempDir() { std::filesystem::remove_all(path_); }
  [[nodiscard]] std::filesystem::path DbPath() const { return path_ / "test.reltran"; }

 private:
  std::filesystem::path path_;
};

TEST(MvccVersionsTest, VersionChainVisibilityReadYourOwnWritesAndAbort) {
  TempDir dir("p4_m2_chains");
  auto eng_res = StorageEngine::Create(dir.DbPath());
  ASSERT_TRUE(eng_res.ok());
  auto& eng = *eng_res.value();

  Schema schema({Column{"id", ColumnType::kInt64, false}, Column{"val", ColumnType::kInt32, true}});
  auto tmeta = eng.CreateTable("items", schema);
  ASSERT_TRUE(tmeta.ok());
  const TableId tid = tmeta.value().id;

  VersionStore vs;
  ASSERT_TRUE(vs.EnsureTableLoaded(tid, "items", eng).ok());

  TransactionManager tm;
  auto t1 = tm.BeginTransaction(true).value();
  auto t2 = tm.BeginTransaction(true).value();

  // t1 inserts a row (uncommitted)
  auto rid_res = vs.StageInsert(tid, t1->id, {Value::Int64(1), Value::Int32(100)});
  ASSERT_TRUE(rid_res.ok());
  const RowId row_id = rid_res.value();

  // Read-your-own-writes for t1; invisible to t2 (no dirty read)
  auto v_t1 = vs.ReadVisible(tid, row_id, t1->id, t1->snapshot_ts);
  ASSERT_TRUE(v_t1.has_value());
  EXPECT_EQ((*v_t1)[1].AsInt32(), 100);
  EXPECT_FALSE(vs.ReadVisible(tid, row_id, t2->id, t2->snapshot_ts).has_value());

  // t1 commits at ts=1
  ASSERT_TRUE(tm.Commit(t1).ok());
  ASSERT_TRUE(vs.CommitTxn(t1->id, t1->commit_ts, eng).ok());

  // t2 (snapshot_ts=0) still does not see row_id; new t3 (snapshot_ts=1) sees it
  EXPECT_FALSE(vs.ReadVisible(tid, row_id, t2->id, t2->snapshot_ts).has_value());
  auto t3 = tm.BeginTransaction(true).value();
  auto v_t3 = vs.ReadVisible(tid, row_id, t3->id, t3->snapshot_ts);
  ASSERT_TRUE(v_t3.has_value());
  EXPECT_EQ((*v_t3)[1].AsInt32(), 100);

  // t3 updates row_id, then aborts -> t4 sees original 100
  ASSERT_TRUE(vs.StageUpdate(tid, row_id, *t3, {Value::Int64(1), Value::Int32(999)}).ok());
  auto v_t3_own = vs.ReadVisible(tid, row_id, t3->id, t3->snapshot_ts);
  ASSERT_TRUE(v_t3_own.has_value());
  EXPECT_EQ((*v_t3_own)[1].AsInt32(), 999);

  vs.AbortTxn(t3->id);
  ASSERT_TRUE(tm.Abort(t3).ok());

  auto t4 = tm.BeginTransaction(true).value();
  auto v_t4 = vs.ReadVisible(tid, row_id, t4->id, t4->snapshot_ts);
  ASSERT_TRUE(v_t4.has_value());
  EXPECT_EQ((*v_t4)[1].AsInt32(), 100);
  ASSERT_TRUE(tm.Commit(t4).ok());
  ASSERT_TRUE(tm.Commit(t2).ok());
}

TEST(MvccVersionsTest, StableRowIdAcrossRelocationTombstoneAndReopen) {
  TempDir dir("p4_m2_relocate");
  auto eng_res = StorageEngine::Create(dir.DbPath());
  ASSERT_TRUE(eng_res.ok());
  auto& eng = *eng_res.value();

  Schema schema({Column{"id", ColumnType::kInt64, false}, Column{"name", ColumnType::kVarchar, true}});
  auto tmeta = eng.CreateTable("docs", schema);
  ASSERT_TRUE(tmeta.ok());
  const TableId tid = tmeta.value().id;

  VersionStore vs;
  ASSERT_TRUE(vs.EnsureTableLoaded(tid, "docs", eng).ok());
  TransactionManager tm;

  auto t1 = tm.BeginTransaction(false).value();
  auto r1 = vs.StageInsert(tid, t1->id, {Value::Int64(1), Value::Varchar("short")}).value();
  ASSERT_TRUE(tm.Commit(t1).ok());
  ASSERT_TRUE(vs.CommitTxn(t1->id, t1->commit_ts, eng).ok());

  // Update with a much larger string (triggers slotted-page relocation if needed) while keeping RowId
  auto t2 = tm.BeginTransaction(false).value();
  std::string big(400, 'x');
  ASSERT_TRUE(vs.StageUpdate(tid, r1, *t2, {Value::Int64(1), Value::Varchar(big)}).ok());
  ASSERT_TRUE(tm.Commit(t2).ok());
  ASSERT_TRUE(vs.CommitTxn(t2->id, t2->commit_ts, eng).ok());

  // Verify old version retained for snapshot_ts = t1->commit_ts
  auto old_v = vs.ReadVisible(tid, r1, TxnId(999), t1->commit_ts);
  ASSERT_TRUE(old_v.has_value());
  EXPECT_EQ((*old_v)[1].AsVarchar(), "short");

  // Delete creates tombstone; older snapshot still sees row
  auto t3 = tm.BeginTransaction(false).value();
  ASSERT_TRUE(vs.StageDelete(tid, r1, *t3).ok());
  ASSERT_TRUE(tm.Commit(t3).ok());
  ASSERT_TRUE(vs.CommitTxn(t3->id, t3->commit_ts, eng).ok());

  EXPECT_FALSE(vs.ReadVisible(tid, r1, TxnId(999), t3->commit_ts).has_value());
  EXPECT_TRUE(vs.ReadVisible(tid, r1, TxnId(999), t2->commit_ts).has_value());

  // Reopen StorageEngine and reload VersionStore
  ASSERT_TRUE(eng.Flush().ok());
  ASSERT_TRUE(eng.Close().ok());

  auto eng2_res = StorageEngine::Open(dir.DbPath());
  ASSERT_TRUE(eng2_res.ok());
  VersionStore vs2;
  auto tmeta2 = eng2_res.value()->GetCatalog().GetTable("docs");
  ASSERT_TRUE(tmeta2.ok());
  ASSERT_TRUE(vs2.EnsureTableLoaded(tmeta2.value().id, "docs", *eng2_res.value()).ok());
  EXPECT_TRUE(vs2.ScanVisible(tmeta2.value().id, TxnId(1), 0).empty());
}

}  // namespace
}  // namespace reltran
