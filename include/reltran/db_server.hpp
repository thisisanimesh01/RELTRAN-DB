#pragma once

#include "reltran/auth.hpp"
#include "reltran/database.hpp"
#include "reltran/tcp_server.hpp"
#include "reltran/wire_protocol.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace reltran::net {

struct ServerMetricsSnapshot {
  std::size_t active_connections{0};
  std::size_t active_sessions{0};
  std::size_t active_requests{0};
  std::size_t queued_requests{0};
  std::uint64_t completed_requests{0};
  std::uint64_t failed_requests{0};
  std::uint64_t rejected_overload{0};
  std::uint64_t auth_failures{0};
  std::uint64_t uptime_ms{0};
  std::uint64_t total_latency_us{0};
  std::uint64_t max_latency_us{0};
  std::uint64_t slow_queries{0};
  std::uint64_t buffer_pool_hits{0};
  std::uint64_t buffer_pool_misses{0};
  std::uint64_t wal_bytes{0};
  std::uint64_t wal_checkpoint_lsn{0};
  std::size_t active_transactions{0};
  std::uint64_t committed_transactions{0};
  std::uint64_t aborted_transactions{0};
  std::uint64_t write_conflicts{0};
  std::uint64_t detected_deadlocks{0};
};

/// Integrates TcpServer and WireProtocol with sql::Database via per-connection
/// independent sql::Session objects and a bounded worker thread pool.
class DatabaseServer {
 public:
  DatabaseServer(std::shared_ptr<sql::Database> db,
                 ServerConfig config,
                 std::shared_ptr<auth::AuthManager> auth_mgr = nullptr);
  ~DatabaseServer();

  DatabaseServer(const DatabaseServer&) = delete;
  DatabaseServer& operator=(const DatabaseServer&) = delete;

  Status Start();
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept { return tcp_server_.IsRunning(); }
  [[nodiscard]] std::uint16_t BoundPort() const noexcept { return tcp_server_.BoundPort(); }
  [[nodiscard]] ServerMetricsSnapshot Metrics() const noexcept;

 private:
  struct ClientSession {
    ConnectionId conn_id{0};
    std::unique_ptr<sql::Session> sql_session;
    std::mutex mu;
    std::deque<WireFrame> pending_frames;
    bool worker_scheduled{false};
    bool handshake_done{false};
    bool authenticated{false};
    auth::UserRole role{auth::UserRole::kReadOnly};
    std::string username;
    std::chrono::steady_clock::time_point auth_time{};
    std::atomic<bool> disconnected{false};
  };

  bool HandleConnectionData(ConnectionId conn_id,
                            const std::vector<std::byte>& in_buf,
                            std::size_t& consumed);
  void HandleConnectionDisconnect(ConnectionId conn_id);
  void WorkerLoop();
  void ProcessSessionFrame(const std::shared_ptr<ClientSession>& session, const WireFrame& frame);
  [[nodiscard]] bool AuthorizeSession(const std::shared_ptr<ClientSession>& session,
                                      ConnectionId cid,
                                      std::uint64_t req_id,
                                      bool require_admin,
                                      auth::UserRole& effective_role);
  void RecordRequestLatency(std::chrono::steady_clock::time_point start,
                            std::uint64_t req_id,
                            std::string_view kind);
  void SendError(ConnectionId conn_id, std::uint64_t req_id, ErrorCode code, std::string_view msg);
  void SendFrame(ConnectionId conn_id,
                 WireMessageType type,
                 std::uint64_t req_id,
                 std::span<const std::byte> payload);

  std::shared_ptr<sql::Database> db_;
  ServerConfig config_;
  std::shared_ptr<auth::AuthManager> auth_mgr_;
  FrameDecoder decoder_;
  TcpServer tcp_server_;

  std::mutex sessions_mu_;
  std::unordered_map<ConnectionId, std::shared_ptr<ClientSession>> sessions_;

  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::deque<std::shared_ptr<ClientSession>> work_queue_;
  std::vector<std::thread> workers_;
  std::atomic<bool> stopping_{false};

  std::atomic<std::size_t> active_requests_{0};
  std::atomic<std::uint64_t> completed_requests_{0};
  std::atomic<std::uint64_t> failed_requests_{0};
  std::atomic<std::uint64_t> rejected_overload_{0};
  std::atomic<std::uint64_t> total_latency_us_{0};
  std::atomic<std::uint64_t> max_latency_us_{0};
  std::atomic<std::uint64_t> slow_queries_{0};
  std::chrono::steady_clock::time_point start_time_{std::chrono::steady_clock::now()};
};

}  // namespace reltran::net
