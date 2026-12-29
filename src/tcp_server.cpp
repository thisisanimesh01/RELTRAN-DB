#include "reltran/tcp_server.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(__APPLE__) || defined(__FreeBSD__)
#define RELTRAN_USE_KQUEUE 1
#include <sys/event.h>
#include <sys/time.h>
#elif defined(__linux__)
#define RELTRAN_USE_EPOLL 1
#include <sys/epoll.h>
#else
#error "Unsupported platform for TcpServer event loop"
#endif

namespace reltran::net {

Status ServerConfig::Validate() const {
  if (bind_address.empty()) {
    return Status::Err(ErrorCode::kInvalidArgument, "bind_address must not be empty");
  }
  if (!IsLoopbackAddress(bind_address)) {
    return Status::Err(
        ErrorCode::kInvalidArgument,
        "non-loopback bind_address rejected: TLS is not enabled, loopback-only enforced");
  }
  if (max_connections == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "max_connections must be > 0");
  }
  if (max_input_buffer_bytes < 64) {
    return Status::Err(ErrorCode::kInvalidArgument, "max_input_buffer_bytes too small");
  }
  if (max_output_buffer_bytes < 64) {
    return Status::Err(ErrorCode::kInvalidArgument, "max_output_buffer_bytes too small");
  }
  if (worker_threads == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "worker_threads must be > 0");
  }
  if (max_work_queue_size == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "max_work_queue_size must be > 0");
  }
  return Status::Ok();
}

TcpServer::TcpServer(ServerConfig config, TcpServerCallbacks callbacks)
    : config_(std::move(config)), callbacks_(std::move(callbacks)) {}

TcpServer::~TcpServer() {
  Stop();
  Wait();
}

Status TcpServer::Start() {
  if (running_.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kInvalidArgument, "server is already running");
  }
  if (const Status vs = config_.Validate(); !vs.ok()) {
    return vs;
  }

  auto ls_res = SocketHandle::ListenTcp(config_.bind_address, config_.port);
  if (!ls_res.ok()) {
    return Status(ls_res.error());
  }
  auto port_res = ls_res.value().LocalPort();
  if (!port_res.ok()) {
    return Status(port_res.error());
  }

  if (::pipe(wakeup_pipe_) != 0) {
    return Status::Err(ErrorCode::kIoError,
                       std::string("pipe() failed: ") + std::strerror(errno));
  }
  (void)SetNonBlocking(wakeup_pipe_[0]);
  (void)SetNonBlocking(wakeup_pipe_[1]);

#if defined(RELTRAN_USE_KQUEUE)
  event_fd_ = ::kqueue();
#elif defined(RELTRAN_USE_EPOLL)
  event_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
#endif
  if (event_fd_ < 0) {
    ::close(wakeup_pipe_[0]);
    ::close(wakeup_pipe_[1]);
    wakeup_pipe_[0] = wakeup_pipe_[1] = -1;
    return Status::Err(ErrorCode::kIoError, "failed to create event loop fd");
  }

  listen_sock_ = std::move(ls_res.value());
  bound_port_.store(port_res.value(), std::memory_order_release);

#if defined(RELTRAN_USE_KQUEUE)
  struct kevent ev[2];
  EV_SET(&ev[0], listen_sock_.Fd(), EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
  EV_SET(&ev[1], wakeup_pipe_[0], EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
  if (::kevent(event_fd_, ev, 2, nullptr, 0, nullptr) < 0) {
    listen_sock_.Close();
    ::close(event_fd_);
    ::close(wakeup_pipe_[0]);
    ::close(wakeup_pipe_[1]);
    event_fd_ = wakeup_pipe_[0] = wakeup_pipe_[1] = -1;
    return Status::Err(ErrorCode::kIoError, "kevent registration failed");
  }
#elif defined(RELTRAN_USE_EPOLL)
  epoll_event ev_listen{};
  ev_listen.events = EPOLLIN;
  ev_listen.data.fd = listen_sock_.Fd();
  epoll_event ev_wake{};
  ev_wake.events = EPOLLIN;
  ev_wake.data.fd = wakeup_pipe_[0];
  if (::epoll_ctl(event_fd_, EPOLL_CTL_ADD, listen_sock_.Fd(), &ev_listen) != 0 ||
      ::epoll_ctl(event_fd_, EPOLL_CTL_ADD, wakeup_pipe_[0], &ev_wake) != 0) {
    listen_sock_.Close();
    ::close(event_fd_);
    ::close(wakeup_pipe_[0]);
    ::close(wakeup_pipe_[1]);
    event_fd_ = wakeup_pipe_[0] = wakeup_pipe_[1] = -1;
    return Status::Err(ErrorCode::kIoError, "epoll_ctl registration failed");
  }
#endif

  stop_requested_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);
  io_thread_ = std::thread(&TcpServer::EventLoop, this);
  return Status::Ok();
}

