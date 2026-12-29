# RelTran-DB Server Guide

## Overview

`reltran_server` is the standalone, nonblocking event-driven TCP database server for RelTran-DB.
It uses `kqueue` on macOS and `epoll` on Linux with RAII socket ownership (`SocketHandle`), bounded per-connection input/output buffers, connection limits, idle/handshake timeouts, and graceful `SIGINT`/`SIGTERM` shutdown.

## Default Security Boundary

- Binds to `127.0.0.1:7432` (loopback-only) by default; non-loopback binding is rejected in `ServerConfig::Validate()` because TLS transport encryption is not yet enabled.
- Authenticated mode uses `--users <path>` (with `--init-admin <user>` reading `RELTRAN_ADMIN_PASSWORD` or prompting interactively without echo). Unauthenticated local dev mode requires explicit `--allow-unauthenticated-local-dev` opt-in.
- Admin-only observability metrics are exposed via `WireMessageType::kAdminStatsReq` (`ClientConnection::AdminStats()` and `.stats` in `reltran_client`), and slow-query logging (`ServerConfig::slow_query_threshold`) logs request ID, kind, and duration without parameter values or credentials.

## Running `reltran_server`

```bash
./build/release/reltran_server --host 127.0.0.1 --port 7432 --db my.db --allow-unauthenticated-local-dev
```

## Configuration Options

- `--host ADDR`: Bind address (default `127.0.0.1`, supports IPv6 `::1`).
- `--port PORT`: TCP listen port (default `7432`; `0` selects an OS-assigned ephemeral port).
- `--db PATH`: Database file path (created if absent, recovered and opened if present).
- `--max-connections N`: Maximum concurrent TCP connections (default `128`).
- `--idle-timeout-ms MS`: Idle connection timeout in milliseconds (default `30000`).
