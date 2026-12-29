# RelTran-DB Wire Protocol (v1)

RelTran-DB uses an original, versioned, big-endian (network byte order) binary framing protocol. It is not wire-compatible with PostgreSQL or MySQL.

## Frame Layout

| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| 0 | 4 | `magic` | `0x52544442` (`"RTDB"`) |
| 4 | 2 | `protocol_version` | `1` (`kWireProtocolVersion`) |
| 6 | 2 | `message_type` | `WireMessageType` enum |
| 8 | 8 | `request_id` | Client-assigned correlation ID |
| 16 | 4 | `payload_length` | Payload size in bytes (`<= 4 MiB` default) |
| 20 | `payload_length` | `payload` | Message-specific big-endian payload |

`FrameDecoder` validates `magic`, `protocol_version`, `message_type`, and `payload_length` before allocating payload memory.

## Message Types

- `0x0001` `kHandshakeReq` / `0x0002` `kHandshakeResp`: Version negotiation and auth requirement announcement.
- `0x0003` `kAuthReq` / `0x0004` `kAuthResp`: Username/password authentication and role assignment.
- `0x0005` `kQueryReq` / `0x0006` `kQueryResult`: SQL query request and typed column/row result (`NULL`, `BOOLEAN`, `INT32`, `INT64`, `FLOAT64`, `VARCHAR`), `affected_rows`, `message`, `explain_text`.
- `0x0007` `kErrorResp`: Structured `ErrorCode` and sanitized message (no internal filesystem paths or secrets).
- `0x0008` `kPing` / `0x0009` `kPong`: Health check.
- `0x000A` `kDisconnect`: Graceful session close.
- `0x0010–0x0016` (Reserved): `kPrepareReq`, `kPrepareResp`, `kExecuteReq`, `kCloseStmtReq`, `kCloseStmtResp`, `kCancelReq`, `kCancelResp`.
- `0x0020–0x0021` (Reserved): `kAdminStatsReq`, `kAdminStatsResp`.