void TcpServer::Stop() {
  stop_requested_.store(true, std::memory_order_release);
  WakeupEventLoop();
}

void TcpServer::Wait() {
  if (io_thread_.joinable()) {
    io_thread_.join();
  }
  std::lock_guard<std::mutex> lk(ctrl_mutex_);
  if (wakeup_pipe_[0] >= 0) {
    ::close(wakeup_pipe_[0]);
    wakeup_pipe_[0] = -1;
  }
  if (wakeup_pipe_[1] >= 0) {
    ::close(wakeup_pipe_[1]);
    wakeup_pipe_[1] = -1;
  }
}

Status TcpServer::Send(ConnectionId conn_id, std::vector<std::byte> data) {
  if (!running_.load(std::memory_order_acquire)) {
    return Status::Err(ErrorCode::kInvalidArgument, "server is not running");
  }
  if (data.size() > config_.max_output_buffer_bytes) {
    return Status::Err(ErrorCode::kResourceExhausted,
                       "response exceeds per-connection output buffer limit");
  }
  {
    std::lock_guard<std::mutex> lk(ctrl_mutex_);
    if (ctrl_queue_.size() >= config_.max_control_queue_size ||
        ctrl_queue_bytes_ + data.size() > config_.max_control_queue_bytes) {
      return Status::Err(ErrorCode::kResourceExhausted, "server control queue saturated");
    }
    ctrl_queue_bytes_ += data.size();
    ctrl_queue_.push(ControlCommand{ControlType::kSend, conn_id, std::move(data), true});
  }
  WakeupEventLoop();
  return Status::Ok();
}

std::string TcpServer::PeerAddress(ConnectionId conn_id) const {
  std::lock_guard<std::mutex> lk(peer_mu_);
  auto it = peer_addrs_.find(conn_id);
  return it != peer_addrs_.end() ? it->second : std::string("unknown");
}

void TcpServer::MarkHandshakeComplete(ConnectionId conn_id) {
  if (!running_.load(std::memory_order_acquire)) return;
  {
    std::lock_guard<std::mutex> lk(ctrl_mutex_);
    if (ctrl_queue_.size() >= config_.max_control_queue_size) {
      return;
    }
    ctrl_queue_.push(ControlCommand{ControlType::kMarkHandshake, conn_id, {}, false});
  }
  WakeupEventLoop();
}

void TcpServer::CloseConnection(ConnectionId conn_id, bool drain) {
  if (!running_.load(std::memory_order_acquire)) return;
  {
    std::lock_guard<std::mutex> lk(ctrl_mutex_);
    ctrl_queue_.push(ControlCommand{ControlType::kClose, conn_id, {}, drain});
  }
  WakeupEventLoop();
}

void TcpServer::WakeupEventLoop() {
  std::lock_guard<std::mutex> lk(ctrl_mutex_);
  if (wakeup_pipe_[1] >= 0) {
    const char byte = 1;
    const ssize_t n = ::write(wakeup_pipe_[1], &byte, 1);
    (void)n;
  }
}

void TcpServer::DrainWakeupPipe() {
  char buf[64];
  while (::read(wakeup_pipe_[0], buf, sizeof(buf)) > 0) {
  }
}

