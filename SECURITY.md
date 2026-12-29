# Security Policy & Threat Model

## 1. Threat Model & Trust Boundaries

- **Trusted**: Local OS kernel/filesystem permissions (`0600` credential store, database and WAL files), OpenSSL `libcrypto` (`PBKDF2-HMAC-SHA256`, `RAND_bytes`, `CRYPTO_memcmp`), and local loopback networking (`127.0.0.1`, `::1`).
- **Untrusted**:
  - Remote/unauthenticated TCP peers and malformed binary frames.
  - Unvalidated SQL text, prepared statement parameter payloads, and oversized result/input buffers.
  - Corrupted or symlinked database, WAL, credential-store, and backup files.

## 2. Implemented Security Controls

- **Password Hashing**: PBKDF2-HMAC-SHA256 (`100,000` default iterations, `10,000..10,000,000` validated bounds, 16-byte CSPRNG salt, constant-time `CRYPTO_memcmp` via OpenSSL `libcrypto`).
- **Credential Store Protection**: `0600` POSIX permissions, symlink rejection (`std::filesystem::is_symlink`, `O_NOFOLLOW`), exclusive temporary file creation (`O_CREAT | O_WRONLY | O_EXCL`), checked `fchmod`/`fsync`/`close`/`rename`/`chmod` + parent-directory sync, duplicate-username rejection, and in-memory rollback on persist failure.
- **Authorization & Session Lifecycle**: Role-based (`admin`, `read_write`, `read_only`) enforcement on bound AST nodes (`BoundStatement`) for both ordinary SQL and prepared statements, admin-only `kAdminStatsReq`, rejection of reauthentication on an active session, session expiration (`session_lifetime`), and live user/role re-verification via `AuthManager::GetUserRole`.
- **Rate Limiting**: Reconnect-resistant account-based (`acct:<username>`) and peer-based (`peer:<ip>`) authentication failure throttling with bounded throttle-map eviction (`4,096` entries max).
- **Wire & Parser Bounds**: Pre-allocation frame length checks, `request_id` and `protocol_version` correlation with connection invalidation on transport/protocol desync, sanitized network error messages (stripping internal filesystem paths), and explicit lexer/parser depth/token/AST limits.
- **Backup & Restore**: Path-traversal and symlink rejection in `BackupManager` with CRC32C-verified `backup.manifest`.

## 3. Transport Security Boundary

- **Loopback-Only Enforcement**: Both `ServerConfig::Validate()` and `ClientConnection::Connect()` (via `SocketHandle::IsPeerLoopback()`) enforce loopback-only TCP (`127.0.0.1`, `::1`, `localhost`).
- **No TLS**: TLS for non-loopback network transport is not implemented in v0.1.0; remote deployment over untrusted networks is unsupported without an external authenticated/encrypted tunnel.

## 4. Deterministic Mutational Testing & Sanitizer Verification

Six ASan+UBSan-instrumented deterministic mutational test targets live in [tests/fuzz_targets_test.cpp](tests/fuzz_targets_test.cpp) (5,000 seeded mutations per target = 30,000 executions per campaign; deterministic PRNG mutation rather than coverage-guided libFuzzer):

1. SQL parser (`sql::ParseStatements`)
2. Wire frame and typed payload decoders (`net::FrameDecoder`, `Decode*`)
3. WAL header/record decoders (`DecodeWalHeader`, `DecodeWalRecord`)
4. Page, slotted-page, schema, and tuple deserializers (`Page::Validate`, `SlottedPage::Open`, `Schema::DecodeTuple`, `Schema::Deserialize`)
5. Credential store parser (`auth::AuthManager::Load`)
6. Backup manifest parser (`BackupManager::VerifyBackup`)

Bounded local fuzzing does not prove the absence of vulnerabilities; it provides deterministic regression coverage against crashes, memory errors, and undefined behavior under ASan and UBSan.

## 5. Vulnerability Reporting

Report suspected security issues privately via GitHub Security Advisories on `https://github.com/thisisanimesh01/RELTRAN-DB` rather than opening public issues with exploit details.
