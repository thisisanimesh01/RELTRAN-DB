#include "reltran/database.hpp"
#include "reltran/db_server.hpp"
#include "reltran/net_socket.hpp"
#include "reltran/wire_protocol.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace reltran::net {
namespace {

class DbServerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    dir_ = std::filesystem::temp_directory_path() / "reltran_db_server_test";
    std::filesystem::remove_all(dir_);
    std::filesystem::create_directories(dir_);
    db_path_ = dir_ / "srv.db";
  }

  void TearDown() override { std::filesystem::remove_all(dir_); }

  static Result<WireFrame> SendRecvFrame(int fd,
                                         WireMessageType type,
                                         std::uint64_t req_id,
                                         std::span<const std::byte> payload) {
    auto enc = EncodeFrame(type, req_id, payload);
    if (!enc.ok()) return enc.error();
    if (const Status ws = WriteAllBlocking(fd, enc.value()); !ws.ok()) return ws.error();

    FrameDecoder dec;
    std::vector<std::byte> buf;
    std::byte tmp[4096];
    while (true) {
      const auto step = dec.DecodeOne(buf);
      if (step.status == FrameDecoder::DecodeStatus::kFrameReady) {
        return step.frame;
      }
      if (step.status == FrameDecoder::DecodeStatus::kError) {
        return step.error;
      }
      auto rr = ReadSomeBlocking(fd, tmp);
      if (!rr.ok()) return rr.error();
      if (rr.value() == 0U) {
        return Result<WireFrame>::Err(ErrorCode::kIoError, "unexpected EOF from server");
      }
      buf.insert(buf.end(), tmp, tmp + rr.value());
    }
  }

  static void DoHandshake(int fd) {
    const auto hreq = EncodeHandshakeReq(HandshakeReqPayload{1, 1, "test_client"});
    auto resp = SendRecvFrame(fd, WireMessageType::kHandshakeReq, 1, hreq);
    ASSERT_TRUE(resp.ok()) << resp.error().message();
    ASSERT_EQ(resp.value().header.type, WireMessageType::kHandshakeResp);
  }

  static Result<QueryResultPayload> ExecSql(int fd, std::uint64_t req_id, std::string_view sql) {
    const auto qreq = EncodeQueryReq(QueryReqPayload{std::string(sql)});
    auto resp = SendRecvFrame(fd, WireMessageType::kQueryReq, req_id, qreq);
    if (!resp.ok()) return resp.error();
    if (resp.value().header.type == WireMessageType::kErrorResp) {
      auto err = DecodeErrorResp(resp.value().payload);
      if (!err.ok()) return err.error();
      return Result<QueryResultPayload>::Err(err.value().code, err.value().message);
    }
    if (resp.value().header.type != WireMessageType::kQueryResult) {
      return Result<QueryResultPayload>::Err(ErrorCode::kCorruptedData, "unexpected frame type");
    }
    return DecodeQueryResult(resp.value().payload);
  }

  std::filesystem::path dir_;
  std::filesystem::path db_path_;
};