void TcpServer::ProcessControlQueue() {
  std::queue<ControlCommand> local;
  {
    std::lock_guard<std::mutex> lk(ctrl_mutex_);
    std::swap(local, ctrl_queue_);
    ctrl_queue_bytes_ = 0;
  }
  while (!local.empty()) {
    ControlCommand cmd = std::move(local.front());
    local.pop();
    auto it = conns_.find(cmd.conn_id);
    if (it == conns_.end()) continue;
    Connection& conn = *it->second;

    if (cmd.type == ControlType::kMarkHandshake) {
      conn.handshake_complete = true;
      continue;
    }
    if (cmd.type == ControlType::kClose) {
      if (!cmd.drain || conn.out_buf.empty()) {
        CloseConnImmediate(conn.id);
      } else {
        conn.close_after_write = true;
        UpdatePollEvents(conn);
      }
      continue;
    }
    if (cmd.type == ControlType::kSend) {
      if (conn.out_buf.size() + cmd.data.size() > config_.max_output_buffer_bytes) {
        CloseConnImmediate(conn.id);
        continue;
      }
      conn.out_buf.insert(conn.out_buf.end(), cmd.data.begin(), cmd.data.end());
      HandleWrite(conn);
    }
  }
}

void TcpServer::AcceptPending() {
  while (true) {
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    const int client_fd = ::accept(listen_sock_.Fd(), reinterpret_cast<sockaddr*>(&ss), &len);
    if (client_fd < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      break;
    }
    SocketHandle client_sock(client_fd);
    if (conns_.size() >= config_.max_connections) {
      // Reject excess connections immediately.
      continue;
    }
    if (!SetNonBlocking(client_fd).ok()) {
      continue;
    }
    (void)SetTcpNoDelay(client_fd);

    const ConnectionId cid = next_conn_id_++;
    auto conn = std::make_unique<Connection>();
    conn->id = cid;
    conn->socket = std::move(client_sock);
    conn->connected_at = std::chrono::steady_clock::now();
    conn->last_activity = conn->connected_at;

#if defined(RELTRAN_USE_KQUEUE)
    struct kevent ev;
    EV_SET(&ev, client_fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, nullptr);
    if (::kevent(event_fd_, &ev, 1, nullptr, 0, nullptr) < 0) {
      continue;
    }
#elif defined(RELTRAN_USE_EPOLL)
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLRDHUP;
    ev.data.fd = client_fd;
    if (::epoll_ctl(event_fd_, EPOLL_CTL_ADD, client_fd, &ev) != 0) {
      continue;
    }
#endif

    fd_to_conn_[client_fd] = cid;
    {
      auto paddr = conn->socket.PeerAddress();
      std::lock_guard<std::mutex> plk(peer_mu_);
      peer_addrs_[cid] = paddr.ok() ? std::move(paddr.value()) : std::string("unknown");
    }
    conns_[cid] = std::move(conn);
    active_connections_.store(conns_.size(), std::memory_order_release);
    total_accepted_.fetch_add(1, std::memory_order_relaxed);
  }
}

void TcpServer::HandleRead(Connection& conn) {
  std::byte tmp[16384];
  while (true) {
    const IoResult rr = ReadNonBlocking(conn.socket.Fd(), tmp);
    if (!rr.status.ok()) {
      CloseConnImmediate(conn.id);
      return;
    }
    if (rr.eof) {
      conn.peer_eof = true;
      break;
    }
    if (rr.would_block) {
      break;
    }
    if (conn.in_buf.size() + rr.bytes > config_.max_input_buffer_bytes) {
      CloseConnImmediate(conn.id);
      return;
    }
    conn.in_buf.insert(conn.in_buf.end(), tmp, tmp + rr.bytes);
    conn.last_activity = std::chrono::steady_clock::now();
  }

  if (!conn.in_buf.empty() && callbacks_.on_data) {
    std::size_t consumed = 0;
    const bool keep_open = callbacks_.on_data(conn.id, conn.in_buf, consumed);
    if (!keep_open) {
      CloseConnImmediate(conn.id);
      return;
    }
    if (consumed > 0) {
      const std::size_t erase_n = std::min(consumed, conn.in_buf.size());
      conn.in_buf.erase(conn.in_buf.begin(),
                        conn.in_buf.begin() + static_cast<std::ptrdiff_t>(erase_n));
    }
  }

  if (conn.peer_eof && conn.out_buf.empty()) {
    CloseConnImmediate(conn.id);
  } else if (conn.peer_eof) {
    conn.close_after_write = true;
  }
}

