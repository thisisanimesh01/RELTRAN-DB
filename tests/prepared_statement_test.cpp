#include "reltran/auth.hpp"
#include "reltran/client_sdk.hpp"
#include "reltran/database.hpp"
#include "reltran/db_server.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <vector>

namespace reltran::client {
namespace {

class PreparedStatementTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_prepared_stmt_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    db_path_ = dir_ / "prep.db";
    users_path_ = dir_ / "prep.users";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
  std::filesystem::path db_path_;
  std::filesystem::path users_path_;
};

TEST_F(PreparedStatementTest, EndToEndPreparedCrudTypesNullsInjectionSafetyAndRbac) {
  auth::AuthConfig acfg;
  acfg.pbkdf2_iterations = 10000U;
  auto auth_mgr = std::make_shared<auth::AuthManager>(users_path_, acfg);
  ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminPass!1").ok());
  ASSERT_TRUE(auth_mgr->CreateUser(auth::UserRole::kAdmin, "ro", "ReaderPass!1", auth::UserRole::kReadOnly).ok());

  auto db_res = sql::Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db(std::move(db_res.value()));

  net::ServerConfig scfg;
  scfg.bind_address = "127.0.0.1";
  scfg.port = 0;
  net::DatabaseServer srv(db, scfg, auth_mgr);
  ASSERT_TRUE(srv.Start().ok());

  auto admin_conn = ClientConnection::Connect(
      ClientConfig{"127.0.0.1", srv.BoundPort(), "admin", "AdminPass!1"});
  ASSERT_TRUE(admin_conn.ok());
  auto& conn = admin_conn.value();

  ASSERT_TRUE(
      conn.Execute("CREATE TABLE users (id BIGINT PRIMARY KEY, name VARCHAR(64), score DOUBLE, active BOOLEAN);")
          .ok());

  // Prepared INSERT with injection-like string, NULL, bool, double, int64.
  auto ins = ClientPreparedStatement::Prepare(
      conn, "INSERT INTO users VALUES (?, ?, ?, ?);");
  ASSERT_TRUE(ins.ok()) << ins.error().message();
  EXPECT_EQ(ins.value().ParamCount(), 4U);

  const std::vector<Value> row1 = {
      Value::Int64(1),
      Value::Varchar("Alice'; DROP TABLE users; --"),
      Value::Float64(98.5),
      Value::Bool(true),
  };
  ASSERT_TRUE(ins.value().Execute(row1).ok());

  const std::vector<Value> row2 = {
      Value::Int64(2),
      Value::Null(),
      Value::Float64(50.0),
      Value::Bool(false),
  };
  ASSERT_TRUE(ins.value().Execute(row2).ok());

  // Parameter count mismatch and type mismatch are rejected.
  const std::vector<Value> wrong_cnt = {Value::Int64(3)};
  EXPECT_FALSE(ins.value().Execute(wrong_cnt).ok());
  const std::vector<Value> wrong_type = {
      Value::Varchar("not_an_int"), Value::Varchar("Bob"), Value::Float64(1.0), Value::Bool(true)};
  EXPECT_FALSE(ins.value().Execute(wrong_type).ok());

  // Prepared SELECT, UPDATE, DELETE.
  auto sel = ClientPreparedStatement::Prepare(conn, "SELECT name, score, active FROM users WHERE id = ?;");
  ASSERT_TRUE(sel.ok());
  const std::vector<Value> q1_params = {Value::Int64(1)};
  auto q1 = sel.value().Execute(q1_params);
  ASSERT_TRUE(q1.ok());
  ASSERT_EQ(q1.value().rows.size(), 1U);
  EXPECT_EQ(q1.value().rows[0][0].AsVarchar(), "Alice'; DROP TABLE users; --");
  EXPECT_DOUBLE_EQ(q1.value().rows[0][1].AsFloat64(), 98.5);
  EXPECT_TRUE(q1.value().rows[0][2].AsBool());

  auto upd = ClientPreparedStatement::Prepare(conn, "UPDATE users SET score = ? WHERE id = ?;");
  ASSERT_TRUE(upd.ok());
  const std::vector<Value> upd_params = {Value::Float64(75.0), Value::Int64(2)};
  ASSERT_TRUE(upd.value().Execute(upd_params).ok());

  auto del = ClientPreparedStatement::Prepare(conn, "DELETE FROM users WHERE id = ?;");
  ASSERT_TRUE(del.ok());
  const std::vector<Value> del_params = {Value::Int64(2)};
  ASSERT_TRUE(del.value().Execute(del_params).ok());

  // Schema-change invalidation: add/recreate an index and re-execute sel cleanly.
  ASSERT_TRUE(conn.Execute("CREATE INDEX idx_u_id ON users (id);").ok());
  auto q2 = sel.value().Execute(q1_params);
  ASSERT_TRUE(q2.ok());
  ASSERT_EQ(q2.value().rows.size(), 1U);

  // Read-only user cannot execute prepared INSERT.
  auto ro_conn = ClientConnection::Connect(
      ClientConfig{"127.0.0.1", srv.BoundPort(), "ro", "ReaderPass!1"});
  ASSERT_TRUE(ro_conn.ok());
  auto ro_ins = ClientPreparedStatement::Prepare(
      ro_conn.value(), "INSERT INTO users VALUES (?, ?, ?, ?);");
  ASSERT_TRUE(ro_ins.ok());
  const std::vector<Value> row3 = {
      Value::Int64(3), Value::Varchar("Eve"), Value::Float64(10.0), Value::Bool(true)};
  EXPECT_FALSE(ro_ins.value().Execute(row3).ok());

  EXPECT_TRUE(ins.value().Close().ok());
  EXPECT_TRUE(sel.value().Close().ok());
  EXPECT_TRUE(upd.value().Close().ok());
  EXPECT_TRUE(del.value().Close().ok());

  srv.Stop();
  ASSERT_TRUE(db->Close().ok());
}

}  // namespace
}  // namespace reltran::client
