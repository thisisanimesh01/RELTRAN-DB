#include "reltran/net_socket.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace reltran::net {

namespace {

Status MakeSockErrno(int err, const char* context) {
  return Status::Err(ErrorCode::kIoError, std::string(context) + ": " + std::strerror(err), err);
}

}  // namespace

SocketHandle::~SocketHandle() { Close(); }

SocketHandle::SocketHandle(SocketHandle&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

SocketHandle& SocketHandle::operator=(SocketHandle&& other) noexcept {
  if (this != &other) {
    Close();
    fd_ = std::exchange(other.fd_, -1);
  }
  return *this;
}

int SocketHandle::Release() noexcept { return std::exchange(fd_, -1); }

void SocketHandle::Close() noexcept {
  if (fd_ >= 0) {
    const int fd = std::exchange(fd_, -1);
    ::close(fd);
  }
}

Status SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags < 0) return MakeSockErrno(errno, "fcntl(F_GETFL) failed");
  if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
    return MakeSockErrno(errno, "fcntl(F_SETFL, O_NONBLOCK) failed");
  }
  const int fdflags = ::fcntl(fd, F_GETFD, 0);
  if (fdflags >= 0) {
    (void)::fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC);
  }
  return Status::Ok();
}

Status SetTcpNoDelay(int fd) {
  const int one = 1;
  if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
    return MakeSockErrno(errno, "setsockopt(TCP_NODELAY) failed");
  }
  return Status::Ok();
}

Result<std::uint16_t> SocketHandle::LocalPort() const {
  if (fd_ < 0) {
    return Result<std::uint16_t>::Err(ErrorCode::kInvalidArgument, "socket is closed");
  }
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
    return MakeSockErrno(errno, "getsockname failed").error();
  }
  if (ss.ss_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(&ss);
    return ntohs(sin->sin_port);
  }
  if (ss.ss_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&ss);
    return ntohs(sin6->sin6_port);
  }
  return Result<std::uint16_t>::Err(ErrorCode::kInvalidArgument, "unsupported address family");
}

Result<std::string> SocketHandle::PeerAddress() const {
  if (fd_ < 0) {
    return Result<std::string>::Err(ErrorCode::kInvalidArgument, "socket is closed");
  }
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (::getpeername(fd_, reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
    return MakeSockErrno(errno, "getpeername failed").error();
  }
  char buf[INET6_ADDRSTRLEN]{};
  if (ss.ss_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(&ss);
    if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)) != nullptr) {
      return std::string(buf);
    }
  } else if (ss.ss_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&ss);
    if (::inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf)) != nullptr) {
      return std::string(buf);
    }
  }
  return Result<std::string>::Err(ErrorCode::kInvalidArgument, "unsupported peer address family");
}

bool SocketHandle::IsPeerLoopback() const {
  if (fd_ < 0) return false;
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (::getpeername(fd_, reinterpret_cast<sockaddr*>(&ss), &len) != 0) {
    return false;
  }
  if (ss.ss_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(&ss);
    const std::uint32_t addr = ntohl(sin->sin_addr.s_addr);
    return (addr >> 24U) == 127U;  // 127.0.0.0/8
  }
  if (ss.ss_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(&ss);
    if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr)) return true;
    if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
      return sin6->sin6_addr.s6_addr[12] == 127U;
    }
    return false;
  }
  return false;
}

Result<SocketHandle> SocketHandle::ListenTcp(const std::string& bind_addr,
                                             std::uint16_t port,
                                             int backlog) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;

  const std::string port_str = std::to_string(port);
  addrinfo* res = nullptr;
  const char* node = bind_addr.empty() ? "127.0.0.1" : bind_addr.c_str();
  const int gai = ::getaddrinfo(node, port_str.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    return Result<SocketHandle>::Err(
        ErrorCode::kInvalidArgument,
        std::string("getaddrinfo failed for bind address: ") + ::gai_strerror(gai));
  }

  SocketHandle sock;
  Status last_err = Status::Err(ErrorCode::kIoError, "no bindable address");
  for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
    const int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (fd < 0) {
      last_err = MakeSockErrno(errno, "socket() failed");
      continue;
    }
    SocketHandle candidate(fd);
    const int one = 1;
    (void)::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (p->ai_family == AF_INET6) {
      (void)::setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    }
    if (const Status nbs = SetNonBlocking(fd); !nbs.ok()) {
      last_err = nbs;
      continue;
    }
    if (::bind(fd, p->ai_addr, p->ai_addrlen) != 0) {
      last_err = MakeSockErrno(errno, "bind() failed");
      continue;
    }
    if (::listen(fd, backlog) != 0) {
      last_err = MakeSockErrno(errno, "listen() failed");
      continue;
    }
    sock = std::move(candidate);
    last_err = Status::Ok();
    break;
  }
  ::freeaddrinfo(res);
  if (!sock.IsValid()) {
    return last_err.error();
  }
  return sock;
}

