# Installation & Platform Support

## Supported Platforms

| Platform / Architecture | Compiler | Status |
| --- | --- | --- |
| macOS ARM64 (Apple Silicon) | AppleClang (C++20) | Verified (Debug, Release, ASan+UBSan, TSan) |
| Linux x86-64 | GCC & Clang (C++20) | Verified via GitHub Actions CI |
| Linux ARM64 | GCC (C++20) | Verified via Docker container build & test |
| Windows (native Win32) | MSVC | Unsupported (POSIX `fcntl`/`flock`/`kqueue`/`epoll` APIs) |

## Prerequisites

- CMake >= 3.22
- Ninja
- C++20 compiler (AppleClang 14+, GCC 12+, or Clang 15+)
- OpenSSL `libcrypto` development headers (`libssl-dev` on Debian/Ubuntu, `openssl` via Homebrew on macOS)

## Building from Source

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

## Installing Binaries, Headers, and SDK Libraries

```bash
cmake --install build/release --prefix /tmp/reltran-install
```

Installed layout:
- `bin/reltran` (embedded SQL CLI)
- `bin/reltran_server` (loopback TCP server)
- `bin/reltran_client` (network SQL client CLI)
- `lib/libreltran_core.a`, `lib/libreltran_client_sdk.a`
- `include/reltran/*.hpp`

Linking an external C++20 program against the installed SDK:

```bash
c++ -std=c++20 app.cpp -I/tmp/reltran-install/include \
  /tmp/reltran-install/lib/libreltran_client_sdk.a \
  /tmp/reltran-install/lib/libreltran_core.a \
  -lcrypto -lpthread -o app
```