void TcpServer::HandleWrite(Connection& conn) {
  while (!conn.out_buf.empty()) {
    const IoResult wr = WriteNonBlocking(conn.socket.Fd(), conn.out_buf);
    if (!wr.status.ok()) {
      CloseConnImmediate(conn.id);
      return;
    }
    if (wr.would_block || wr.bytes == 0) {
      break;
    }
    conn.out_buf.erase(conn.out_buf.begin(),
                       conn.out_buf.begin() + static_cast<std::ptrdiff_t>(wr.bytes));
    conn.last_activity = std::chrono::steady_clock::now();
  }

  if (conn.out_buf.empty() && conn.close_after_write) {
    CloseConnImmediate(conn.id);
    return;
  }
  UpdatePollEvents(conn);
}

void TcpServer::UpdatePollEvents(Connection& conn) {
  const bool want_write = !conn.out_buf.empty();
  const bool want_read = !conn.read_paused && !conn.peer_eof;
  const int fd = conn.socket.Fd();
  if (fd < 0) return;

#if defined(RELTRAN_USE_KQUEUE)
  struct kevent ev[2];
  int n = 0;
  if (want_write != conn.write_interest) {
    EV_SET(&ev[n++],
           fd,
           EVFILT_WRITE,
           want_write ? (EV_ADD | EV_ENABLE) : EV_DELETE,
           0,
           0,
           nullptr);
    conn.write_interest = want_write;
  }
  if (n > 0) {
    (void)::kevent(event_fd_, ev, n, nullptr, 0, nullptr);
  }
  (void)want_read;
#elif defined(RELTRAN_USE_EPOLL)
  epoll_event ev{};
  ev.events = EPOLLRDHUP | (want_read ? EPOLLIN : 0U) | (want_write ? EPOLLOUT : 0U);
  ev.data.fd = fd;
  (void)::epoll_ctl(event_fd_, EPOLL_CTL_MOD, fd, &ev);
  conn.write_interest = want_write;
#endif
}

void TcpServer::CheckTimeouts() {
  const auto now = std::chrono::steady_clock::now();
  std::vector<ConnectionId> expired;
  for (const auto& [cid, conn] : conns_) {
    if (!conn->handshake_complete && config_.handshake_timeout.count() > 0 &&
        (now - conn->connected_at) > config_.handshake_timeout) {
      expired.push_back(cid);
      continue;
    }
    if (config_.idle_timeout.count() > 0 &&
        (now - conn->last_activity) > config_.idle_timeout) {
      expired.push_back(cid);
    }
  }
  for (const ConnectionId cid : expired) {
    CloseConnImmediate(cid);
  }
}

void TcpServer::CloseConnImmediate(ConnectionId conn_id) {
  auto it = conns_.find(conn_id);
  if (it == conns_.end()) return;
  const int fd = it->second->socket.Fd();
  fd_to_conn_.erase(fd);

#if defined(RELTRAN_USE_KQUEUE)
  struct kevent ev[2];
  EV_SET(&ev[0], fd, EVFILT_READ, EV_DELETE, 0, 0, nullptr);
  EV_SET(&ev[1], fd, EVFILT_WRITE, EV_DELETE, 0, 0, nullptr);
  (void)::kevent(event_fd_, ev, 2, nullptr, 0, nullptr);
#elif defined(RELTRAN_USE_EPOLL)
  (void)::epoll_ctl(event_fd_, EPOLL_CTL_DEL, fd, nullptr);
#endif

  conns_.erase(it);
  {
    std::lock_guard<std::mutex> plk(peer_mu_);
    peer_addrs_.erase(conn_id);
  }
  active_connections_.store(conns_.size(), std::memory_order_release);
  if (callbacks_.on_disconnect) {
    callbacks_.on_disconnect(conn_id);
  }
}