Result<SocketHandle> SocketHandle::ConnectTcp(const std::string& host,
                                              std::uint16_t port,
                                              std::chrono::milliseconds timeout) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  const std::string port_str = std::to_string(port);
  addrinfo* res = nullptr;
  const int gai = ::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || res == nullptr) {
    return Result<SocketHandle>::Err(
        ErrorCode::kInvalidArgument,
        std::string("getaddrinfo failed: ") + ::gai_strerror(gai));
  }

  SocketHandle sock;
  Status last_err = Status::Err(ErrorCode::kIoError, "connection failed");
  for (addrinfo* p = res; p != nullptr; p = p->ai_next) {
    const int fd = ::socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (fd < 0) {
      last_err = MakeSockErrno(errno, "socket() failed");
      continue;
    }
    SocketHandle candidate(fd);
    if (const Status nbs = SetNonBlocking(fd); !nbs.ok()) {
      last_err = nbs;
      continue;
    }
    (void)SetTcpNoDelay(fd);

    const int rc = ::connect(fd, p->ai_addr, p->ai_addrlen);
    if (rc == 0) {
      sock = std::move(candidate);
      last_err = Status::Ok();
      break;
    }
    if (errno == EINPROGRESS) {
      pollfd pfd{};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      const int prc = ::poll(&pfd, 1, static_cast<int>(timeout.count()));
      if (prc > 0) {
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
          sock = std::move(candidate);
          last_err = Status::Ok();
          break;
        }
        last_err = MakeSockErrno(so_err != 0 ? so_err : errno, "connect() failed");
      } else if (prc == 0) {
        last_err = Status::Err(ErrorCode::kIoError, "connect() timed out", ETIMEDOUT);
      } else {
        last_err = MakeSockErrno(errno, "poll() during connect failed");
      }
    } else {
      last_err = MakeSockErrno(errno, "connect() failed");
    }
  }
  ::freeaddrinfo(res);
  if (!sock.IsValid()) {
    return last_err.error();
  }
  return sock;
}

IoResult ReadNonBlocking(int fd, std::span<std::byte> dst) {
  IoResult out;
  while (true) {
    const ssize_t n = ::recv(fd, dst.data(), dst.size(), 0);
    if (n > 0) {
      out.bytes = static_cast<std::size_t>(n);
      return out;
    }
    if (n == 0) {
      out.eof = true;
      return out;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      out.would_block = true;
      return out;
    }
    out.status = MakeSockErrno(errno, "recv() failed");
    return out;
  }
}

IoResult WriteNonBlocking(int fd, std::span<const std::byte> src) {
  IoResult out;
  while (true) {
#if defined(MSG_NOSIGNAL)
    const ssize_t n = ::send(fd, src.data(), src.size(), MSG_NOSIGNAL);
#else
    const ssize_t n = ::send(fd, src.data(), src.size(), 0);
#endif
    if (n >= 0) {
      out.bytes = static_cast<std::size_t>(n);
      return out;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      out.would_block = true;
      return out;
    }
    out.status = MakeSockErrno(errno, "send() failed");
    return out;
  }
}

Status WriteAllBlocking(int fd,
                        std::span<const std::byte> src,
                        std::chrono::milliseconds timeout) {
  std::size_t sent = 0;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (sent < src.size()) {
    const IoResult wr = WriteNonBlocking(fd, src.subspan(sent));
    if (!wr.status.ok()) return wr.status;
    if (wr.bytes > 0) {
      sent += wr.bytes;
      continue;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return Status::Err(ErrorCode::kIoError, "socket write timed out", ETIMEDOUT);
    }
    const int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int prc = ::poll(&pfd, 1, std::max(1, rem_ms));
    if (prc < 0 && errno != EINTR) return MakeSockErrno(errno, "poll() write failed");
    if (prc == 0) return Status::Err(ErrorCode::kIoError, "socket write timed out", ETIMEDOUT);
  }
  return Status::Ok();
}

Result<std::size_t> ReadSomeBlocking(int fd,
                                     std::span<std::byte> dst,
                                     std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    const IoResult rr = ReadNonBlocking(fd, dst);
    if (!rr.status.ok()) return rr.status.error();
    if (rr.eof) return static_cast<std::size_t>(0);
    if (!rr.would_block) return rr.bytes;

    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return Result<std::size_t>::Err(ErrorCode::kIoError, "socket read timed out", ETIMEDOUT);
    }
    const int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int prc = ::poll(&pfd, 1, std::max(1, rem_ms));
    if (prc < 0 && errno != EINTR) return MakeSockErrno(errno, "poll() read failed").error();
    if (prc == 0) return Result<std::size_t>::Err(ErrorCode::kIoError, "socket read timed out", ETIMEDOUT);
  }
}

bool IsLoopbackAddress(const std::string& addr) noexcept {
  if (addr == "localhost" || addr == "::1" || addr == "0:0:0:0:0:0:0:1") {
    return true;
  }
  struct in_addr in4 {};
  if (::inet_pton(AF_INET, addr.c_str(), &in4) == 1) {
    const std::uint32_t host = ntohl(in4.s_addr);
    return (host & 0xFF000000U) == 0x7F000000U;  // 127.0.0.0/8
  }
  struct in6_addr in6 {};
  if (::inet_pton(AF_INET6, addr.c_str(), &in6) == 1) {
    return IN6_IS_ADDR_LOOPBACK(&in6) != 0;
  }
  return false;
}

}  // namespace reltran::net
