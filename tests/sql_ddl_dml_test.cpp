#include "reltran/database.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>

namespace {

using namespace reltran;
using namespace reltran::sql;

std::filesystem::path MakeTempDbPath(const char* stem) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (std::string("reltran_ddl_") + stem + "_" + std::to_string(now) + ".reltran");
}

struct ScopedTempDb {
  std::filesystem::path path;
  ~ScopedTempDb() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

TEST(SqlDdlDmlTest, CreateInsertUpdateDeleteAndPersistAcrossRestart) {
  ScopedTempDb db{MakeTempDbPath("ddldml")};

  {
    auto d = Database::Create(db.path, 1024, 64);
    ASSERT_TRUE(d.ok());
    auto& session = *d.value();

    ASSERT_TRUE(session
                    .Execute("CREATE TABLE users ("
                             "  id BIGINT PRIMARY KEY,"
                             "  age INT NOT NULL,"
                             "  name VARCHAR(256)"
                             ");")
                    .ok());

    // Multi-row INSERT with explicit column list.
    auto ins = session.Execute(
        "INSERT INTO users (id, age, name) VALUES "
        "(1, 25, 'Alice'), "
        "(2, 30, 'Bob'), "
        "(3, 35, NULL);");
    ASSERT_TRUE(ins.ok());
    EXPECT_EQ(ins.value().affected_rows, 3U);

    // Duplicate PRIMARY KEY rejected without leaving partial state.
    EXPECT_EQ(session.Execute("INSERT INTO users VALUES (4, 20, 'D'), (2, 21, 'Dup');")
                  .error()
                  .code(),
              ErrorCode::kAlreadyExists);

    // Verify 4 was NOT left in the table after batch failure.
    auto idx = session.Engine().OpenIndex("__pk_users_id");
    ASSERT_TRUE(idx.ok());
    EXPECT_EQ(idx.value().Get(4).error().code(), ErrorCode::kNotFound);

    // Conditional UPDATE with payload growth (relocation) + index maintenance.
    auto upd = session.Execute("UPDATE users SET name = 'Bob_Updated', age = age + 1 WHERE id = 2;");
    ASSERT_TRUE(upd.ok());
    EXPECT_EQ(upd.value().affected_rows, 1U);

    // Conditional DELETE.
    auto del = session.Execute("DELETE FROM users WHERE name IS NULL;");
    ASSERT_TRUE(del.ok());
    EXPECT_EQ(del.value().affected_rows, 1U);

    ASSERT_TRUE(session.Close().ok());
  }

  // Reopen and verify persistence & index consistency.
  {
    auto d = Database::Open(db.path, 64);
    ASSERT_TRUE(d.ok());
    auto& session = *d.value();

    auto idx = session.Engine().OpenIndex("__pk_users_id");
    ASSERT_TRUE(idx.ok());
    EXPECT_TRUE(idx.value().Get(1).ok());
    EXPECT_TRUE(idx.value().Get(2).ok());
    EXPECT_EQ(idx.value().Get(3).error().code(), ErrorCode::kNotFound);

    // CREATE INDEX on existing rows (age) & DROP INDEX.
    ASSERT_TRUE(session.Execute("CREATE INDEX idx_users_age ON users(age);").ok());
    auto age_idx = session.Engine().OpenIndex("idx_users_age");
    ASSERT_TRUE(age_idx.ok());
    EXPECT_TRUE(age_idx.value().Get(31).ok());
    ASSERT_TRUE(session.Execute("DROP INDEX idx_users_age;").ok());
    ASSERT_TRUE(session.Execute("DROP TABLE users;").ok());
    EXPECT_FALSE(session.Engine().GetCatalog().GetTable("users").ok());
  }
}

}  // namespace
