#include "reltran/net_socket.hpp"
#include "reltran/tcp_server.hpp"
#include "reltran/wire_protocol.hpp"

#include <gtest/gtest.h>

#include <random>
#include <vector>

namespace reltran::net {
namespace {

TEST(WireProtocolTest, RoundTripsPayloadsAndTypedValuesIncludingNull) {
  {
    const auto bytes = EncodeHandshakeReq(HandshakeReqPayload{1, 1, "reltran_client"});
    const auto dec = DecodeHandshakeReq(bytes);
    ASSERT_TRUE(dec.ok());
    EXPECT_EQ(dec.value().client_name, "reltran_client");
  }
  {
    const auto bytes = EncodeHandshakeResp(HandshakeRespPayload{1, true, "RelTran-DB"});
    const auto dec = DecodeHandshakeResp(bytes);
    ASSERT_TRUE(dec.ok());
    EXPECT_TRUE(dec.value().auth_required);
    EXPECT_EQ(dec.value().server_banner, "RelTran-DB");
  }
  {
    QueryResultPayload qr;
    qr.column_names = {"b", "i32", "i64", "f64", "s", "n"};
    qr.rows = {
        {Value::Bool(true), Value::Int32(-42), Value::Int64(9000000000LL),
         Value::Float64(3.14159), Value::Varchar("hello"), Value::Null()},
    };
    qr.affected_rows = 1;
    qr.message = "ok";
    const auto enc = EncodeQueryResult(qr);
    ASSERT_TRUE(enc.ok());
    const auto dec = DecodeQueryResult(enc.value());
    ASSERT_TRUE(dec.ok());
    ASSERT_EQ(dec.value().rows.size(), 1U);
    EXPECT_TRUE(dec.value().rows[0][0].AsBool());
    EXPECT_EQ(dec.value().rows[0][1].AsInt32(), -42);
    EXPECT_EQ(dec.value().rows[0][2].AsInt64(), 9000000000LL);
    EXPECT_DOUBLE_EQ(dec.value().rows[0][3].AsFloat64(), 3.14159);
    EXPECT_EQ(dec.value().rows[0][4].AsVarchar(), "hello");
    EXPECT_TRUE(dec.value().rows[0][5].IsNull());
  }
  {
    const auto bytes = EncodeErrorResp(
        ErrorRespPayload{ErrorCode::kIoError, "failed opening /Users/alice/secret.db: denied"});
    const auto dec = DecodeErrorResp(bytes);
    ASSERT_TRUE(dec.ok());
    EXPECT_EQ(dec.value().message.find("/Users/alice"), std::string::npos);
    EXPECT_NE(dec.value().message.find("<path>"), std::string::npos);
  }
}

TEST(WireProtocolTest, IncrementalDecoderHandlesCoalescedAndSplitFramesAndRejectsAbuse) {
  auto f1 = EncodeFrame(WireMessageType::kPing, 10, {});
  const auto qbytes = EncodeQueryReq(QueryReqPayload{"SELECT 1;"});
  auto f2 = EncodeFrame(WireMessageType::kQueryReq, 11, qbytes);
  ASSERT_TRUE(f1.ok());
  ASSERT_TRUE(f2.ok());

  std::vector<std::byte> stream = f1.value();
  stream.insert(stream.end(), f2.value().begin(), f2.value().end());

  FrameDecoder dec;
  // Split at every partial prefix before f1 completes.
  for (std::size_t len = 0; len < f1.value().size(); ++len) {
    const auto step = dec.DecodeOne(std::span<const std::byte>(stream).subspan(0, len));
    EXPECT_EQ(step.status, FrameDecoder::DecodeStatus::kNeedMoreData);
  }

  // Coalesced stream decodes f1 then f2.
  const auto s1 = dec.DecodeOne(stream);
  ASSERT_EQ(s1.status, FrameDecoder::DecodeStatus::kFrameReady);
  EXPECT_EQ(s1.frame.header.type, WireMessageType::kPing);
  EXPECT_EQ(s1.frame.header.request_id, 10U);

  const auto s2 = dec.DecodeOne(std::span<const std::byte>(stream).subspan(s1.consumed));
  ASSERT_EQ(s2.status, FrameDecoder::DecodeStatus::kFrameReady);
  EXPECT_EQ(s2.frame.header.type, WireMessageType::kQueryReq);
  EXPECT_EQ(s2.frame.header.request_id, 11U);

  // Oversized payload rejected BEFORE allocation.
  auto bad_len_frame = f1.value();
  bad_len_frame[16] = std::byte{0x7F};
  bad_len_frame[17] = std::byte{0xFF};
  bad_len_frame[18] = std::byte{0xFF};
  bad_len_frame[19] = std::byte{0xFF};
  const auto ov = dec.DecodeOne(bad_len_frame);
  EXPECT_EQ(ov.status, FrameDecoder::DecodeStatus::kError);
  EXPECT_EQ(ov.error.code(), ErrorCode::kBufferTooSmall);

  // Bad magic, bad version, unknown message type.
  auto bad_magic = f1.value();
  bad_magic[0] = std::byte{0x00};
  EXPECT_EQ(dec.DecodeOne(bad_magic).status, FrameDecoder::DecodeStatus::kError);

  auto bad_ver = f1.value();
  bad_ver[5] = std::byte{99};
  EXPECT_EQ(dec.DecodeOne(bad_ver).status, FrameDecoder::DecodeStatus::kError);

  auto bad_type = f1.value();
  bad_type[7] = std::byte{0xFE};
  EXPECT_EQ(dec.DecodeOne(bad_type).status, FrameDecoder::DecodeStatus::kError);
}

TEST(WireProtocolTest, RandomizedMalformedInputsNeverCrash) {
  std::mt19937 rng(20261229U);
  FrameDecoder dec(1024U);
  for (int iter = 0; iter < 500; ++iter) {
    const std::size_t len = rng() % 128U;
    std::vector<std::byte> junk(len);
    for (auto& b : junk) b = static_cast<std::byte>(rng() & 0xFFU);
    (void)dec.DecodeOne(junk);
    (void)DecodeQueryResult(junk);
    (void)DecodeHandshakeReq(junk);
    (void)DecodeExecuteReq(junk);
  }
}

TEST(WireProtocolTest, RealTcpSocketFrameRoundTrip) {
  ServerConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;
  TcpServer* srv_ptr = nullptr;
  FrameDecoder srv_dec;
  TcpServerCallbacks cbs;
  cbs.on_data = [&](ConnectionId cid, const std::vector<std::byte>& in, std::size_t& consumed) {
    std::size_t off = 0;
    while (off < in.size()) {
      const auto step = srv_dec.DecodeOne(std::span<const std::byte>(in).subspan(off));
      if (step.status == FrameDecoder::DecodeStatus::kNeedMoreData) break;
      if (step.status == FrameDecoder::DecodeStatus::kError) return false;
      off += step.consumed;
      if (step.frame.header.type == WireMessageType::kPing) {
        srv_ptr->MarkHandshakeComplete(cid);
        auto pong = EncodeFrame(WireMessageType::kPong, step.frame.header.request_id, {});
        if (pong.ok()) (void)srv_ptr->Send(cid, std::move(pong.value()));
      }
    }
    consumed = off;
    return true;
  };
  TcpServer srv(cfg, std::move(cbs));
  srv_ptr = &srv;
  ASSERT_TRUE(srv.Start().ok());

  auto sock = SocketHandle::ConnectTcp("127.0.0.1", srv.BoundPort());
  ASSERT_TRUE(sock.ok());
  auto ping = EncodeFrame(WireMessageType::kPing, 777, {});
  ASSERT_TRUE(ping.ok());
  ASSERT_TRUE(WriteAllBlocking(sock.value().Fd(), ping.value()).ok());

  std::vector<std::byte> rx(64);
  const auto r = ReadSomeBlocking(sock.value().Fd(), rx);
  ASSERT_TRUE(r.ok());
  ASSERT_EQ(r.value(), kWireHeaderSize);
  const auto dec = srv_dec.DecodeOne(std::span<const std::byte>(rx).subspan(0, r.value()));
  ASSERT_EQ(dec.status, FrameDecoder::DecodeStatus::kFrameReady);
  EXPECT_EQ(dec.frame.header.type, WireMessageType::kPong);
  EXPECT_EQ(dec.frame.header.request_id, 777U);

  srv.Stop();
  srv.Wait();
}

}  // namespace
}  // namespace reltran::net
