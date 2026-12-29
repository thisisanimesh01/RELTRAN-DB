#pragma once

#include "reltran/error.hpp"
#include "reltran/net_socket.hpp"
#include "reltran/tcp_server.hpp"
#include "reltran/wire_protocol.hpp"

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace reltran::client {

struct ClientConfig {
  std::string host{"127.0.0.1"};
  std::uint16_t port{net::ServerConfig::kDefaultPort};
  std::string username;
  std::string password;
  std::string client_name{"reltran_client_sdk"};
  std::chrono::milliseconds connect_timeout{5000};
  std::chrono::milliseconds request_timeout{10000};
};

/// RAII client connection to a RelTran-DB server.
/// Thread-safety: a single ClientConnection instance is NOT thread-safe for
/// concurrent calls; use separate ClientConnection instances per thread.
class ClientConnection {
 public:
  ClientConnection() noexcept = default;
  ~ClientConnection();

  ClientConnection(const ClientConnection&) = delete;
  ClientConnection& operator=(const ClientConnection&) = delete;
  ClientConnection(ClientConnection&& other) noexcept;
  ClientConnection& operator=(ClientConnection&& other) noexcept;

  [[nodiscard]] static Result<ClientConnection> Connect(const ClientConfig& config);

  [[nodiscard]] Result<net::QueryResultPayload> Execute(std::string_view sql);
  Status Ping();
  void Close() noexcept;

  [[nodiscard]] bool IsConnected() const noexcept { return sock_.IsValid(); }
  [[nodiscard]] const std::string& AuthenticatedRole() const noexcept { return role_; }
  [[nodiscard]] const std::string& ServerBanner() const noexcept { return server_banner_; }

 private:
  friend class PreparedStatement;

  [[nodiscard]] Result<net::WireFrame> SendAndReceive(net::WireMessageType type,
                                                      std::span<const std::byte> payload);

  net::SocketHandle sock_;
  std::chrono::milliseconds request_timeout_{10000};
  std::uint64_t next_req_id_{1};
  std::vector<std::byte> rx_buf_;
  net::FrameDecoder decoder_;
  std::string server_banner_;
  std::string role_;
};

/// RAII transaction helper for ClientConnection.
/// Automatically rolls back an uncommitted transaction on destruction,
/// EXCEPT when Commit() was attempted and failed with an indeterminate I/O error.
class ClientTransaction {
 public:
  ~ClientTransaction();

  ClientTransaction(const ClientTransaction&) = delete;
  ClientTransaction& operator=(const ClientTransaction&) = delete;
  ClientTransaction(ClientTransaction&& other) noexcept;
  ClientTransaction& operator=(ClientTransaction&& other) noexcept;

  [[nodiscard]] static Result<ClientTransaction> Begin(ClientConnection& conn);

  Status Commit();
  Status Rollback();

  [[nodiscard]] bool IsActive() const noexcept { return conn_ != nullptr && !finished_; }

 private:
  explicit ClientTransaction(ClientConnection* conn) noexcept : conn_(conn) {}

  ClientConnection* conn_{nullptr};
  bool finished_{false};
  bool commit_indeterminate_{false};
};

}  // namespace reltran::client
