#include "reltran/db_server.hpp"

#include "reltran/version.hpp"

#include <utility>

namespace reltran::net {

namespace {
constexpr std::size_t kMaxPendingPerSession = 64U;
}  // namespace

DatabaseServer::DatabaseServer(std::shared_ptr<sql::Database> db, ServerConfig config)
    : db_(std::move(db)),
      config_(std::move(config)),
      decoder_(static_cast<std::uint32_t>(config_.max_input_buffer_bytes)),
      tcp_server_(
          config_,
          TcpServerCallbacks{
              [this](ConnectionId cid, const std::vector<std::byte>& in, std::size_t& consumed) {
                return HandleConnectionData(cid, in, consumed);
              },
              [this](ConnectionId cid) { HandleConnectionDisconnect(cid); },
          }) {}

DatabaseServer::~DatabaseServer() { Stop(); }

Status DatabaseServer::Start() {
  if (db_ == nullptr || db_->IsClosed()) {
    return Status::Err(ErrorCode::kInvalidArgument, "database is null or closed");
  }
  if (const Status vs = config_.Validate(); !vs.ok()) {
    return vs;
  }

  stopping_.store(false, std::memory_order_release);
  workers_.reserve(config_.worker_threads);
  for (std::size_t i = 0; i < config_.worker_threads; ++i) {
    workers_.emplace_back(&DatabaseServer::WorkerLoop, this);
  }

  const Status ts = tcp_server_.Start();
  if (!ts.ok()) {
    Stop();
    return ts;
  }
  return Status::Ok();
}

void DatabaseServer::Stop() {
  if (stopping_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  tcp_server_.Stop();
  tcp_server_.Wait();

  {
    std::lock_guard<std::mutex> lk(queue_mu_);
    work_queue_.clear();
  }
  queue_cv_.notify_all();
  for (auto& w : workers_) {
    if (w.joinable()) w.join();
  }
  workers_.clear();

  std::lock_guard<std::mutex> slk(sessions_mu_);
  sessions_.clear();
}

ServerMetricsSnapshot DatabaseServer::Metrics() const noexcept {
  ServerMetricsSnapshot snap;
  snap.active_connections = tcp_server_.ActiveConnectionCount();
  {
    std::lock_guard<std::mutex> slk(const_cast<std::mutex&>(sessions_mu_));
    snap.active_sessions = sessions_.size();
  }
  {
    std::lock_guard<std::mutex> qlk(const_cast<std::mutex&>(queue_mu_));
    snap.queued_requests = work_queue_.size();
  }
  snap.active_requests = active_requests_.load(std::memory_order_acquire);
  snap.completed_requests = completed_requests_.load(std::memory_order_acquire);
  snap.failed_requests = failed_requests_.load(std::memory_order_acquire);
  snap.rejected_overload = rejected_overload_.load(std::memory_order_acquire);
  return snap;
}

void DatabaseServer::SendFrame(ConnectionId conn_id,
                               WireMessageType type,
                               std::uint64_t req_id,
                               std::span<const std::byte> payload) {
  auto enc = EncodeFrame(type, req_id, payload);
  if (enc.ok()) {
    (void)tcp_server_.Send(conn_id, std::move(enc.value()));
  }
}

void DatabaseServer::SendError(ConnectionId conn_id,
                               std::uint64_t req_id,
                               ErrorCode code,
                               std::string_view msg) {
  const auto payload = EncodeErrorResp(ErrorRespPayload{code, std::string(msg)});
  SendFrame(conn_id, WireMessageType::kErrorResp, req_id, payload);
}

bool DatabaseServer::HandleConnectionData(ConnectionId conn_id,
                                          const std::vector<std::byte>& in_buf,
                                          std::size_t& consumed) {
  std::shared_ptr<ClientSession> session;
  {
    std::lock_guard<std::mutex> lk(sessions_mu_);
    auto it = sessions_.find(conn_id);
    if (it == sessions_.end()) {
      session = std::make_shared<ClientSession>();
      session->conn_id = conn_id;
      session->sql_session = db_->CreateSession();
      sessions_.emplace(conn_id, session);
    } else {
      session = it->second;
    }
  }

  std::size_t off = 0;
  while (off < in_buf.size()) {
    const auto step = decoder_.DecodeOne(std::span<const std::byte>(in_buf).subspan(off));
    if (step.status == FrameDecoder::DecodeStatus::kNeedMoreData) {
      break;
    }
    if (step.status == FrameDecoder::DecodeStatus::kError) {
      SendError(conn_id, 0, step.error.code(), step.error.message());
      consumed = off;
      return false;
    }
    off += step.consumed;
    const WireFrame& frame = step.frame;

    if (frame.header.type == WireMessageType::kPing) {
      SendFrame(conn_id, WireMessageType::kPong, frame.header.request_id, {});
      continue;
    }
    if (frame.header.type == WireMessageType::kDisconnect) {
      consumed = off;
      return false;
    }

    bool schedule_now = false;
    {
      std::lock_guard<std::mutex> slk(session->mu);
      if (session->pending_frames.size() >= kMaxPendingPerSession) {
        rejected_overload_.fetch_add(1, std::memory_order_relaxed);
        SendError(conn_id,
                  frame.header.request_id,
                  ErrorCode::kResourceExhausted,
                  "connection pending request limit exceeded");
        continue;
      }
      if (!session->worker_scheduled) {
        std::lock_guard<std::mutex> qlk(queue_mu_);
        if (work_queue_.size() >= config_.max_work_queue_size) {
          rejected_overload_.fetch_add(1, std::memory_order_relaxed);
          SendError(conn_id,
                    frame.header.request_id,
                    ErrorCode::kResourceExhausted,
                    "server busy: worker queue saturated");
          continue;
        }
        session->pending_frames.push_back(frame);
        session->worker_scheduled = true;
        work_queue_.push_back(session);
        schedule_now = true;
      } else {
        session->pending_frames.push_back(frame);
      }
    }
    if (schedule_now) {
      queue_cv_.notify_one();
    }
  }
  consumed = off;
  return true;
}

void DatabaseServer::HandleConnectionDisconnect(ConnectionId conn_id) {
  std::lock_guard<std::mutex> lk(sessions_mu_);
  auto it = sessions_.find(conn_id);
  if (it != sessions_.end()) {
    it->second->disconnected.store(true, std::memory_order_release);
    sessions_.erase(it);
  }
}

void DatabaseServer::WorkerLoop() {
  while (true) {
    std::shared_ptr<ClientSession> session;
    {
      std::unique_lock<std::mutex> lk(queue_mu_);
      queue_cv_.wait(lk, [&]() {
        return stopping_.load(std::memory_order_acquire) || !work_queue_.empty();
      });
      if (stopping_.load(std::memory_order_acquire) && work_queue_.empty()) {
        return;
      }
      session = std::move(work_queue_.front());
      work_queue_.pop_front();
    }

    while (true) {
      if (stopping_.load(std::memory_order_acquire) ||
          session->disconnected.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> slk(session->mu);
        session->pending_frames.clear();
        session->worker_scheduled = false;
        break;
      }

      WireFrame frame;
      {
        std::lock_guard<std::mutex> slk(session->mu);
        if (session->pending_frames.empty()) {
          session->worker_scheduled = false;
          break;
        }
        frame = std::move(session->pending_frames.front());
        session->pending_frames.pop_front();
      }

      active_requests_.fetch_add(1, std::memory_order_relaxed);
      ProcessSessionFrame(session, frame);
      active_requests_.fetch_sub(1, std::memory_order_relaxed);
    }
  }
}

void DatabaseServer::ProcessSessionFrame(const std::shared_ptr<ClientSession>& session,
                                         const WireFrame& frame) {
  const std::uint64_t req_id = frame.header.request_id;
  const ConnectionId cid = session->conn_id;

  if (frame.header.type == WireMessageType::kHandshakeReq) {
    auto hreq = DecodeHandshakeReq(frame.payload);
    if (!hreq.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, hreq.error().code(), hreq.error().message());
      return;
    }
    if (hreq.value().min_version > kWireProtocolVersion ||
        hreq.value().max_version < kWireProtocolVersion) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, ErrorCode::kUnsupportedVersion, "incompatible protocol version");
      return;
    }
    session->handshake_done = true;
    tcp_server_.MarkHandshakeComplete(cid);
    const auto resp = EncodeHandshakeResp(
        HandshakeRespPayload{kWireProtocolVersion,
                             !config_.allow_unauthenticated_local_dev,
                             BannerString()});
    SendFrame(cid, WireMessageType::kHandshakeResp, req_id, resp);
    completed_requests_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  if (!session->handshake_done) {
    failed_requests_.fetch_add(1, std::memory_order_relaxed);
    SendError(cid, req_id, ErrorCode::kInvalidArgument, "handshake required before requests");
    return;
  }