TEST_F(DbServerTest, ConcurrentSessionsSnapshotIsolationDisconnectCleanupAndPersistence) {
  {
    auto db_res = sql::Database::Create(db_path_);
    ASSERT_TRUE(db_res.ok());
    std::shared_ptr<sql::Database> db(std::move(db_res.value()));

    ServerConfig cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.allow_unauthenticated_local_dev = true;
    cfg.worker_threads = 4;

    DatabaseServer srv(db, cfg);
    ASSERT_TRUE(srv.Start().ok());
    const std::uint16_t port = srv.BoundPort();

    auto c1 = SocketHandle::ConnectTcp("127.0.0.1", port);
    auto c2 = SocketHandle::ConnectTcp("127.0.0.1", port);
    ASSERT_TRUE(c1.ok());
    ASSERT_TRUE(c2.ok());
    DoHandshake(c1.value().Fd());
    DoHandshake(c2.value().Fd());

    ASSERT_TRUE(ExecSql(c1.value().Fd(), 2, "CREATE TABLE accts (id BIGINT PRIMARY KEY, bal INT);").ok());
    ASSERT_TRUE(ExecSql(c1.value().Fd(), 3, "INSERT INTO accts VALUES (1, 100), (2, 200);").ok());

    // Snapshot isolation across two TCP sessions.
    ASSERT_TRUE(ExecSql(c1.value().Fd(), 4, "BEGIN;").ok());
    auto s1_before = ExecSql(c1.value().Fd(), 5, "SELECT bal FROM accts WHERE id = 1;");
    ASSERT_TRUE(s1_before.ok());
    EXPECT_EQ(s1_before.value().rows[0][0].AsInt32(), 100);

    ASSERT_TRUE(ExecSql(c2.value().Fd(), 6, "BEGIN;").ok());
    ASSERT_TRUE(ExecSql(c2.value().Fd(), 7, "UPDATE accts SET bal = 500 WHERE id = 1;").ok());
    ASSERT_TRUE(ExecSql(c2.value().Fd(), 8, "COMMIT;").ok());

    // c1 still sees 100 in its snapshot.
    auto s1_still = ExecSql(c1.value().Fd(), 9, "SELECT bal FROM accts WHERE id = 1;");
    ASSERT_TRUE(s1_still.ok());
    EXPECT_EQ(s1_still.value().rows[0][0].AsInt32(), 100);
    ASSERT_TRUE(ExecSql(c1.value().Fd(), 10, "COMMIT;").ok());

    // Disconnect cleanup: c1 begins txn, updates row 2, then abruptly closes socket.
    ASSERT_TRUE(ExecSql(c1.value().Fd(), 11, "BEGIN;").ok());
    ASSERT_TRUE(ExecSql(c1.value().Fd(), 12, "UPDATE accts SET bal = 999 WHERE id = 2;").ok());
    c1.value().Close();

    // Poll until c2 can update row 2 (proving c1's uncommitted txn rolled back & released lock).
    bool c2_updated = false;
    for (int attempt = 0; attempt < 40; ++attempt) {
      auto r = ExecSql(c2.value().Fd(), 20 + static_cast<std::uint64_t>(attempt),
                       "UPDATE accts SET bal = 250 WHERE id = 2;");
      if (r.ok()) {
        c2_updated = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(c2_updated);

    const auto metrics = srv.Metrics();
    EXPECT_GE(metrics.completed_requests, 10U);

    srv.Stop();
    ASSERT_TRUE(db->Close().ok());
  }

  // Restart and verify persisted committed state.
  {
    auto db_res = sql::Database::Open(db_path_);
    ASSERT_TRUE(db_res.ok());
    std::shared_ptr<sql::Database> db(std::move(db_res.value()));
    ServerConfig cfg;
    cfg.bind_address = "127.0.0.1";
    cfg.port = 0;
    cfg.allow_unauthenticated_local_dev = true;

    DatabaseServer srv(db, cfg);
    ASSERT_TRUE(srv.Start().ok());
    auto c = SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
    ASSERT_TRUE(c.ok());
    DoHandshake(c.value().Fd());
    auto q = ExecSql(c.value().Fd(), 100, "SELECT bal FROM accts ORDER BY id ASC;");
    ASSERT_TRUE(q.ok());
    ASSERT_EQ(q.value().rows.size(), 2U);
    EXPECT_EQ(q.value().rows[0][0].AsInt32(), 500);
    EXPECT_EQ(q.value().rows[1][0].AsInt32(), 250);

    srv.Stop();
    ASSERT_TRUE(db->Close().ok());
  }
}

TEST_F(DbServerTest, RefusesUnauthenticatedQueriesWithoutDevOptIn) {
  auto db_res = sql::Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db(std::move(db_res.value()));

  ServerConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;
  cfg.allow_unauthenticated_local_dev = false;  // Default secure gate

  DatabaseServer srv(db, cfg);
  ASSERT_TRUE(srv.Start().ok());
  auto c = SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
  ASSERT_TRUE(c.ok());
  DoHandshake(c.value().Fd());
  auto q = ExecSql(c.value().Fd(), 2, "SELECT 1;");
  EXPECT_FALSE(q.ok());

  srv.Stop();
  ASSERT_TRUE(db->Close().ok());
}

TEST_F(DbServerTest, PipelinedRequestsPreserveSingleInFlightWorkerPerSession) {
  auto db_res = sql::Database::Create(db_path_);
  ASSERT_TRUE(db_res.ok());
  std::shared_ptr<sql::Database> db(std::move(db_res.value()));
  ASSERT_TRUE(db->Execute("CREATE TABLE pipe (id BIGINT PRIMARY KEY, v INT);").ok());

  ServerConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;
  cfg.worker_threads = 4;
  cfg.allow_unauthenticated_local_dev = true;

  DatabaseServer srv(db, cfg);
  ASSERT_TRUE(srv.Start().ok());
  auto c = SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
  ASSERT_TRUE(c.ok());
  DoHandshake(c.value().Fd());

  // Pipeline 18 frames (BEGIN + 16 INSERTs + COMMIT) in back-to-back writes
  std::vector<std::byte> batch;
  std::uint64_t next_id = 10;
  auto push_sql = [&](std::string_view sql) {
    auto f = EncodeFrame(WireMessageType::kQueryReq, next_id++, EncodeQueryReq({std::string(sql)}));
    ASSERT_TRUE(f.ok());
    batch.insert(batch.end(), f.value().begin(), f.value().end());
  };
  push_sql("BEGIN;");
  for (int i = 1; i <= 16; ++i) {
    push_sql("INSERT INTO pipe VALUES (" + std::to_string(i) + ", " + std::to_string(i * 10) + ");");
  }
  push_sql("COMMIT;");
  ASSERT_TRUE(WriteAllBlocking(c.value().Fd(), batch).ok());

  FrameDecoder dec;
  std::vector<std::byte> rx;
  std::byte tmp[4096];
  for (std::uint64_t expected_id = 10; expected_id < next_id; ++expected_id) {
    WireFrame resp;
    while (true) {
      auto step = dec.DecodeOne(rx);
      if (step.status == FrameDecoder::DecodeStatus::kFrameReady) {
        rx.erase(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(step.consumed));
        resp = std::move(step.frame);
        break;
      }
      auto rr = ReadSomeBlocking(c.value().Fd(), tmp);
      ASSERT_TRUE(rr.ok());
      rx.insert(rx.end(), tmp, tmp + rr.value());
    }
    EXPECT_EQ(resp.header.request_id, expected_id);
    EXPECT_EQ(resp.header.type, WireMessageType::kQueryResult);
  }

  auto cnt = ExecSql(c.value().Fd(), 99, "SELECT COUNT(*) FROM pipe;");
  ASSERT_TRUE(cnt.ok());
  EXPECT_EQ(cnt.value().rows[0][0].AsInt64(), 16);

  srv.Stop();
  ASSERT_TRUE(db->Close().ok());
}

}  // namespace
}  // namespace reltran::net
