#include "reltran/net_socket.hpp"
#include "reltran/tcp_server.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace reltran::net {
namespace {

TEST(TcpServerTest, RejectsInvalidConfiguration) {
  ServerConfig non_loopback;
  non_loopback.bind_address = "0.0.0.0";
  EXPECT_FALSE(non_loopback.Validate().ok());

  ServerConfig zero_conns;
  zero_conns.max_connections = 0;
  EXPECT_FALSE(zero_conns.Validate().ok());

  ServerConfig tiny_buf;
  tiny_buf.max_input_buffer_bytes = 8;
  EXPECT_FALSE(tiny_buf.Validate().ok());

  TcpServer srv(non_loopback);
  EXPECT_FALSE(srv.Start().ok());
}

TEST(TcpServerTest, EchoesFragmentedInputAndHandlesHalfCloseAndMultipleClients) {
  ServerConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;  // Ephemeral port
  cfg.max_connections = 16;
  cfg.idle_timeout = std::chrono::milliseconds(5000);
  cfg.handshake_timeout = std::chrono::milliseconds(5000);

  TcpServer* srv_ptr = nullptr;
  std::atomic<int> disconnects{0};
  TcpServerCallbacks cbs;
  cbs.on_data = [&](ConnectionId cid, const std::vector<std::byte>& in, std::size_t& consumed) {
    srv_ptr->MarkHandshakeComplete(cid);
    consumed = in.size();
    (void)srv_ptr->Send(cid, std::vector<std::byte>(in.begin(), in.end()));
    return true;
  };
  cbs.on_disconnect = [&](ConnectionId) { disconnects.fetch_add(1, std::memory_order_relaxed); };

  TcpServer srv(cfg, std::move(cbs));
  srv_ptr = &srv;
  ASSERT_TRUE(srv.Start().ok());
  const std::uint16_t port = srv.BoundPort();
  ASSERT_GT(port, 0U);

  // Client 1: send fragmented 1-byte chunks and half-close.
  {
    auto c1 = SocketHandle::ConnectTcp("127.0.0.1", port);
    ASSERT_TRUE(c1.ok()) << c1.error().message();
    const std::string msg = "hello_fragmented_reltran";
    for (const char ch : msg) {
      const std::byte b = static_cast<std::byte>(ch);
      ASSERT_TRUE(WriteAllBlocking(c1.value().Fd(), std::span<const std::byte>(&b, 1)).ok());
    }
    std::string received;
    std::byte buf[64];
    while (received.size() < msg.size()) {
      auto r = ReadSomeBlocking(c1.value().Fd(), buf);
      ASSERT_TRUE(r.ok()) << r.error().message();
      ASSERT_GT(r.value(), 0U);
      received.append(reinterpret_cast<const char*>(buf), r.value());
    }
    EXPECT_EQ(received, msg);
    ::shutdown(c1.value().Fd(), SHUT_WR);
    // Server sees EOF and closes cleanly.
    auto eof_res = ReadSomeBlocking(c1.value().Fd(), buf);
    ASSERT_TRUE(eof_res.ok());
    EXPECT_EQ(eof_res.value(), 0U);
  }

  // Simultaneous clients.
  constexpr int kClients = 6;
  std::vector<std::thread> threads;
  std::atomic<int> ok_clients{0};
  for (int i = 0; i < kClients; ++i) {
    threads.emplace_back([&, i]() {
      auto c = SocketHandle::ConnectTcp("127.0.0.1", port);
      if (!c.ok()) return;
      const std::string msg = "client_" + std::to_string(i);
      const auto bytes = std::as_bytes(std::span<const char>(msg.data(), msg.size()));
      if (!WriteAllBlocking(c.value().Fd(), bytes).ok()) return;
      std::string got;
      std::byte buf[64];
      while (got.size() < msg.size()) {
        auto r = ReadSomeBlocking(c.value().Fd(), buf);
        if (!r.ok() || r.value() == 0) return;
        got.append(reinterpret_cast<const char*>(buf), r.value());
      }
      if (got == msg) ok_clients.fetch_add(1, std::memory_order_relaxed);
    });
  }
  for (auto& t : threads) t.join();
  EXPECT_EQ(ok_clients.load(), kClients);

  srv.Stop();
  srv.Wait();
  EXPECT_FALSE(srv.IsRunning());
  EXPECT_GE(disconnects.load(), 1);
}

TEST(TcpServerTest, SupportsIpv6LoopbackAndEnforcesTimeoutsAndConnectionLimit) {
  ServerConfig cfg;
  cfg.bind_address = "::1";
  cfg.port = 0;
  cfg.max_connections = 2;
  cfg.handshake_timeout = std::chrono::milliseconds(150);
  cfg.idle_timeout = std::chrono::milliseconds(300);

  TcpServer srv(cfg);
  const Status st = srv.Start();
  if (!st.ok()) {
    // Some container environments disable IPv6 loopback; skip gracefully if unavailable.
    GTEST_SKIP() << "IPv6 loopback unavailable: " << st.error().message();
  }
  const std::uint16_t port = srv.BoundPort();
  ASSERT_GT(port, 0U);

  auto c1 = SocketHandle::ConnectTcp("::1", port);
  auto c2 = SocketHandle::ConnectTcp("::1", port);
  ASSERT_TRUE(c1.ok());
  ASSERT_TRUE(c2.ok());

  // Third connection exceeds max_connections=2 and is closed by server.
  auto c3 = SocketHandle::ConnectTcp("::1", port);
  if (c3.ok()) {
    std::byte b[8];
    auto r = ReadSomeBlocking(c3.value().Fd(), b, std::chrono::milliseconds(1000));
    EXPECT_TRUE(!r.ok() || r.value() == 0U);
  }

  // Handshake timeout closes idle c1 without sending any data.
  std::byte tmp[8];
  auto r1 = ReadSomeBlocking(c1.value().Fd(), tmp, std::chrono::milliseconds(1500));
  EXPECT_TRUE(!r1.ok() || r1.value() == 0U);

  srv.Stop();
  srv.Wait();
}

TEST(TcpServerTest, ControlQueueByteLimitRejectsOversizedSend) {
  ServerConfig cfg;
  cfg.bind_address = "127.0.0.1";
  cfg.port = 0;
  cfg.max_output_buffer_bytes = 512U;
  cfg.max_control_queue_bytes = 512U;

  TcpServer srv(cfg);
  ASSERT_TRUE(srv.Start().ok());

  std::vector<std::byte> too_big(1024U, std::byte{0x41});
  const Status st = srv.Send(1, std::move(too_big));
  EXPECT_FALSE(st.ok());
  EXPECT_EQ(st.error().code(), ErrorCode::kResourceExhausted);

  srv.Stop();
  srv.Wait();
}

}  // namespace
}  // namespace reltran::net