void TcpServer::EventLoop() {
  constexpr int kMaxEvents = 64;
  while (!stop_requested_.load(std::memory_order_acquire)) {
#if defined(RELTRAN_USE_KQUEUE)
    struct kevent events[kMaxEvents];
    timespec ts{};
    ts.tv_sec = 0;
    ts.tv_nsec = 100L * 1000L * 1000L;  // 100 ms tick for timeouts
    const int n = ::kevent(event_fd_, nullptr, 0, events, kMaxEvents, &ts);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < n; ++i) {
      const int fd = static_cast<int>(events[i].ident);
      if (fd == wakeup_pipe_[0]) {
        DrainWakeupPipe();
        ProcessControlQueue();
        continue;
      }
      if (fd == listen_sock_.Fd()) {
        AcceptPending();
        continue;
      }
      auto fit = fd_to_conn_.find(fd);
      if (fit == fd_to_conn_.end()) continue;
      const ConnectionId cid = fit->second;
      auto cit = conns_.find(cid);
      if (cit == conns_.end()) continue;

      if (events[i].filter == EVFILT_READ) {
        HandleRead(*cit->second);
      } else if (events[i].filter == EVFILT_WRITE) {
        HandleWrite(*cit->second);
      }
      if ((events[i].flags & EV_EOF) != 0 && conns_.contains(cid)) {
        auto& conn = *conns_[cid];
        if (conn.out_buf.empty()) {
          CloseConnImmediate(cid);
        } else {
          conn.close_after_write = true;
        }
      }
    }
#elif defined(RELTRAN_USE_EPOLL)
    epoll_event events[kMaxEvents];
    const int n = ::epoll_wait(event_fd_, events, kMaxEvents, 100);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    for (int i = 0; i < n; ++i) {
      const int fd = events[i].data.fd;
      if (fd == wakeup_pipe_[0]) {
        DrainWakeupPipe();
        ProcessControlQueue();
        continue;
      }
      if (fd == listen_sock_.Fd()) {
        AcceptPending();
        continue;
      }
      auto fit = fd_to_conn_.find(fd);
      if (fit == fd_to_conn_.end()) continue;
      const ConnectionId cid = fit->second;
      auto cit = conns_.find(cid);
      if (cit == conns_.end()) continue;

      if ((events[i].events & (EPOLLERR | EPOLLHUP)) != 0) {
        CloseConnImmediate(cid);
        continue;
      }
      if ((events[i].events & EPOLLIN) != 0) {
        HandleRead(*cit->second);
        if (!conns_.contains(cid)) continue;
      }
      if ((events[i].events & EPOLLOUT) != 0) {
        HandleWrite(*cit->second);
        if (!conns_.contains(cid)) continue;
      }
      if ((events[i].events & EPOLLRDHUP) != 0 && conns_.contains(cid)) {
        auto& conn = *conns_[cid];
        conn.peer_eof = true;
        if (conn.out_buf.empty()) {
          CloseConnImmediate(cid);
        } else {
          conn.close_after_write = true;
        }
      }
    }
#endif
    ProcessControlQueue();
    CheckTimeouts();
  }

  // Graceful shutdown: close all active connections and event handles.
  std::vector<ConnectionId> remaining;
  remaining.reserve(conns_.size());
  for (const auto& [cid, _] : conns_) remaining.push_back(cid);
  for (const ConnectionId cid : remaining) {
    CloseConnImmediate(cid);
  }
  listen_sock_.Close();
  if (event_fd_ >= 0) {
    ::close(event_fd_);
    event_fd_ = -1;
  }
  running_.store(false, std::memory_order_release);
}

}  // namespace reltran::net
