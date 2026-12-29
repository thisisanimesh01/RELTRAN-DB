# Security Policy & Transport Boundary

## Supported Security Controls

- **Password Hashing**: PBKDF2-HMAC-SHA256 (100,000 iterations, 16-byte CSPRNG salt, constant-time `CRYPTO_memcmp` via OpenSSL `libcrypto`).
- **Credential File Protection**: `0600` POSIX permissions and atomic `.tmp` replacement.
- **Authorization**: Role-based (`admin`, `read_write`, `read_only`) enforcement on bound AST nodes (`BoundStatement`).
- **Rate Limiting**: Per-client/username authentication failure throttling.
- **Path & Protocol Bounds**: Pre-allocation frame length checks, sanitized network error messages (no internal filesystem paths), and path-traversal/symlink rejection in `BackupManager`.

## Transport Security Limitations

- Unencrypted TCP is strictly restricted to **loopback interfaces only** (`127.0.0.1`, `::1`, `localhost`). Non-loopback binding is rejected until TLS with certificate/hostname verification is configured.
- Arbitrary filesystem backup/restore paths are not exposed to remote SQL clients.
