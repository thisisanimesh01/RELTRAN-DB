#include "reltran/db_server.hpp"

#include "reltran/version.hpp"

#include <iostream>
#include <sstream>
#include <utility>

namespace reltran::net {

namespace {
constexpr std::size_t kMaxPendingPerSession = 64U;
}  // namespace

DatabaseServer::DatabaseServer(std::shared_ptr<sql::Database> db,
                               ServerConfig config,
                               std::shared_ptr<auth::AuthManager> auth_mgr)
    : db_(std::move(db)),
      config_(std::move(config)),
      auth_mgr_(std::move(auth_mgr)),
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
  start_time_ = std::chrono::steady_clock::now();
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
  snap.auth_failures = auth_mgr_ != nullptr ? auth_mgr_->FailedAuthCount() : 0U;
  const auto uptime = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start_time_);
  snap.uptime_ms = uptime.count() > 0 ? static_cast<std::uint64_t>(uptime.count()) : 0U;
  snap.total_latency_us = total_latency_us_.load(std::memory_order_acquire);
  snap.max_latency_us = max_latency_us_.load(std::memory_order_acquire);
  snap.slow_queries = slow_queries_.load(std::memory_order_acquire);
  if (db_ != nullptr && !db_->IsClosed()) {
    const auto db_stats = db_->GetStats();
    snap.active_transactions = db_stats.active_transactions;
    snap.committed_transactions = db_stats.committed_transactions;
    snap.aborted_transactions = db_stats.aborted_transactions;
    snap.write_conflicts = db_stats.write_conflicts;
    snap.detected_deadlocks = db_stats.detected_deadlocks;
    const auto& eng = db_->Engine();
    snap.buffer_pool_hits = eng.BufferPool().HitCount();
    snap.buffer_pool_misses = eng.BufferPool().MissCount();
    if (eng.Wal() != nullptr) {
      snap.wal_bytes = eng.Wal()->FileSizeBytes();
      snap.wal_checkpoint_lsn = eng.Wal()->CheckpointLsn().value();
    }
  }
  return snap;
}

void DatabaseServer::RecordRequestLatency(std::chrono::steady_clock::time_point start,
                                          std::uint64_t req_id,
                                          std::string_view kind) {
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - start);
  const std::uint64_t us = elapsed.count() > 0 ? static_cast<std::uint64_t>(elapsed.count()) : 0U;
  total_latency_us_.fetch_add(us, std::memory_order_relaxed);
  std::uint64_t cur_max = max_latency_us_.load(std::memory_order_relaxed);
  while (us > cur_max &&
         !max_latency_us_.compare_exchange_weak(cur_max, us, std::memory_order_relaxed)) {
  }
  if (config_.slow_query_threshold.count() > 0 &&
      us >= static_cast<std::uint64_t>(config_.slow_query_threshold.count()) * 1000ULL) {
    slow_queries_.fetch_add(1, std::memory_order_relaxed);
    std::cerr << "[SLOW_QUERY] req_id=" << req_id << " kind=" << kind
              << " elapsed_ms=" << (static_cast<double>(us) / 1000.0) << '\n';
  }
}

void DatabaseServer::SendFrame(ConnectionId conn_id,
                               WireMessageType type,
                               std::uint64_t req_id,
                               std::span<const std::byte> payload) {
  auto enc = EncodeFrame(type, req_id, payload);
  if (!enc.ok()) {
    failed_requests_.fetch_add(1, std::memory_order_relaxed);
    tcp_server_.CloseConnection(conn_id, false);
    return;
  }
  if (!tcp_server_.Send(conn_id, std::move(enc.value())).ok()) {
    failed_requests_.fetch_add(1, std::memory_order_relaxed);
    tcp_server_.CloseConnection(conn_id, false);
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

    if (stopping_.load(std::memory_order_acquire) ||
        session->disconnected.load(std::memory_order_acquire)) {
      std::lock_guard<std::mutex> slk(session->mu);
      session->pending_frames.clear();
      session->worker_scheduled = false;
      continue;
    }

    WireFrame frame;
    {
      std::lock_guard<std::mutex> slk(session->mu);
      if (session->pending_frames.empty()) {
        session->worker_scheduled = false;
        continue;
      }
      frame = std::move(session->pending_frames.front());
      session->pending_frames.pop_front();
    }

    active_requests_.fetch_add(1, std::memory_order_relaxed);
    ProcessSessionFrame(session, frame);
    active_requests_.fetch_sub(1, std::memory_order_relaxed);

    bool requeue = false;
    {
      std::lock_guard<std::mutex> slk(session->mu);
      if (stopping_.load(std::memory_order_acquire) ||
          session->disconnected.load(std::memory_order_acquire)) {
        session->pending_frames.clear();
        session->worker_scheduled = false;
      } else if (!session->pending_frames.empty()) {
        std::lock_guard<std::mutex> qlk(queue_mu_);
        work_queue_.push_back(std::move(session));
        requeue = true;
      } else {
        session->worker_scheduled = false;
      }
    }
    if (requeue) {
      queue_cv_.notify_one();
    }
  }
}

