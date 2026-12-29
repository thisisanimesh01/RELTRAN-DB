# RelTran-DB Authentication & Authorization

## Credential Storage

- Managed by `AuthManager` (`include/reltran/auth.hpp`, `src/auth.cpp`).
- Passwords are never stored in plaintext. Each user record stores a 16-byte CSPRNG salt (`RAND_bytes`), PBKDF2-HMAC-SHA256 derived 32-byte hash (`100,000` iterations default via OpenSSL `PKCS5_PBKDF2_HMAC`), and is verified with constant-time `CRYPTO_memcmp`.
- Credential files (`<db>.users`) are written atomically (`.tmp` + `fsync` + `rename` + parent-directory sync) with `0600` POSIX permissions.
- No hardcoded default passwords exist. Initialize the first administrator explicitly via:
  ```bash
  RELTRAN_ADMIN_PASSWORD="..." ./build/release/reltran_server --db my.db --init-admin admin
  ```
  or omit `RELTRAN_ADMIN_PASSWORD` to enter the password interactively without terminal echo.

## Roles & Statement Authorization

Authorization is enforced in `AuthorizeBoundStatement` on parsed and bound AST nodes (`BoundStatement`), never via SQL string matching:
- `read_only`: `SELECT`, `EXPLAIN SELECT`, `BEGIN`, `COMMIT`, `ROLLBACK`.
- `read_write`: all `read_only` statements plus `INSERT`, `UPDATE`, `DELETE`.
- `admin`: all SQL statements including `CREATE/DROP TABLE`, `CREATE/DROP INDEX`, `CHECKPOINT`, and user management.

## Brute-Force Throttling & Session Lifetime

- `AuthManager::Authenticate` enforces per-client/username failure throttling (default: 5 failures -> 30-second lockout).
- Authenticated sessions expire after `ServerConfig::session_lifetime` (default: 1 hour), requiring re-authentication.

## Transport Security Boundary

- TLS is not enabled in the current TCP server. Therefore, `ServerConfig::Validate()` strictly enforces **loopback-only** binding (`127.0.0.1`, `::1`, `localhost`) and rejects non-loopback addresses.
