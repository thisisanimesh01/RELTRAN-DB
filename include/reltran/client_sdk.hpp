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
  [[nodiscard]] Result<std::string> AdminStats();
  void Close() noexcept;

  [[nodiscard]] Result<net::PrepareRespPayload> PrepareRaw(std::string_view sql);
  [[nodiscard]] Result<net::QueryResultPayload> ExecutePreparedRaw(
      std::uint64_t statement_id, std::span<const Value> params);
  Status ClosePreparedRaw(std::uint64_t statement_id);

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

/// RAII handle for a server-side prepared statement.
class ClientPreparedStatement {
 public:
  ClientPreparedStatement() noexcept = default;
  ~ClientPreparedStatement();

  ClientPreparedStatement(const ClientPreparedStatement&) = delete;
  ClientPreparedStatement& operator=(const ClientPreparedStatement&) = delete;
  ClientPreparedStatement(ClientPreparedStatement&& other) noexcept;
  ClientPreparedStatement& operator=(ClientPreparedStatement&& other) noexcept;

  [[nodiscard]] static Result<ClientPreparedStatement> Prepare(ClientConnection& conn,
                                                               std::string_view sql);

  [[nodiscard]] Result<net::QueryResultPayload> Execute(std::span<const Value> params);
  Status Close();

  [[nodiscard]] std::uint64_t StatementId() const noexcept { return statement_id_; }
  [[nodiscard]] std::uint32_t ParamCount() const noexcept { return param_count_; }

 private:
  ClientPreparedStatement(ClientConnection* conn,
                          std::uint64_t id,
                          std::uint32_t param_count) noexcept
      : conn_(conn), statement_id_(id), param_count_(param_count) {}

  ClientConnection* conn_{nullptr};
  std::uint64_t statement_id_{0};
  std::uint32_t param_count_{0};
  bool closed_{true};
};

}  // namespace reltran::client