bool DatabaseServer::AuthorizeSession(const std::shared_ptr<ClientSession>& session,
                                      ConnectionId cid,
                                      std::uint64_t req_id,
                                      bool require_admin,
                                      auth::UserRole& effective_role) {
  auto terminate_session = [&](std::string_view msg) {
    session->authenticated = false;
    session->username.clear();
    session->role = auth::UserRole::kReadOnly;
    session->sql_session.reset();
    session->disconnected.store(true, std::memory_order_release);
    failed_requests_.fetch_add(1, std::memory_order_relaxed);
    SendError(cid, req_id, ErrorCode::kInvalidArgument, msg);
    tcp_server_.CloseConnection(cid, true);
  };

  if (!session->authenticated && !config_.allow_unauthenticated_local_dev) {
    failed_requests_.fetch_add(1, std::memory_order_relaxed);
    SendError(cid, req_id, ErrorCode::kInvalidArgument, "authentication required");
    return false;
  }
  if (session->authenticated && config_.session_lifetime.count() > 0 &&
      (std::chrono::steady_clock::now() - session->auth_time) > config_.session_lifetime) {
    terminate_session("session expired; connection closing");
    return false;
  }
  if (session->authenticated && auth_mgr_ != nullptr) {
    const auto live_role = auth_mgr_->GetUserRole(session->username);
    if (!live_role.has_value()) {
      terminate_session("user account revoked; connection closing");
      return false;
    }
    session->role = *live_role;
  }
  effective_role = session->authenticated ? session->role : auth::UserRole::kAdmin;
  if (require_admin && effective_role != auth::UserRole::kAdmin) {
    failed_requests_.fetch_add(1, std::memory_order_relaxed);
    SendError(cid, req_id, ErrorCode::kInvalidArgument, "permission denied: admin role required");
    return false;
  }
  if (db_->IsFailedClosed()) {
    failed_requests_.fetch_add(1, std::memory_order_relaxed);
    SendError(cid, req_id, ErrorCode::kIoError, "database is in fail-closed state");
    return false;
  }
  return true;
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

  if (frame.header.type == WireMessageType::kAuthReq) {
    if (session->authenticated) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid,
                req_id,
                ErrorCode::kInvalidArgument,
                "reauthentication not permitted; open a new connection to switch identity");
      return;
    }
    auto areq = DecodeAuthReq(frame.payload);
    if (!areq.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, areq.error().code(), areq.error().message());
      return;
    }
    if (auth_mgr_ == nullptr) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      const auto resp = EncodeAuthResp(
          AuthRespPayload{false, "", "authentication store not configured on server"});
      SendFrame(cid, WireMessageType::kAuthResp, req_id, resp);
      return;
    }
    auto auth_res = auth_mgr_->Authenticate(
        areq.value().username, areq.value().password, tcp_server_.PeerAddress(cid));
    if (!auth_res.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      const auto resp =
          EncodeAuthResp(AuthRespPayload{false, "", auth_res.error().message()});
      SendFrame(cid, WireMessageType::kAuthResp, req_id, resp);
      return;
    }
    session->authenticated = true;
    session->role = auth_res.value();
    session->username = areq.value().username;
    session->auth_time = std::chrono::steady_clock::now();
    const auto resp = EncodeAuthResp(AuthRespPayload{
        true, std::string(auth::RoleToString(session->role)), "authenticated"});
    SendFrame(cid, WireMessageType::kAuthResp, req_id, resp);
    completed_requests_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  if (frame.header.type == WireMessageType::kQueryReq) {
    auth::UserRole effective_role = auth::UserRole::kReadOnly;
    if (!AuthorizeSession(session, cid, req_id, false, effective_role)) {
      return;
    }
    auto qreq = DecodeQueryReq(frame.payload);
    if (!qreq.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, qreq.error().code(), qreq.error().message());
      return;
    }

    const auto req_start = std::chrono::steady_clock::now();
    auto exec_res = session->sql_session->ExecuteScriptAuthorized(
        qreq.value().sql, [effective_role](const sql::BoundStatement& bound) {
          return auth::AuthorizeBoundStatement(effective_role, bound);
        });
    RecordRequestLatency(req_start, req_id, "query");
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

  if (frame.header.type == WireMessageType::kPrepareReq ||
      frame.header.type == WireMessageType::kExecuteReq ||
      frame.header.type == WireMessageType::kCloseStmtReq) {
    auth::UserRole effective_role = auth::UserRole::kReadOnly;
    if (!AuthorizeSession(session, cid, req_id, false, effective_role)) {
      return;
    }

    if (frame.header.type == WireMessageType::kPrepareReq) {
      auto preq = DecodePrepareReq(frame.payload);
      if (!preq.ok()) {
        failed_requests_.fetch_add(1, std::memory_order_relaxed);
        SendError(cid, req_id, preq.error().code(), preq.error().message());
        return;
      }
      auto pres = session->sql_session->Prepare(preq.value().sql);
      if (!pres.ok()) {
        failed_requests_.fetch_add(1, std::memory_order_relaxed);
        SendError(cid, req_id, pres.error().code(), pres.error().message());
        return;
      }
      const auto resp = EncodePrepareResp(PrepareRespPayload{
          pres.value().statement_id,
          static_cast<std::uint32_t>(pres.value().param_count),
          {}});
      SendFrame(cid, WireMessageType::kPrepareResp, req_id, resp);
      completed_requests_.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    if (frame.header.type == WireMessageType::kExecuteReq) {
      auto ereq = DecodeExecuteReq(frame.payload);
      if (!ereq.ok()) {
        failed_requests_.fetch_add(1, std::memory_order_relaxed);
        SendError(cid, req_id, ereq.error().code(), ereq.error().message());
        return;
      }
      const auto req_start = std::chrono::steady_clock::now();
      auto exec_res = session->sql_session->ExecutePrepared(
          ereq.value().statement_id,
          ereq.value().params,
          [effective_role](const sql::BoundStatement& bound) {
            return auth::AuthorizeBoundStatement(effective_role, bound);
          });
      RecordRequestLatency(req_start, req_id, "prepared");
      if (!exec_res.ok()) {
        failed_requests_.fetch_add(1, std::memory_order_relaxed);
        SendError(cid, req_id, exec_res.error().code(), exec_res.error().message());
        return;
      }
      QueryResultPayload qr;
      qr.column_names = std::move(exec_res.value().column_names);
      qr.rows = std::move(exec_res.value().rows);
      qr.affected_rows = exec_res.value().affected_rows;
      qr.message = std::move(exec_res.value().message);
      qr.explain_text = std::move(exec_res.value().explain_text);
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

    auto creq = DecodeCloseStmtReq(frame.payload);
    if (!creq.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, creq.error().code(), creq.error().message());
      return;
    }
    const Status cs = session->sql_session->ClosePrepared(creq.value().statement_id);
    if (!cs.ok()) {
      failed_requests_.fetch_add(1, std::memory_order_relaxed);
      SendError(cid, req_id, cs.error().code(), cs.error().message());
      return;
    }
    SendFrame(cid, WireMessageType::kCloseStmtResp, req_id, {});
    completed_requests_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  if (frame.header.type == WireMessageType::kAdminStatsReq) {
    auth::UserRole effective_role = auth::UserRole::kReadOnly;
    if (!AuthorizeSession(session, cid, req_id, true, effective_role)) {
      return;
    }
    const auto m = Metrics();
    std::ostringstream oss;
    oss << "{\"uptime_ms\":" << m.uptime_ms
        << ",\"active_connections\":" << m.active_connections
        << ",\"active_sessions\":" << m.active_sessions
        << ",\"active_requests\":" << m.active_requests
        << ",\"queued_requests\":" << m.queued_requests
        << ",\"completed_requests\":" << m.completed_requests
        << ",\"failed_requests\":" << m.failed_requests
        << ",\"rejected_overload\":" << m.rejected_overload
        << ",\"auth_failures\":" << m.auth_failures
        << ",\"total_latency_us\":" << m.total_latency_us
        << ",\"max_latency_us\":" << m.max_latency_us
        << ",\"slow_queries\":" << m.slow_queries
        << ",\"buffer_pool_hits\":" << m.buffer_pool_hits
        << ",\"buffer_pool_misses\":" << m.buffer_pool_misses
        << ",\"wal_bytes\":" << m.wal_bytes
        << ",\"wal_checkpoint_lsn\":" << m.wal_checkpoint_lsn
        << ",\"active_transactions\":" << m.active_transactions
        << ",\"committed_transactions\":" << m.committed_transactions
        << ",\"aborted_transactions\":" << m.aborted_transactions
        << ",\"write_conflicts\":" << m.write_conflicts
        << ",\"detected_deadlocks\":" << m.detected_deadlocks << "}";
    const auto resp = EncodeAdminStatsResp(AdminStatsRespPayload{oss.str()});
    SendFrame(cid, WireMessageType::kAdminStatsResp, req_id, resp);
    completed_requests_.fetch_add(1, std::memory_order_relaxed);
    return;
  }

  failed_requests_.fetch_add(1, std::memory_order_relaxed);
  SendError(cid, req_id, ErrorCode::kInvalidArgument, "unsupported wire message in current state");
}

}  // namespace reltran::net
