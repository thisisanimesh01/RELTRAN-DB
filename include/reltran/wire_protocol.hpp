#pragma once

#include "reltran/error.hpp"
#include "reltran/schema.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace reltran::net {

inline constexpr std::uint32_t kWireMagic = 0x52544442U;  // "RTDB"
inline constexpr std::uint16_t kWireProtocolVersion = 1U;
inline constexpr std::size_t kWireHeaderSize = 20U;
inline constexpr std::uint32_t kDefaultMaxWirePayloadBytes = 4U * 1024U * 1024U;  // 4 MiB
inline constexpr std::size_t kMaxWireRowsPerChunk = 10000U;

enum class WireMessageType : std::uint16_t {
  kHandshakeReq = 0x0001,
  kHandshakeResp = 0x0002,
  kAuthReq = 0x0003,
  kAuthResp = 0x0004,
  kQueryReq = 0x0005,
  kQueryResult = 0x0006,
  kErrorResp = 0x0007,
  kPing = 0x0008,
  kPong = 0x0009,
  kDisconnect = 0x000A,

  // Reserved for prepared statements, cancellation, and observability (P6-M3/M6/M7)
  kPrepareReq = 0x0010,
  kPrepareResp = 0x0011,
  kExecuteReq = 0x0012,
  kCloseStmtReq = 0x0013,
  kCloseStmtResp = 0x0014,
  kCancelReq = 0x0015,
  kCancelResp = 0x0016,
  kAdminStatsReq = 0x0020,
  kAdminStatsResp = 0x0021,
};

[[nodiscard]] bool IsKnownWireMessageType(std::uint16_t raw) noexcept;

struct WireFrameHeader {
  std::uint32_t magic{kWireMagic};
  std::uint16_t protocol_version{kWireProtocolVersion};
  WireMessageType type{WireMessageType::kPing};
  std::uint64_t request_id{0};
  std::uint32_t payload_length{0};
};

struct WireFrame {
  WireFrameHeader header;
  std::vector<std::byte> payload;
};

[[nodiscard]] Result<std::vector<std::byte>> EncodeFrame(
    WireMessageType type,
    std::uint64_t request_id,
    std::span<const std::byte> payload,
    std::uint16_t version = kWireProtocolVersion,
    std::uint32_t max_payload_bytes = kDefaultMaxWirePayloadBytes);

/// Incremental, bounds-checked wire frame decoder.
/// Validates header magic, protocol version, message type, and payload length
/// BEFORE allocating payload memory.
class FrameDecoder {
 public:
  explicit FrameDecoder(std::uint32_t max_payload_bytes = kDefaultMaxWirePayloadBytes) noexcept
      : max_payload_bytes_(max_payload_bytes) {}

  /// Inspects buffer[0..size) and decodes one complete frame if available.
  /// Sets `consumed` to bytes consumed; returns kBufferTooSmall-equivalent (need_more=true)
  /// when more bytes are needed, or an error on protocol/bounds violation.
  enum class DecodeStatus {
    kNeedMoreData,
    kFrameReady,
    kError,
  };

  struct StepResult {
    DecodeStatus status{DecodeStatus::kNeedMoreData};
    std::size_t consumed{0};
    WireFrame frame;
    Error error;
  };

  [[nodiscard]] StepResult DecodeOne(std::span<const std::byte> buf) const;

 private:
  std::uint32_t max_payload_bytes_;
};

// Typed wire payloads
struct HandshakeReqPayload {
  std::uint16_t min_version{kWireProtocolVersion};
  std::uint16_t max_version{kWireProtocolVersion};
  std::string client_name;
};

struct HandshakeRespPayload {
  std::uint16_t negotiated_version{kWireProtocolVersion};
  bool auth_required{true};
  std::string server_banner;
};

struct AuthReqPayload {
  std::string username;
  std::string password;
};

struct AuthRespPayload {
  bool authenticated{false};
  std::string role;
  std::string message;
};

struct QueryReqPayload {
  std::string sql;
};

struct QueryResultPayload {
  std::vector<std::string> column_names;
  std::vector<std::vector<Value>> rows;
  std::uint64_t affected_rows{0};
  std::string message;
  std::string explain_text;
  bool has_more{false};
};

struct ErrorRespPayload {
  ErrorCode code{ErrorCode::kInternalError};
  std::string message;
};

struct PrepareReqPayload {
  std::string sql;
};

struct PrepareRespPayload {
  std::uint64_t statement_id{0};
  std::uint32_t param_count{0};
  std::vector<std::string> param_types;
};

struct ExecuteReqPayload {
  std::uint64_t statement_id{0};
  std::vector<Value> params;
};

struct CloseStmtReqPayload {
  std::uint64_t statement_id{0};
};

struct AdminStatsRespPayload {
  std::string json;
};

[[nodiscard]] std::vector<std::byte> EncodeHandshakeReq(const HandshakeReqPayload& p);
[[nodiscard]] Result<HandshakeReqPayload> DecodeHandshakeReq(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeHandshakeResp(const HandshakeRespPayload& p);
[[nodiscard]] Result<HandshakeRespPayload> DecodeHandshakeResp(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeAuthReq(const AuthReqPayload& p);
[[nodiscard]] Result<AuthReqPayload> DecodeAuthReq(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeAuthResp(const AuthRespPayload& p);
[[nodiscard]] Result<AuthRespPayload> DecodeAuthResp(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeQueryReq(const QueryReqPayload& p);
[[nodiscard]] Result<QueryReqPayload> DecodeQueryReq(std::span<const std::byte> data);

[[nodiscard]] Result<std::vector<std::byte>> EncodeQueryResult(const QueryResultPayload& p);
[[nodiscard]] Result<QueryResultPayload> DecodeQueryResult(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeErrorResp(const ErrorRespPayload& p);
[[nodiscard]] Result<ErrorRespPayload> DecodeErrorResp(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodePrepareReq(const PrepareReqPayload& p);
[[nodiscard]] Result<PrepareReqPayload> DecodePrepareReq(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodePrepareResp(const PrepareRespPayload& p);
[[nodiscard]] Result<PrepareRespPayload> DecodePrepareResp(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeExecuteReq(const ExecuteReqPayload& p);
[[nodiscard]] Result<ExecuteReqPayload> DecodeExecuteReq(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeCloseStmtReq(const CloseStmtReqPayload& p);
[[nodiscard]] Result<CloseStmtReqPayload> DecodeCloseStmtReq(std::span<const std::byte> data);

[[nodiscard]] std::vector<std::byte> EncodeAdminStatsResp(const AdminStatsRespPayload& p);
[[nodiscard]] Result<AdminStatsRespPayload> DecodeAdminStatsResp(std::span<const std::byte> data);

/// Sanitizes internal error messages before sending over the network.
[[nodiscard]] std::string SanitizeNetworkError(std::string_view msg);

}  // namespace reltran::net
