#pragma once

#include "reltran/error.hpp"
#include "reltran/net_socket.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace reltran::net {

using ConnectionId = std::uint64_t;

struct ServerConfig {
  static constexpr std::uint16_t kDefaultPort = 7432;

  std::string bind_address{"127.0.0.1"};
  std::uint16_t port{kDefaultPort};
  bool allow_non_loopback{false};
  bool allow_unauthenticated_local_dev{false};
  std::size_t max_connections{128};
  std::size_t max_input_buffer_bytes{1024ULL * 1024ULL};
  std::size_t max_output_buffer_bytes{4ULL * 1024ULL * 1024ULL};
  std::chrono::milliseconds idle_timeout{30000};
  std::chrono::milliseconds handshake_timeout{5000};
  std::chrono::milliseconds session_lifetime{3600000};
  std::chrono::milliseconds slow_query_threshold{0};
  std::size_t worker_threads{4};
  std::size_t max_work_queue_size{512};
  std::size_t max_control_queue_size{4096};
  std::size_t max_control_queue_bytes{64ULL * 1024ULL * 1024ULL};

  [[nodiscard]] Status Validate() const;
};

struct TcpServerCallbacks {
  /// Called on the I/O thread when new bytes arrive for conn_id.
  /// Handler should consume complete frames by advancing `consumed`.
  /// Return false to close the connection immediately.
  std::function<bool(ConnectionId conn_id,
                     const std::vector<std::byte>& in_buf,
                     std::size_t& consumed)>
      on_data;

  /// Called on the I/O thread when conn_id is closed or disconnected.
  std::function<void(ConnectionId conn_id)> on_disconnect;
};

/// Nonblocking event-driven TCP server (kqueue on macOS, epoll on Linux).
/// Decouples socket I/O from query execution via thread-safe Send/Close queues.
class TcpServer {
 public:
  explicit TcpServer(ServerConfig config, TcpServerCallbacks callbacks = {});
  ~TcpServer();

  TcpServer(const TcpServer&) = delete;
  TcpServer& operator=(const TcpServer&) = delete;

  Status Start();
  void Stop();
  void Wait();

  /// Thread-safe: enqueues outbound bytes for conn_id and wakes the event loop.
  Status Send(ConnectionId conn_id, std::vector<std::byte> data);

  /// Thread-safe: marks conn_id as having completed its handshake (disables handshake timeout).
  void MarkHandshakeComplete(ConnectionId conn_id);

  /// Thread-safe: requests closing conn_id (after draining outbound buffer if drain=true).
  void CloseConnection(ConnectionId conn_id, bool drain = true);

  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::uint16_t BoundPort() const noexcept {
    return bound_port_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::size_t ActiveConnectionCount() const noexcept {
    return active_connections_.load(std::memory_order_acquire);
  }
  [[nodiscard]] std::string PeerAddress(ConnectionId conn_id) const;
  [[nodiscard]] std::uint64_t TotalAcceptedConnections() const noexcept {
    return total_accepted_.load(std::memory_order_acquire);
  }
  [[nodiscard]] const ServerConfig& Config() const noexcept { return config_; }

 private:
  struct Connection {
    ConnectionId id{0};
    SocketHandle socket;
    std::vector<std::byte> in_buf;
    std::vector<std::byte> out_buf;
    std::chrono::steady_clock::time_point connected_at;
    std::chrono::steady_clock::time_point last_activity;
    bool handshake_complete{false};
    bool peer_eof{false};
    bool close_after_write{false};
    bool write_interest{false};
    bool read_paused{false};
  };

  enum class ControlType {
    kSend,
    kClose,
    kMarkHandshake,
  };

  struct ControlCommand {
    ControlType type{ControlType::kSend};
    ConnectionId conn_id{0};
    std::vector<std::byte> data;
    bool drain{true};
  };

  void EventLoop();
  void WakeupEventLoop();
  void DrainWakeupPipe();
  void ProcessControlQueue();
  void AcceptPending();
  void HandleRead(Connection& conn);
  void HandleWrite(Connection& conn);
  void CheckTimeouts();
  void CloseConnImmediate(ConnectionId conn_id);
  void UpdatePollEvents(Connection& conn);

  ServerConfig config_;
  TcpServerCallbacks callbacks_;

  SocketHandle listen_sock_;
  int event_fd_{-1};
  int wakeup_pipe_[2]{-1, -1};

  std::thread io_thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::atomic<std::uint16_t> bound_port_{0};
  std::atomic<std::size_t> active_connections_{0};
  std::atomic<std::uint64_t> total_accepted_{0};
  ConnectionId next_conn_id_{1};

  std::unordered_map<ConnectionId, std::unique_ptr<Connection>> conns_;
  std::unordered_map<int, ConnectionId> fd_to_conn_;
  mutable std::mutex peer_mu_;
  std::unordered_map<ConnectionId, std::string> peer_addrs_;

  std::mutex ctrl_mutex_;
  std::queue<ControlCommand> ctrl_queue_;
  std::size_t ctrl_queue_bytes_{0};
};

}  // namespace reltran::net
