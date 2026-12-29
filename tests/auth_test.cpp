#include "reltran/auth.hpp"
#include "reltran/database.hpp"
#include "reltran/db_server.hpp"
#include "reltran/net_socket.hpp"
#include "reltran/wire_protocol.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace reltran::auth {
namespace {

class AuthTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_auth_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    users_path_ = dir_ / "test.users";
    db_path_ = dir_ / "test.db";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  std::filesystem::path dir_;
  std::filesystem::path users_path_;
  std::filesystem::path db_path_;
};

TEST_F(AuthTest, PersistentPbkdf2StorePermissionsRotationAndThrottling) {
  AuthConfig cfg;
  cfg.pbkdf2_iterations = 10000U;  // Fast for unit tests; production default is 100,000.
  cfg.max_failed_attempts = 3U;
  cfg.lockout_duration = std::chrono::milliseconds(500);

  {
    AuthManager mgr(users_path_, cfg);
    ASSERT_TRUE(mgr.InitializeAdmin("admin", "StrongPass!1").ok());
    ASSERT_TRUE(mgr.CreateUser(UserRole::kAdmin, "writer", "WriterPass!1", UserRole::kReadWrite).ok());
    ASSERT_TRUE(mgr.CreateUser(UserRole::kAdmin, "reader", "ReaderPass!1", UserRole::kReadOnly).ok());

    // Non-admin cannot create or drop users.
    EXPECT_FALSE(mgr.CreateUser(UserRole::kReadWrite, "x", "Password123", UserRole::kReadOnly).ok());
    EXPECT_FALSE(mgr.DropUser(UserRole::kReadOnly, "writer").ok());
    // Cannot drop last admin.
    EXPECT_FALSE(mgr.DropUser(UserRole::kAdmin, "admin").ok());
  }

  // Verify 0600 file permissions and no plaintext password in store.
  struct stat st {};
  ASSERT_EQ(::stat(users_path_.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);
  {
    std::ifstream ifs(users_path_);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EXPECT_EQ(content.find("StrongPass!1"), std::string::npos);
    EXPECT_EQ(content.find("WriterPass!1"), std::string::npos);
  }

  // Reload from disk and verify authentication + rotation + throttling.
  AuthManager mgr2(users_path_, cfg);
  ASSERT_TRUE(mgr2.Load().ok());
  auto r_admin = mgr2.Authenticate("admin", "StrongPass!1");
  ASSERT_TRUE(r_admin.ok());
  EXPECT_EQ(r_admin.value(), UserRole::kAdmin);

  // Rotate writer's password.
  ASSERT_TRUE(mgr2.RotatePassword(UserRole::kReadWrite, "writer", "writer", "NewWriter!2").ok());
  EXPECT_FALSE(mgr2.Authenticate("writer", "WriterPass!1").ok());
  EXPECT_TRUE(mgr2.Authenticate("writer", "NewWriter!2").ok());

  // Brute-force throttling on reader.
  for (int i = 0; i < 3; ++i) {
    EXPECT_FALSE(mgr2.Authenticate("reader", "wrong_pass", "127.0.0.1").ok());
  }
  const auto throttled = mgr2.Authenticate("reader", "ReaderPass!1", "127.0.0.1");
  EXPECT_FALSE(throttled.ok());
  EXPECT_EQ(throttled.error().code(), ErrorCode::kResourceExhausted);
}

TEST_F(AuthTest, EnforcesRoleAuthorizationOverTcpWireProtocol) {
  AuthConfig acfg;
  acfg.pbkdf2_iterations = 10000U;
  auto auth_mgr = std::make_shared<AuthManager>(users_path_, acfg);
  ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminPass!1").ok());
  ASSERT_TRUE(auth_mgr->CreateUser(UserRole::kAdmin, "rw", "RwPass!123", UserRole::kReadWrite).ok());
  ASSERT_TRUE(auth_mgr->CreateUser(UserRole::kAdmin, "ro", "RoPass!123", UserRole::kReadOnly).ok());

  auto db_res = sql::Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db(std::move(db_res.value()));

  net::ServerConfig scfg;
  scfg.bind_address = "127.0.0.1";
  scfg.port = 0;
  scfg.allow_unauthenticated_local_dev = false;

  net::DatabaseServer srv(db, scfg, auth_mgr);
  ASSERT_TRUE(srv.Start().ok());

  auto send_recv = [](int fd, net::WireMessageType type, std::uint64_t id, std::span<const std::byte> p) {
    auto enc = net::EncodeFrame(type, id, p);
    EXPECT_TRUE(enc.ok());
    EXPECT_TRUE(net::WriteAllBlocking(fd, enc.value()).ok());
    net::FrameDecoder dec;
    std::vector<std::byte> buf;
    std::byte tmp[4096];
    while (true) {
      auto step = dec.DecodeOne(buf);
      if (step.status == net::FrameDecoder::DecodeStatus::kFrameReady) return step.frame;
      auto rr = net::ReadSomeBlocking(fd, tmp);
      EXPECT_TRUE(rr.ok());
      buf.insert(buf.end(), tmp, tmp + rr.value());
    }
  };

  // Admin connects, authenticates, creates table, and inserts.
  {
    auto c = net::SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
    ASSERT_TRUE(c.ok());
    (void)send_recv(c.value().Fd(), net::WireMessageType::kHandshakeReq, 1,
                    net::EncodeHandshakeReq({1, 1, "cli"}));
    auto aresp = send_recv(c.value().Fd(), net::WireMessageType::kAuthReq, 2,
                           net::EncodeAuthReq({"admin", "AdminPass!1"}));
    ASSERT_EQ(aresp.header.type, net::WireMessageType::kAuthResp);
    auto adec = net::DecodeAuthResp(aresp.payload);
    ASSERT_TRUE(adec.ok() && adec.value().authenticated);

    auto q1 = send_recv(c.value().Fd(), net::WireMessageType::kQueryReq, 3,
                        net::EncodeQueryReq({"CREATE TABLE items (id BIGINT PRIMARY KEY, v INT);"}));
    EXPECT_EQ(q1.header.type, net::WireMessageType::kQueryResult);
  }

  // Read-write user can INSERT and SELECT, but cannot DROP TABLE or CHECKPOINT.
  {
    auto c = net::SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
    ASSERT_TRUE(c.ok());
    (void)send_recv(c.value().Fd(), net::WireMessageType::kHandshakeReq, 1,
                    net::EncodeHandshakeReq({1, 1, "cli"}));
    (void)send_recv(c.value().Fd(), net::WireMessageType::kAuthReq, 2,
                    net::EncodeAuthReq({"rw", "RwPass!123"}));
    auto ins = send_recv(c.value().Fd(), net::WireMessageType::kQueryReq, 3,
                         net::EncodeQueryReq({"INSERT INTO items VALUES (1, 42);"}));
    EXPECT_EQ(ins.header.type, net::WireMessageType::kQueryResult);
    auto drp = send_recv(c.value().Fd(), net::WireMessageType::kQueryReq, 4,
                         net::EncodeQueryReq({"DROP TABLE items;"}));
    EXPECT_EQ(drp.header.type, net::WireMessageType::kErrorResp);
    auto chk = send_recv(c.value().Fd(), net::WireMessageType::kQueryReq, 5,
                         net::EncodeQueryReq({"CHECKPOINT;"}));
    EXPECT_EQ(chk.header.type, net::WireMessageType::kErrorResp);
  }

  // Read-only user can SELECT and EXPLAIN SELECT, but cannot INSERT/UPDATE/DELETE.
  {
    auto c = net::SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
    ASSERT_TRUE(c.ok());
    (void)send_recv(c.value().Fd(), net::WireMessageType::kHandshakeReq, 1,
                    net::EncodeHandshakeReq({1, 1, "cli"}));
    (void)send_recv(c.value().Fd(), net::WireMessageType::kAuthReq, 2,
                    net::EncodeAuthReq({"ro", "RoPass!123"}));
    auto sel = send_recv(c.value().Fd(), net::WireMessageType::kQueryReq, 3,
                         net::EncodeQueryReq({"SELECT v FROM items WHERE id = 1;"}));
    EXPECT_EQ(sel.header.type, net::WireMessageType::kQueryResult);
    auto ins = send_recv(c.value().Fd(), net::WireMessageType::kQueryReq, 4,
                         net::EncodeQueryReq({"INSERT INTO items VALUES (2, 99);"}));
    EXPECT_EQ(ins.header.type, net::WireMessageType::kErrorResp);
  }

  srv.Stop();
  ASSERT_TRUE(db->Close().ok());
}

TEST_F(AuthTest, RejectsSymlinkAndCorruptCredentialRecords) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "reltran_auth_hardening_test";
  fs::remove_all(dir);
  fs::create_directories(dir);

  const fs::path real_file = dir / "real.users";
  const fs::path sym_file = dir / "sym.users";
  {
    std::ofstream ofs(real_file);
    ofs << "admin:admin:100000:000102030405060708090a0b0c0d0e0f:"
           "000102030405060708090a0b0c0d0e0f000102030405060708090a0b0c0d0e0f\n";
  }
  fs::create_symlink(real_file, sym_file);

  AuthManager sym_mgr(sym_file);
  EXPECT_FALSE(sym_mgr.Load().ok());

  // Duplicate username rejection
  const fs::path dup_file = dir / "dup.users";
  {
    std::ofstream ofs(dup_file);
    ofs << "admin:admin:100000:000102030405060708090a0b0c0d0e0f:"
           "000102030405060708090a0b0c0d0e0f000102030405060708090a0b0c0d0e0f\n"
        << "admin:read_only:100000:000102030405060708090a0b0c0d0e0f:"
           "000102030405060708090a0b0c0d0e0f000102030405060708090a0b0c0d0e0f\n";
  }
  AuthManager dup_mgr(dup_file);
  EXPECT_FALSE(dup_mgr.Load().ok());

  // Out-of-bounds iteration count
  const fs::path iter_file = dir / "iter.users";
  {
    std::ofstream ofs(iter_file);
    ofs << "admin:admin:10:000102030405060708090a0b0c0d0e0f:"
           "000102030405060708090a0b0c0d0e0f000102030405060708090a0b0c0d0e0f\n";
  }
  AuthManager iter_mgr(iter_file);
  EXPECT_FALSE(iter_mgr.Load().ok());

  fs::remove_all(dir);
}

TEST_F(AuthTest, ReconnectCannotBypassAccountOrPeerThrottling) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / "reltran_auth_throttle_test";
  fs::remove_all(dir);
  fs::create_directories(dir);

  AuthConfig cfg;
  cfg.pbkdf2_iterations = 10000U;
  cfg.max_failed_attempts = 3U;
  cfg.lockout_duration = std::chrono::milliseconds(5000);
  AuthManager mgr(dir / "users.db", cfg);
  ASSERT_TRUE(mgr.InitializeAdmin("admin", "AdminPass!123").ok());

  // Failed attempts across different client keys still trigger account-level throttle.
  EXPECT_FALSE(mgr.Authenticate("admin", "wrong1", "conn-1").ok());
  EXPECT_FALSE(mgr.Authenticate("admin", "wrong2", "conn-2").ok());
  EXPECT_FALSE(mgr.Authenticate("admin", "wrong3", "conn-3").ok());
  auto blocked = mgr.Authenticate("admin", "AdminPass!123", "conn-4");
  EXPECT_FALSE(blocked.ok());
  EXPECT_EQ(blocked.error().code(), ErrorCode::kResourceExhausted);

  fs::remove_all(dir);
}

}  // namespace
}  // namespace reltran::auth
