#include "reltran/client_sdk.hpp"

#include <utility>

namespace reltran::client {

ClientConnection::~ClientConnection() { Close(); }

ClientConnection::ClientConnection(ClientConnection&& other) noexcept
    : sock_(std::move(other.sock_)),
      request_timeout_(other.request_timeout_),
      next_req_id_(other.next_req_id_),
      rx_buf_(std::move(other.rx_buf_)),
      decoder_(other.decoder_),
      server_banner_(std::move(other.server_banner_)),
      role_(std::move(other.role_)) {}

ClientConnection& ClientConnection::operator=(ClientConnection&& other) noexcept {
  if (this != &other) {
    Close();
    sock_ = std::move(other.sock_);
    request_timeout_ = other.request_timeout_;
    next_req_id_ = other.next_req_id_;
    rx_buf_ = std::move(other.rx_buf_);
    decoder_ = other.decoder_;
    server_banner_ = std::move(other.server_banner_);
    role_ = std::move(other.role_);
  }
  return *this;
}

void ClientConnection::Close() noexcept {
  if (sock_.IsValid()) {
    auto enc = net::EncodeFrame(net::WireMessageType::kDisconnect, next_req_id_++, {});
    if (enc.ok()) {
      (void)net::WriteAllBlocking(sock_.Fd(), enc.value(), std::chrono::milliseconds(200));
    }
    sock_.Close();
  }
  rx_buf_.clear();
}

Result<net::WireFrame> ClientConnection::SendAndReceive(net::WireMessageType type,
                                                        std::span<const std::byte> payload) {
  if (!sock_.IsValid()) {
    return Result<net::WireFrame>::Err(ErrorCode::kInvalidArgument, "client is not connected");
  }
  const std::uint64_t req_id = next_req_id_++;
  auto enc = net::EncodeFrame(type, req_id, payload);
  if (!enc.ok()) return enc.error();
  if (const Status ws = net::WriteAllBlocking(sock_.Fd(), enc.value(), request_timeout_);
      !ws.ok()) {
    sock_.Close();
    rx_buf_.clear();
    return Result<net::WireFrame>::Err(
        ws.error().code(),
        "transport write failed (connection invalidated; outcome indeterminate): " +
            ws.error().message());
  }

  std::byte tmp[8192];
  while (true) {
    const auto step = decoder_.DecodeOne(rx_buf_);
    if (step.status == net::FrameDecoder::DecodeStatus::kFrameReady) {
      rx_buf_.erase(rx_buf_.begin(),
                    rx_buf_.begin() + static_cast<std::ptrdiff_t>(step.consumed));
      if (step.frame.header.protocol_version != net::kWireProtocolVersion ||
          step.frame.header.request_id != req_id) {
        sock_.Close();
        rx_buf_.clear();
        return Result<net::WireFrame>::Err(
            ErrorCode::kCorruptedData,
            "wire response correlation or version mismatch (connection invalidated)");
      }
      if (step.frame.header.type == net::WireMessageType::kErrorResp) {
        auto err = net::DecodeErrorResp(step.frame.payload);
        if (!err.ok()) {
          sock_.Close();
          rx_buf_.clear();
          return err.error();
        }
        return Result<net::WireFrame>::Err(err.value().code, err.value().message);
      }
      return step.frame;
    }
    if (step.status == net::FrameDecoder::DecodeStatus::kError) {
      sock_.Close();
      rx_buf_.clear();
      return step.error;
    }
    auto rr = net::ReadSomeBlocking(sock_.Fd(), tmp, request_timeout_);
    if (!rr.ok()) {
      sock_.Close();
      rx_buf_.clear();
      return Result<net::WireFrame>::Err(
          rr.error().code(),
          "transport read failed (connection invalidated; outcome indeterminate): " +
              rr.error().message());
    }
    if (rr.value() == 0U) {
      sock_.Close();
      rx_buf_.clear();
      return Result<net::WireFrame>::Err(
          ErrorCode::kIoError,
          "server closed connection (connection invalidated; outcome indeterminate)");
    }
    rx_buf_.insert(rx_buf_.end(), tmp, tmp + rr.value());
  }
}

Result<ClientConnection> ClientConnection::Connect(const ClientConfig& config) {
  auto sock_res = net::SocketHandle::ConnectTcp(config.host, config.port, config.connect_timeout);
  if (!sock_res.ok()) return sock_res.error();

  if (!sock_res.value().IsPeerLoopback()) {
    return Result<ClientConnection>::Err(
        ErrorCode::kInvalidArgument,
        "refusing plaintext connection to non-loopback address without TLS");
  }

  ClientConnection conn;
  conn.sock_ = std::move(sock_res.value());
  conn.request_timeout_ = config.request_timeout;

  const auto hreq = net::EncodeHandshakeReq(net::HandshakeReqPayload{
      net::kWireProtocolVersion, net::kWireProtocolVersion, config.client_name});
  auto hresp_frame = conn.SendAndReceive(net::WireMessageType::kHandshakeReq, hreq);
  if (!hresp_frame.ok()) return hresp_frame.error();
  if (hresp_frame.value().header.type != net::WireMessageType::kHandshakeResp) {
    return Result<ClientConnection>::Err(ErrorCode::kCorruptedData,
                                         "unexpected handshake response frame");
  }
  auto hresp = net::DecodeHandshakeResp(hresp_frame.value().payload);
  if (!hresp.ok()) return hresp.error();
  conn.server_banner_ = hresp.value().server_banner;

  if (hresp.value().auth_required || !config.username.empty()) {
    const auto areq = net::EncodeAuthReq(net::AuthReqPayload{config.username, config.password});
    auto aresp_frame = conn.SendAndReceive(net::WireMessageType::kAuthReq, areq);
    if (!aresp_frame.ok()) return aresp_frame.error();
    if (aresp_frame.value().header.type != net::WireMessageType::kAuthResp) {
      return Result<ClientConnection>::Err(ErrorCode::kCorruptedData,
                                           "unexpected auth response frame");
    }
    auto aresp = net::DecodeAuthResp(aresp_frame.value().payload);
    if (!aresp.ok()) return aresp.error();
    if (!aresp.value().authenticated) {
      return Result<ClientConnection>::Err(ErrorCode::kInvalidArgument,
                                           "authentication failed: " + aresp.value().message);
    }
    conn.role_ = aresp.value().role;
  }

  return conn;
}

Result<net::QueryResultPayload> ClientConnection::Execute(std::string_view sql) {
  const auto qreq = net::EncodeQueryReq(net::QueryReqPayload{std::string(sql)});
  auto resp = SendAndReceive(net::WireMessageType::kQueryReq, qreq);
  if (!resp.ok()) return resp.error();
  if (resp.value().header.type != net::WireMessageType::kQueryResult) {
    return Result<net::QueryResultPayload>::Err(ErrorCode::kCorruptedData,
                                                "unexpected query response frame");
  }
  return net::DecodeQueryResult(resp.value().payload);
}

Status ClientConnection::Ping() {
  auto resp = SendAndReceive(net::WireMessageType::kPing, {});
  if (!resp.ok()) return Status(resp.error());
  if (resp.value().header.type != net::WireMessageType::kPong) {
    return Status::Err(ErrorCode::kCorruptedData, "expected Pong response");
  }
  return Status::Ok();
}

ClientTransaction::~ClientTransaction() {
  if (conn_ != nullptr && !finished_ && !commit_indeterminate_) {
    (void)conn_->Execute("ROLLBACK;");
  }
}

ClientTransaction::ClientTransaction(ClientTransaction&& other) noexcept
    : conn_(std::exchange(other.conn_, nullptr)),
      finished_(std::exchange(other.finished_, true)),
      commit_indeterminate_(std::exchange(other.commit_indeterminate_, false)) {}

ClientTransaction& ClientTransaction::operator=(ClientTransaction&& other) noexcept {
  if (this != &other) {
    if (conn_ != nullptr && !finished_ && !commit_indeterminate_) {
      (void)conn_->Execute("ROLLBACK;");
    }
    conn_ = std::exchange(other.conn_, nullptr);
    finished_ = std::exchange(other.finished_, true);
    commit_indeterminate_ = std::exchange(other.commit_indeterminate_, false);
  }
  return *this;
}

Result<ClientTransaction> ClientTransaction::Begin(ClientConnection& conn) {
  auto res = conn.Execute("BEGIN;");
  if (!res.ok()) return res.error();
  return ClientTransaction(&conn);
}

Status ClientTransaction::Commit() {
  if (conn_ == nullptr || finished_) {
    return Status::Err(ErrorCode::kInvalidArgument, "transaction is not active");
  }
  auto res = conn_->Execute("COMMIT;");
  if (!res.ok()) {
    if (res.error().code() == ErrorCode::kIoError) {
      commit_indeterminate_ = true;
    }
    finished_ = true;
    return Status(res.error());
  }
  finished_ = true;
  return Status::Ok();
}

Status ClientTransaction::Rollback() {
  if (conn_ == nullptr || finished_) {
    return Status::Err(ErrorCode::kInvalidArgument, "transaction is not active");
  }
  finished_ = true;
  auto res = conn_->Execute("ROLLBACK;");
  if (!res.ok()) return Status(res.error());
  return Status::Ok();
}

Result<net::PrepareRespPayload> ClientConnection::PrepareRaw(std::string_view sql) {
  const auto req = net::EncodePrepareReq(net::PrepareReqPayload{std::string(sql)});
  auto resp = SendAndReceive(net::WireMessageType::kPrepareReq, req);
  if (!resp.ok()) return resp.error();
  if (resp.value().header.type != net::WireMessageType::kPrepareResp) {
    return Result<net::PrepareRespPayload>::Err(ErrorCode::kCorruptedData,
                                                "unexpected prepare response");
  }
  return net::DecodePrepareResp(resp.value().payload);
}

Result<net::QueryResultPayload> ClientConnection::ExecutePreparedRaw(
    std::uint64_t statement_id, std::span<const Value> params) {
  const auto req = net::EncodeExecuteReq(
      net::ExecuteReqPayload{statement_id, std::vector<Value>(params.begin(), params.end())});
  auto resp = SendAndReceive(net::WireMessageType::kExecuteReq, req);
  if (!resp.ok()) return resp.error();
  if (resp.value().header.type != net::WireMessageType::kQueryResult) {
    return Result<net::QueryResultPayload>::Err(ErrorCode::kCorruptedData,
                                                "unexpected execute response");
  }
  return net::DecodeQueryResult(resp.value().payload);
}

Status ClientConnection::ClosePreparedRaw(std::uint64_t statement_id) {
  const auto req = net::EncodeCloseStmtReq(net::CloseStmtReqPayload{statement_id});
  auto resp = SendAndReceive(net::WireMessageType::kCloseStmtReq, req);
  if (!resp.ok()) return Status(resp.error());
  if (resp.value().header.type != net::WireMessageType::kCloseStmtResp) {
    return Status::Err(ErrorCode::kCorruptedData, "unexpected close statement response");
  }
  return Status::Ok();
}

ClientPreparedStatement::~ClientPreparedStatement() { (void)Close(); }

ClientPreparedStatement::ClientPreparedStatement(ClientPreparedStatement&& other) noexcept
    : conn_(std::exchange(other.conn_, nullptr)),
      statement_id_(std::exchange(other.statement_id_, 0)),
      param_count_(std::exchange(other.param_count_, 0)),
      closed_(std::exchange(other.closed_, true)) {}

ClientPreparedStatement& ClientPreparedStatement::operator=(
    ClientPreparedStatement&& other) noexcept {
  if (this != &other) {
    (void)Close();
    conn_ = std::exchange(other.conn_, nullptr);
    statement_id_ = std::exchange(other.statement_id_, 0);
    param_count_ = std::exchange(other.param_count_, 0);
    closed_ = std::exchange(other.closed_, true);
  }
  return *this;
}

Result<ClientPreparedStatement> ClientPreparedStatement::Prepare(ClientConnection& conn,
                                                                 std::string_view sql) {
  auto resp = conn.PrepareRaw(sql);
  if (!resp.ok()) return resp.error();
  ClientPreparedStatement stmt(&conn, resp.value().statement_id, resp.value().param_count);
  stmt.closed_ = false;
  return stmt;
}

Result<net::QueryResultPayload> ClientPreparedStatement::Execute(std::span<const Value> params) {
  if (conn_ == nullptr || closed_) {
    return Result<net::QueryResultPayload>::Err(ErrorCode::kInvalidArgument,
                                                "prepared statement is closed");
  }
  return conn_->ExecutePreparedRaw(statement_id_, params);
}

Status ClientPreparedStatement::Close() {
  if (conn_ == nullptr || closed_) return Status::Ok();
  closed_ = true;
  if (!conn_->IsConnected()) return Status::Ok();
  return conn_->ClosePreparedRaw(statement_id_);
}

Result<std::string> ClientConnection::AdminStats() {
  auto frame = SendAndReceive(net::WireMessageType::kAdminStatsReq, {});
  if (!frame.ok()) return frame.error();
  if (frame.value().header.type != net::WireMessageType::kAdminStatsResp) {
    return Result<std::string>::Err(ErrorCode::kCorruptedData,
                                    "unexpected response to admin stats request");
  }
  auto resp = net::DecodeAdminStatsResp(frame.value().payload);
  if (!resp.ok()) return resp.error();
  return std::move(resp.value().json);
}

}  // namespace reltran::client
