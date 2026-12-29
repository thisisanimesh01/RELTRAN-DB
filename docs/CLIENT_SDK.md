# RelTran-DB C++ Client SDK & CLI

## CMake Integration

Link against `reltran_client_sdk` in CMake:

```cmake
target_link_libraries(my_app PRIVATE reltran_client_sdk)
```

## C++20 SDK (`include/reltran/client_sdk.hpp`)

- `ClientConnection::Connect(ClientConfig)`: Connects over TCP, performs v1 protocol handshake, and authenticates. Move-only RAII. Not thread-safe across concurrent calls on the same `ClientConnection`; use one connection per thread.
- `ClientConnection::Execute(sql)`: Executes SQL and returns `Result<net::QueryResultPayload>`.
- `ClientTransaction`: RAII helper (`Begin`, `Commit`, `Rollback`). Automatically issues `ROLLBACK` on destruction if uncommitted, unless `Commit()` failed with an indeterminate I/O error.

## `reltran_client` CLI

```bash
RELTRAN_PASSWORD="..." ./build/release/reltran_client --host 127.0.0.1 --port 7432 --user admin -c "SELECT 1;"
```

Supports `-c` / `--command`, `-f` / `--file`, `--json`, `--timeout-ms`, and interactive REPL (`.ping`, `.json on/off`, `.exit`).