  if (frame.header.type == WireMessageType::kQueryReq) {
    if (!session->authenticated && !config_.allow_unauthenticated_local_dev) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid,
                req_id,
                ErrorCode::kInvalidArgument,
                "authentication required (or enable --allow-unauthenticated-local-dev)");
      return;
    }
    if (db_->IsFailedClosed()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, ErrorCode::kIoError, "database is in fail-closed state");
      return;
    }
    auto qreq = DecodeQueryReq(frame.payload);
    if (!qreq.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, qreq.error().code(), qreq.error().message());
      return;
    }

    auto exec_res = session->sql_session->ExecuteScript(qreq.value().sql);
    if (!exec_res.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, exec_res.error().code(), exec_res.error().message());
      return;
    }

    if (session->disconnected.load(std::memory_order_acquire)) {
      return;
    }

    QueryResultPayload qr;
    if (!exec_res.value().empty()) {
      const auto& last = exec_res.value().back();
      qr.column_names = last.column_names;
      qr.rows = last.rows;
      qr.affected_rows = last.affected_rows;
      qr.message = last.message;
      qr.explain_text = last.explain_text;
    }
    auto enc = EncodeQueryResult(qr);
    if (!enc.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, enc.error().code(), enc.error().message());
      return;
    }
    SendFrame(cid, WireMessageType::kQueryResult, req_id, enc.value());
    completed_requests_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  failed_requests_.fetch_add(1, std::memory_order_relaxed);
  SendError(cid, req_id, ErrorCode::kInvalidArgument, "unsupported wire message in current state");
}

}  // namespace reltran::net
