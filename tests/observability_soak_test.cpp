#include "reltran/auth.hpp"
#include "reltran/client_sdk.hpp"
#include "reltran/database.hpp"
#include "reltran/db_server.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

namespace {

using namespace reltran;
using namespace reltran::net;
using namespace reltran::client;

std::filesystem::path TempTestDir(const char* name) {
  auto dir = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir;
}

ClientConfig MakeCfg(std::uint16_t port, std::string user, std::string pass) {
  ClientConfig cfg;
  cfg.host = "127.0.0.1";
  cfg.port = port;
  cfg.username = std::move(user);
  cfg.password = std::move(pass);
  cfg.request_timeout = std::chrono::milliseconds(5000);
  return cfg;
}

}  // namespace

TEST(ObservabilitySoakTest, AdminStatsRequiresAdminRoleAndReportsMetrics) {
  const auto dir = TempTestDir("reltran_obs_admin_stats");
  const auto db_path = dir / "obs.rtdb";
  const auto users_path = dir / "users.json";

  auto db_res = sql::Database::Create(db_path);
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db = std::move(db_res.value());

  auto auth_mgr = std::make_shared<auth::AuthManager>(users_path);
  ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminSecret#123").ok());
  ASSERT_TRUE(auth_mgr->CreateUser(auth::UserRole::kAdmin, "reader", "ReaderSecret#123",
                                   auth::UserRole::kReadOnly).ok());

  ServerConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;
  cfg.slow_query_threshold = std::chrono::milliseconds(1);

  DatabaseServer server(db, cfg, auth_mgr);
  ASSERT_TRUE(server.Start().ok());
  const std::uint16_t port = server.BoundPort();

  // Read-only user must be denied AdminStats()
  {
    auto rconn = ClientConnection::Connect(MakeCfg(port, "reader", "ReaderSecret#123"));
    ASSERT_TRUE(rconn.ok());
    auto st = rconn.value().AdminStats();
    EXPECT_FALSE(st.ok());
    rconn.value().Close();
  }

  // Admin user succeeds and sees structured JSON metrics
  {
    auto aconn = ClientConnection::Connect(MakeCfg(port, "admin", "AdminSecret#123"));
    ASSERT_TRUE(aconn.ok());
    ASSERT_TRUE(aconn.value().Execute("CREATE TABLE t (id BIGINT PRIMARY KEY, v BIGINT);").ok());
    ASSERT_TRUE(aconn.value().Execute("INSERT INTO t VALUES (1, 100);").ok());
    auto st = aconn.value().AdminStats();
    ASSERT_TRUE(st.ok());
    EXPECT_NE(st.value().find("\"uptime_ms\":"), std::string::npos);
    EXPECT_NE(st.value().find("\"completed_requests\":"), std::string::npos);
    EXPECT_NE(st.value().find("\"buffer_pool_hits\":"), std::string::npos);
    EXPECT_NE(st.value().find("\"wal_bytes\":"), std::string::npos);
    EXPECT_NE(st.value().find("\"committed_transactions\":"), std::string::npos);
    aconn.value().Close();
  }

  server.Stop();
  (void)db->Close();
  std::filesystem::remove_all(dir);
}

TEST(ObservabilitySoakTest, BoundedMultiClientSoakAndRestartPersistence) {
  const auto dir = TempTestDir("reltran_obs_soak");
  const auto db_path = dir / "soak.rtdb";
  const auto users_path = dir / "users.json";

  {
    auto db_res = sql::Database::Create(db_path);
    ASSERT_TRUE(db_res.ok());
    std::shared_ptr<sql::Database> db = std::move(db_res.value());

    auto auth_mgr = std::make_shared<auth::AuthManager>(users_path);
    ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminSoak#123").ok());

    ASSERT_TRUE(db->Execute("CREATE TABLE soak (id BIGINT PRIMARY KEY, c BIGINT);").ok());

    ServerConfig cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.worker_threads = 4;
    DatabaseServer server(db, cfg, auth_mgr);
    ASSERT_TRUE(server.Start().ok());
    const std::uint16_t port = server.BoundPort();

    std::atomic<std::int64_t> committed_rows{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&, t]() {
        auto conn = ClientConnection::Connect(MakeCfg(port, "admin", "AdminSoak#123"));
        ASSERT_TRUE(conn.ok());
        auto prep = ClientPreparedStatement::Prepare(conn.value(), "INSERT INTO soak VALUES (?, ?);");
        ASSERT_TRUE(prep.ok());
        for (int i = 0; i < 20; ++i) {
          const std::int64_t id = static_cast<std::int64_t>(t * 100 + i + 1);
          std::vector<Value> params = {Value::Int64(id), Value::Int64(id * 2)};
          if (i % 5 == 4) {
            auto tx = ClientTransaction::Begin(conn.value());
            ASSERT_TRUE(tx.ok());
            ASSERT_TRUE(prep.value().Execute(params).ok());
            ASSERT_TRUE(tx.value().Rollback().ok());
          } else {
            ASSERT_TRUE(prep.value().Execute(params).ok());
            committed_rows.fetch_add(1, std::memory_order_relaxed);
          }
        }
        (void)prep.value().Close();
        conn.value().Close();
      });
    }
    for (auto& w : workers) w.join();

    const auto m = server.Metrics();
    EXPECT_GT(m.completed_requests, 50U);
    EXPECT_GT(m.buffer_pool_hits + m.buffer_pool_misses, 0U);
    EXPECT_GT(m.wal_bytes, 0U);

    server.Stop();
    ASSERT_TRUE(db->Close().ok());
  }

  // Restart and verify committed rows survived
  {
    auto db_res = sql::Database::Open(db_path);
    ASSERT_TRUE(db_res.ok());
    auto res = db_res.value()->Execute("SELECT COUNT(*) FROM soak;");
    ASSERT_TRUE(res.ok());
    ASSERT_EQ(res.value().rows.size(), 1U);
    EXPECT_EQ(res.value().rows[0][0].AsInt64(), 64);  // 4 threads * 16 committed rows
    ASSERT_TRUE(db_res.value()->Close().ok());
  }
  std::filesystem::remove_all(dir);
}

