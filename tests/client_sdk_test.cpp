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

TEST_F(ClientSdkTest, RejectsReauthenticationAndRevokedUserOverTcp) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "reltran_sdk_hardening_test";
  fs::remove_all(dir);
  fs::create_directories(dir);

  auto db_res = sql::Database::Create(dir / "test.db");
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db = std::move(db_res.value());

  auto auth_mgr = std::make_shared<auth::AuthManager>(dir / "users.db");
  ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminPass!1").ok());
  ASSERT_TRUE(auth_mgr->CreateUser(auth::UserRole::kAdmin, "bob", "BobPass!123",
                                   auth::UserRole::kReadWrite)
                  .ok());

  net::ServerConfig scfg;
  scfg.bind_address = "127.0.0.1";
  scfg.port = 0;
  net::DatabaseServer srv(db, scfg, auth_mgr);
  ASSERT_TRUE(srv.Start().ok());

  // 1. Reauthentication on an already-authenticated connection is rejected.
  {
    auto c = net::SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
    ASSERT_TRUE(c.ok());
    net::FrameDecoder dec;
    auto send_recv = [&](net::WireMessageType type, std::uint64_t rid,
                         std::span<const std::byte> pl) {
      auto enc = net::EncodeFrame(type, rid, pl);
      EXPECT_TRUE(enc.ok());
      EXPECT_TRUE(net::WriteAllBlocking(c.value().Fd(), enc.value()).ok());
      std::vector<std::byte> buf;
      std::byte tmp[4096];
      while (true) {
        auto step = dec.DecodeOne(buf);
        if (step.status == net::FrameDecoder::DecodeStatus::kFrameReady) return step.frame;
        auto rr = net::ReadSomeBlocking(c.value().Fd(), tmp);
        EXPECT_TRUE(rr.ok());
        buf.insert(buf.end(), tmp, tmp + rr.value());
      }
    };
    (void)send_recv(net::WireMessageType::kHandshakeReq, 1,
                    net::EncodeHandshakeReq({1, 1, "cli"}));
    auto a1 = send_recv(net::WireMessageType::kAuthReq, 2,
                        net::EncodeAuthReq({"bob", "BobPass!123"}));
    EXPECT_EQ(a1.header.type, net::WireMessageType::kAuthResp);
    auto a2 = send_recv(net::WireMessageType::kAuthReq, 3,
                        net::EncodeAuthReq({"admin", "AdminPass!1"}));
    EXPECT_EQ(a2.header.type, net::WireMessageType::kErrorResp);
  }

  // 2. Revoked user cannot execute subsequent queries on an open session.
  {
    ClientConfig ccfg;
    ccfg.host = "127.0.0.1";
    ccfg.port = srv.BoundPort();
    ccfg.username = "bob";
    ccfg.password = "BobPass!123";
    auto conn_res = ClientConnection::Connect(ccfg);
    ASSERT_TRUE(conn_res.ok());
    auto& conn = conn_res.value();

    ASSERT_TRUE(auth_mgr->DropUser(auth::UserRole::kAdmin, "bob").ok());
    auto q = conn.Execute("SELECT 1;");
    EXPECT_FALSE(q.ok());
    conn.Close();
  }

  srv.Stop();
  ASSERT_TRUE(db->Close().ok());
  fs::remove_all(dir);
}

TEST_F(ClientSdkTest, ExpiredSessionRollsBackTransactionAndClosesConnection) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "reltran_sdk_expiry_test";
  fs::remove_all(dir);
  fs::create_directories(dir);

  auto db_res = sql::Database::Create(dir / "test.db");
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db = std::move(db_res.value());
  ASSERT_TRUE(db->Execute("CREATE TABLE exp_t (id BIGINT PRIMARY KEY, v INT);").ok());

  auto auth_mgr = std::make_shared<auth::AuthManager>(dir / "users.db");
  ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminPass!1").ok());

  net::ServerConfig scfg;
  scfg.bind_address = "127.0.0.1";
  scfg.port = 0;
  scfg.session_lifetime = std::chrono::milliseconds(60);
  net::DatabaseServer srv(db, scfg, auth_mgr);
  ASSERT_TRUE(srv.Start().ok());

  ClientConfig ccfg;
  ccfg.host = "127.0.0.1";
  ccfg.port = srv.BoundPort();
  ccfg.username = "admin";
  ccfg.password = "AdminPass!1";
  auto conn_res = ClientConnection::Connect(ccfg);
  ASSERT_TRUE(conn_res.ok());
  auto& conn = conn_res.value();

  ASSERT_TRUE(conn.Execute("BEGIN;").ok());
  ASSERT_TRUE(conn.Execute("INSERT INTO exp_t VALUES (1, 100);").ok());

  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  auto expired = conn.Execute("SELECT * FROM exp_t;");
  EXPECT_FALSE(expired.ok());

  // Server closes connection and rolls back uncommitted transaction.
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  auto verify = db->Execute("SELECT COUNT(*) FROM exp_t;");
  ASSERT_TRUE(verify.ok());
  EXPECT_EQ(verify.value().rows[0][0].AsInt64(), 0);

  conn.Close();
  srv.Stop();
  ASSERT_TRUE(db->Close().ok());
  fs::remove_all(dir);
}

}  // namespace
}  // namespace reltran::client
