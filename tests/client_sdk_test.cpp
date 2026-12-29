#include "reltran/auth.hpp"
#include "reltran/client_sdk.hpp"
#include "reltran/database.hpp"
#include "reltran/db_server.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

namespace reltran::client {
namespace {

class ClientSdkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_client_sdk_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    db_path_ = dir_ / "sdk.db";
    users_path_ = dir_ / "sdk.users";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
  std::filesystem::path db_path_;
  std::filesystem::path users_path_;
};

TEST_F(ClientSdkTest, EndToEndSdkConnectionTransactionsAndRollbackOnDrop) {
  auth::AuthConfig acfg;
  acfg.pbkdf2_iterations = 10000U;
  auto auth_mgr = std::make_shared<auth::AuthManager>(users_path_, acfg);
  ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminSecret!1").ok());

  auto db_res = sql::Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db(std::move(db_res.value()));

  net::ServerConfig scfg;
  scfg.bind_address = "127.0.0.1";
  scfg.port = 0;
  net::DatabaseServer srv(db, scfg, auth_mgr);
  ASSERT_TRUE(srv.Start().ok());

  ClientConfig ccfg;
  ccfg.host = "127.0.0.1";
  ccfg.port = srv.BoundPort();
  ccfg.username = "admin";
  ccfg.password = "AdminSecret!1";

  auto conn_res = ClientConnection::Connect(ccfg);
  ASSERT_TRUE(conn_res.ok()) << conn_res.error().message();
  auto conn = std::move(conn_res.value());
  EXPECT_TRUE(conn.IsConnected());
  EXPECT_EQ(conn.AuthenticatedRole(), "admin");
  EXPECT_TRUE(conn.Ping().ok());

  ASSERT_TRUE(conn.Execute("CREATE TABLE orders (id BIGINT PRIMARY KEY, amount INT);").ok());

  // Committed ClientTransaction.
  {
    auto tx = ClientTransaction::Begin(conn);
    ASSERT_TRUE(tx.ok());
    ASSERT_TRUE(conn.Execute("INSERT INTO orders VALUES (1, 100);").ok());
    ASSERT_TRUE(tx.value().Commit().ok());
  }

  // Dropped uncommitted ClientTransaction automatically rolls back.
  {
    auto tx = ClientTransaction::Begin(conn);
    ASSERT_TRUE(tx.ok());
    ASSERT_TRUE(conn.Execute("INSERT INTO orders VALUES (2, 999);").ok());
  }

  auto q = conn.Execute("SELECT id, amount FROM orders ORDER BY id ASC;");
  ASSERT_TRUE(q.ok());
  ASSERT_EQ(q.value().rows.size(), 1U);
  EXPECT_EQ(q.value().rows[0][0].AsInt64(), 1);
  EXPECT_EQ(q.value().rows[0][1].AsInt32(), 100);

  conn.Close();
  EXPECT_FALSE(conn.IsConnected());
  srv.Stop();
  ASSERT_TRUE(db->Close().ok());
}

}  // namespace
}  // namespace reltran::client