TEST(ObservabilitySoakTest, EndToEndTwelveStepDemo) {
  const auto dir = TempTestDir("reltran_obs_12step_demo");
  const auto db_path = dir / "demo.rtdb";
  const auto users_path = dir / "users.json";

  // 1-9: Start server, auth, 2 clients, DDL, prepared inserts, join, txn commit/rollback,
  // disconnect cleanup, admin stats, shutdown
  {
    auto db_res = sql::Database::Create(db_path);
    ASSERT_TRUE(db_res.ok());
    std::shared_ptr<sql::Database> db = std::move(db_res.value());

    auto auth_mgr = std::make_shared<auth::AuthManager>(users_path);
    ASSERT_TRUE(auth_mgr->InitializeAdmin("admin", "AdminDemo#123").ok());
    ASSERT_TRUE(auth_mgr->CreateUser(auth::UserRole::kAdmin, "app", "AppDemo#123",
                                     auth::UserRole::kReadWrite).ok());

    ServerConfig cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    DatabaseServer server(db, cfg, auth_mgr);
    ASSERT_TRUE(server.Start().ok());
    const std::uint16_t port = server.BoundPort();

    auto admin_conn = ClientConnection::Connect(MakeCfg(port, "admin", "AdminDemo#123"));
    ASSERT_TRUE(admin_conn.ok());
    ASSERT_TRUE(
        admin_conn.value()
            .Execute("CREATE TABLE depts (id BIGINT PRIMARY KEY, name VARCHAR(64));")
            .ok());
    ASSERT_TRUE(
        admin_conn.value()
            .Execute("CREATE TABLE emps (id BIGINT PRIMARY KEY, dept_id BIGINT, name VARCHAR(64));")
            .ok());

    auto app_conn = ClientConnection::Connect(MakeCfg(port, "app", "AppDemo#123"));
    ASSERT_TRUE(app_conn.ok());

    // Prepared inserts
    auto ins_d = ClientPreparedStatement::Prepare(app_conn.value(), "INSERT INTO depts VALUES (?, ?);");
    ASSERT_TRUE(ins_d.ok());
    {
      std::vector<Value> p1 = {Value::Int64(1), Value::Varchar("Eng")};
      std::vector<Value> p2 = {Value::Int64(2), Value::Varchar("Ops")};
      ASSERT_TRUE(ins_d.value().Execute(p1).ok());
      ASSERT_TRUE(ins_d.value().Execute(p2).ok());
    }
    ASSERT_TRUE(ins_d.value().Close().ok());

    auto ins_e =
        ClientPreparedStatement::Prepare(app_conn.value(), "INSERT INTO emps VALUES (?, ?, ?);");
    ASSERT_TRUE(ins_e.ok());
    {
      std::vector<Value> p1 = {Value::Int64(10), Value::Int64(1), Value::Varchar("Alice")};
      std::vector<Value> p2 = {Value::Int64(11), Value::Int64(2), Value::Varchar("Bob")};
      ASSERT_TRUE(ins_e.value().Execute(p1).ok());
      ASSERT_TRUE(ins_e.value().Execute(p2).ok());
    }
    ASSERT_TRUE(ins_e.value().Close().ok());

    // Join query
    auto jres = app_conn.value().Execute(
        "SELECT e.name, d.name FROM emps e INNER JOIN depts d ON e.dept_id = d.id "
        "ORDER BY e.id ASC;");
    ASSERT_TRUE(jres.ok());
    ASSERT_EQ(jres.value().rows.size(), 2U);
    EXPECT_EQ(jres.value().rows[0][0].AsVarchar(), "Alice");
    EXPECT_EQ(jres.value().rows[0][1].AsVarchar(), "Eng");

    // Uncommitted txn + abrupt disconnect cleanup
    {
      auto c3 = ClientConnection::Connect(MakeCfg(port, "app", "AppDemo#123"));
      ASSERT_TRUE(c3.ok());
      ASSERT_TRUE(c3.value().Execute("BEGIN;").ok());
      ASSERT_TRUE(c3.value().Execute("INSERT INTO emps VALUES (12, 1, 'Ghost');").ok());
      c3.value().Close();  // disconnect without COMMIT -> server rolls back
    }

    // Admin stats
    auto stats = admin_conn.value().AdminStats();
    ASSERT_TRUE(stats.ok());
    EXPECT_NE(stats.value().find("\"completed_requests\":"), std::string::npos);

    app_conn.value().Close();
    admin_conn.value().Close();
    server.Stop();
    ASSERT_TRUE(db->Close().ok());
  }

  // 10-12: Restart and verify Ghost was rolled back and Alice/Bob persisted
  {
    auto db_res = sql::Database::Open(db_path);
    ASSERT_TRUE(db_res.ok());
    auto res = db_res.value()->Execute("SELECT COUNT(*) FROM emps;");
    ASSERT_TRUE(res.ok());
    EXPECT_EQ(res.value().rows[0][0].AsInt64(), 2);
    ASSERT_TRUE(db_res.value()->Close().ok());
  }
  std::filesystem::remove_all(dir);
}
