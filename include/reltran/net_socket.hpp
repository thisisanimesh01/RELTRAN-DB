#pragma once

#include "reltran/error.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace reltran::net {

/// RAII wrapper for a POSIX TCP socket file descriptor.
class SocketHandle {
 public:
  SocketHandle() noexcept = default;
  explicit SocketHandle(int fd) noexcept : fd_(fd) {}
  ~SocketHandle();

  SocketHandle(const SocketHandle&) = delete;
  SocketHandle& operator=(const SocketHandle&) = delete;
  SocketHandle(SocketHandle&& other) noexcept;
  SocketHandle& operator=(SocketHandle&& other) noexcept;

  [[nodiscard]] bool IsValid() const noexcept { return fd_ >= 0; }
  [[nodiscard]] int Fd() const noexcept { return fd_; }
  int Release() noexcept;
  void Close() noexcept;

  [[nodiscard]] Result<std::uint16_t> LocalPort() const;
  [[nodiscard]] Result<std::string> PeerAddress() const;
  [[nodiscard]] bool IsPeerLoopback() const;

  [[nodiscard]] static Result<SocketHandle> ListenTcp(const std::string& bind_addr,
                                                      std::uint16_t port,
                                                      int backlog = 128);

  [[nodiscard]] static Result<SocketHandle> ConnectTcp(
      const std::string& host,
      std::uint16_t port,
      std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

 private:
  int fd_{-1};
};

struct IoResult {
  std::size_t bytes{0};
  bool would_block{false};
  bool eof{false};
  Status status{Status::Ok()};
};

Status SetNonBlocking(int fd);
Status SetTcpNoDelay(int fd);

[[nodiscard]] IoResult ReadNonBlocking(int fd, std::span<std::byte> dst);
[[nodiscard]] IoResult WriteNonBlocking(int fd, std::span<const std::byte> src);

/// Blocking write helper with timeout (for client SDK / tests).
Status WriteAllBlocking(int fd,
                        std::span<const std::byte> src,
                        std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

/// Blocking read helper with timeout (for client SDK / tests).
[[nodiscard]] Result<std::size_t> ReadSomeBlocking(
    int fd,
    std::span<std::byte> dst,
    std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

[[nodiscard]] bool IsLoopbackAddress(const std::string& addr) noexcept;

}  // namespace reltran::net
