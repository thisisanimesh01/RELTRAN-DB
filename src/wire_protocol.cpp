#include "reltran/wire_protocol.hpp"

#include <bit>
#include <cstring>
#include <limits>

namespace reltran::net {

namespace {

enum class WireValueTag : std::uint8_t {
  kNull = 0,
  kBoolean = 1,
  kInt32 = 2,
  kInt64 = 3,
  kFloat64 = 4,
  kVarchar = 5,
};

void AppendBeU8(std::vector<std::byte>& out, std::uint8_t v) {
  out.push_back(static_cast<std::byte>(v));
}

void AppendBeU16(std::vector<std::byte>& out, std::uint16_t v) {
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>(v & 0xFFU));
}

void AppendBeU32(std::vector<std::byte>& out, std::uint32_t v) {
  out.push_back(static_cast<std::byte>((v >> 24U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<std::byte>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<std::byte>(v & 0xFFU));
}

void AppendBeU64(std::vector<std::byte>& out, std::uint64_t v) {
  for (int shift = 56; shift >= 0; shift -= 8) {
    out.push_back(static_cast<std::byte>((v >> static_cast<unsigned>(shift)) & 0xFFU));
  }
}

void AppendString(std::vector<std::byte>& out, std::string_view s) {
  const std::uint32_t len = static_cast<std::uint32_t>(
      std::min<std::size_t>(s.size(), std::numeric_limits<std::uint32_t>::max()));
  AppendBeU32(out, len);
  const auto* p = reinterpret_cast<const std::byte*>(s.data());
  out.insert(out.end(), p, p + len);
}

void AppendValue(std::vector<std::byte>& out, const Value& v) {
  if (v.IsNull()) {
    AppendBeU8(out, static_cast<std::uint8_t>(WireValueTag::kNull));
    return;
  }
  switch (*v.Type()) {
    case ColumnType::kBoolean:
      AppendBeU8(out, static_cast<std::uint8_t>(WireValueTag::kBoolean));
      AppendBeU8(out, v.AsBool() ? 1U : 0U);
      break;
    case ColumnType::kInt32:
      AppendBeU8(out, static_cast<std::uint8_t>(WireValueTag::kInt32));
      AppendBeU32(out, static_cast<std::uint32_t>(v.AsInt32()));
      break;
    case ColumnType::kInt64:
      AppendBeU8(out, static_cast<std::uint8_t>(WireValueTag::kInt64));
      AppendBeU64(out, static_cast<std::uint64_t>(v.AsInt64()));
      break;
    case ColumnType::kFloat64:
      AppendBeU8(out, static_cast<std::uint8_t>(WireValueTag::kFloat64));
      AppendBeU64(out, std::bit_cast<std::uint64_t>(v.AsFloat64()));
      break;
    case ColumnType::kVarchar:
      AppendBeU8(out, static_cast<std::uint8_t>(WireValueTag::kVarchar));
      AppendString(out, v.AsVarchar());
      break;
  }
}

class WireReader {
 public:
  explicit WireReader(std::span<const std::byte> data) noexcept : data_(data) {}

  [[nodiscard]] std::size_t Remaining() const noexcept { return data_.size() - pos_; }
  [[nodiscard]] bool AtEnd() const noexcept { return pos_ == data_.size(); }

  [[nodiscard]] Result<std::uint8_t> ReadU8() {
    if (Remaining() < 1U) {
      return Result<std::uint8_t>::Err(ErrorCode::kCorruptedData, "truncated wire uint8");
    }
    return static_cast<std::uint8_t>(data_[pos_++]);
  }

  [[nodiscard]] Result<std::uint16_t> ReadU16() {
    if (Remaining() < 2U) {
      return Result<std::uint16_t>::Err(ErrorCode::kCorruptedData, "truncated wire uint16");
    }
    const std::uint16_t v = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(data_[pos_]) << 8U) |
        static_cast<std::uint16_t>(data_[pos_ + 1]));
    pos_ += 2U;
    return v;
  }

  [[nodiscard]] Result<std::uint32_t> ReadU32() {
    if (Remaining() < 4U) {
      return Result<std::uint32_t>::Err(ErrorCode::kCorruptedData, "truncated wire uint32");
    }
    const std::uint32_t v =
        (static_cast<std::uint32_t>(data_[pos_]) << 24U) |
        (static_cast<std::uint32_t>(data_[pos_ + 1]) << 16U) |
        (static_cast<std::uint32_t>(data_[pos_ + 2]) << 8U) |
        static_cast<std::uint32_t>(data_[pos_ + 3]);
    pos_ += 4U;
    return v;
  }

  [[nodiscard]] Result<std::uint64_t> ReadU64() {
    if (Remaining() < 8U) {
      return Result<std::uint64_t>::Err(ErrorCode::kCorruptedData, "truncated wire uint64");
    }
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < 8U; ++i) {
      v = (v << 8U) | static_cast<std::uint64_t>(data_[pos_ + i]);
    }
    pos_ += 8U;
    return v;
  }

  [[nodiscard]] Result<std::string> ReadString(std::uint32_t max_len = kDefaultMaxWirePayloadBytes) {
    const auto len_res = ReadU32();
    if (!len_res.ok()) return len_res.error();
    const std::uint32_t len = len_res.value();
    if (len > max_len || len > Remaining()) {
      return Result<std::string>::Err(ErrorCode::kCorruptedData,
                                      "wire string length out of bounds");
    }
    std::string s(reinterpret_cast<const char*>(data_.data() + pos_), len);
    pos_ += len;
    return s;
  }

  [[nodiscard]] Result<Value> ReadValue() {
    const auto tag_res = ReadU8();
    if (!tag_res.ok()) return tag_res.error();
    switch (static_cast<WireValueTag>(tag_res.value())) {
      case WireValueTag::kNull:
        return Value::Null();
      case WireValueTag::kBoolean: {
        const auto b = ReadU8();
        if (!b.ok()) return b.error();
        return Value::Bool(b.value() != 0U);
      }
      case WireValueTag::kInt32: {
        const auto v = ReadU32();
        if (!v.ok()) return v.error();
        return Value::Int32(static_cast<std::int32_t>(v.value()));
      }
      case WireValueTag::kInt64: {
        const auto v = ReadU64();
        if (!v.ok()) return v.error();
        return Value::Int64(static_cast<std::int64_t>(v.value()));
      }
      case WireValueTag::kFloat64: {
        const auto v = ReadU64();
        if (!v.ok()) return v.error();
        return Value::Float64(std::bit_cast<double>(v.value()));
      }
      case WireValueTag::kVarchar: {
        auto s = ReadString();
        if (!s.ok()) return s.error();
        return Value::Varchar(std::move(s.value()));
      }
    }
    return Result<Value>::Err(ErrorCode::kCorruptedData, "unknown wire Value tag");
  }

 private:
  std::span<const std::byte> data_;
  std::size_t pos_{0};
};

}  // namespace

bool IsKnownWireMessageType(std::uint16_t raw) noexcept {
  switch (static_cast<WireMessageType>(raw)) {
    case WireMessageType::kHandshakeReq:
    case WireMessageType::kHandshakeResp:
    case WireMessageType::kAuthReq:
    case WireMessageType::kAuthResp:
    case WireMessageType::kQueryReq:
    case WireMessageType::kQueryResult:
    case WireMessageType::kErrorResp:
    case WireMessageType::kPing:
    case WireMessageType::kPong:
    case WireMessageType::kDisconnect:
    case WireMessageType::kPrepareReq:
    case WireMessageType::kPrepareResp:
    case WireMessageType::kExecuteReq:
    case WireMessageType::kCloseStmtReq:
    case WireMessageType::kCloseStmtResp:
    case WireMessageType::kCancelReq:
    case WireMessageType::kCancelResp:
    case WireMessageType::kAdminStatsReq:
    case WireMessageType::kAdminStatsResp:
      return true;
  }
  return false;
}

Result<std::vector<std::byte>> EncodeFrame(WireMessageType type,
                                           std::uint64_t request_id,
                                           std::span<const std::byte> payload,
                                           std::uint16_t version,
                                           std::uint32_t max_payload_bytes) {
  if (payload.size() > max_payload_bytes) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kBufferTooSmall,
                                               "wire payload exceeds maximum allowed size");
  }
  std::vector<std::byte> out;
  out.reserve(kWireHeaderSize + payload.size());
  AppendBeU32(out, kWireMagic);
  AppendBeU16(out, version);
  AppendBeU16(out, static_cast<std::uint16_t>(type));
  AppendBeU64(out, request_id);
  AppendBeU32(out, static_cast<std::uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

FrameDecoder::StepResult FrameDecoder::DecodeOne(std::span<const std::byte> buf) const {
  StepResult res;
  if (buf.size() < kWireHeaderSize) {
    res.status = DecodeStatus::kNeedMoreData;
    return res;
  }

  WireReader hr(buf.subspan(0, kWireHeaderSize));
  const std::uint32_t magic = hr.ReadU32().value();
  if (magic != kWireMagic) {
    res.status = DecodeStatus::kError;
    res.error = Error(ErrorCode::kCorruptedData, "invalid wire protocol magic");
    return res;
  }
  const std::uint16_t version = hr.ReadU16().value();
  if (version != kWireProtocolVersion) {
    res.status = DecodeStatus::kError;
    res.error = Error(ErrorCode::kUnsupportedVersion, "unsupported wire protocol version");
    return res;
  }
  const std::uint16_t raw_type = hr.ReadU16().value();
  if (!IsKnownWireMessageType(raw_type)) {
    res.status = DecodeStatus::kError;
    res.error = Error(ErrorCode::kInvalidArgument, "unknown wire message type");
    return res;
  }
  const std::uint64_t req_id = hr.ReadU64().value();
  const std::uint32_t payload_len = hr.ReadU32().value();

  // Reject oversized lengths BEFORE allocating payload memory.
  if (payload_len > max_payload_bytes_) {
    res.status = DecodeStatus::kError;
    res.error = Error(ErrorCode::kBufferTooSmall, "wire frame payload length exceeds limit");
    return res;
  }

  const std::size_t total_len = kWireHeaderSize + static_cast<std::size_t>(payload_len);
  if (buf.size() < total_len) {
    res.status = DecodeStatus::kNeedMoreData;
    return res;
  }

  res.status = DecodeStatus::kFrameReady;
  res.consumed = total_len;
  res.frame.header = WireFrameHeader{
      magic,
      version,
      static_cast<WireMessageType>(raw_type),
      req_id,
      payload_len,
  };
  res.frame.payload.assign(buf.begin() + static_cast<std::ptrdiff_t>(kWireHeaderSize),
                           buf.begin() + static_cast<std::ptrdiff_t>(total_len));
  return res;
}

std::vector<std::byte> EncodeHandshakeReq(const HandshakeReqPayload& p) {
  std::vector<std::byte> out;
  AppendBeU16(out, p.min_version);
  AppendBeU16(out, p.max_version);
  AppendString(out, p.client_name);
  return out;
}

Result<HandshakeReqPayload> DecodeHandshakeReq(std::span<const std::byte> data) {
  WireReader r(data);
  const auto min_v = r.ReadU16();
  if (!min_v.ok()) return min_v.error();
  const auto max_v = r.ReadU16();
  if (!max_v.ok()) return max_v.error();
  auto name = r.ReadString(1024U);
  if (!name.ok()) return name.error();
  if (!r.AtEnd()) return Result<HandshakeReqPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return HandshakeReqPayload{min_v.value(), max_v.value(), std::move(name.value())};
}

std::vector<std::byte> EncodeHandshakeResp(const HandshakeRespPayload& p) {
  std::vector<std::byte> out;
  AppendBeU16(out, p.negotiated_version);
  AppendBeU8(out, p.auth_required ? 1U : 0U);
  AppendString(out, p.server_banner);
  return out;
}

Result<HandshakeRespPayload> DecodeHandshakeResp(std::span<const std::byte> data) {
  WireReader r(data);
  const auto v = r.ReadU16();
  if (!v.ok()) return v.error();
  const auto auth = r.ReadU8();
  if (!auth.ok()) return auth.error();
  auto banner = r.ReadString(1024U);
  if (!banner.ok()) return banner.error();
  if (!r.AtEnd()) return Result<HandshakeRespPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return HandshakeRespPayload{v.value(), auth.value() != 0U, std::move(banner.value())};
}

std::vector<std::byte> EncodeAuthReq(const AuthReqPayload& p) {
  std::vector<std::byte> out;
  AppendString(out, p.username);
  AppendString(out, p.password);
  return out;
}

Result<AuthReqPayload> DecodeAuthReq(std::span<const std::byte> data) {
  WireReader r(data);
  auto user = r.ReadString(1024U);
  if (!user.ok()) return user.error();
  auto pass = r.ReadString(4096U);
  if (!pass.ok()) return pass.error();
  if (!r.AtEnd()) return Result<AuthReqPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return AuthReqPayload{std::move(user.value()), std::move(pass.value())};
}

std::vector<std::byte> EncodeAuthResp(const AuthRespPayload& p) {
  std::vector<std::byte> out;
  AppendBeU8(out, p.authenticated ? 1U : 0U);
  AppendString(out, p.role);
  AppendString(out, p.message);
  return out;
}

Result<AuthRespPayload> DecodeAuthResp(std::span<const std::byte> data) {
  WireReader r(data);
  const auto ok = r.ReadU8();
  if (!ok.ok()) return ok.error();
  auto role = r.ReadString(256U);
  if (!role.ok()) return role.error();
  auto msg = r.ReadString(4096U);
  if (!msg.ok()) return msg.error();
  if (!r.AtEnd()) return Result<AuthRespPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return AuthRespPayload{ok.value() != 0U, std::move(role.value()), std::move(msg.value())};
}

std::vector<std::byte> EncodeQueryReq(const QueryReqPayload& p) {
  std::vector<std::byte> out;
  AppendString(out, p.sql);
  return out;
}

Result<QueryReqPayload> DecodeQueryReq(std::span<const std::byte> data) {
  WireReader r(data);
  auto sql = r.ReadString();
  if (!sql.ok()) return sql.error();
  if (!r.AtEnd()) return Result<QueryReqPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return QueryReqPayload{std::move(sql.value())};
}

Result<std::vector<std::byte>> EncodeQueryResult(const QueryResultPayload& p) {
  if (p.rows.size() > kMaxWireRowsPerChunk) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kBufferTooSmall,
                                               "result row count exceeds chunk limit");
  }
  std::vector<std::byte> out;
  AppendBeU32(out, static_cast<std::uint32_t>(p.column_names.size()));
  for (const auto& col : p.column_names) {
    AppendString(out, col);
  }
  AppendBeU32(out, static_cast<std::uint32_t>(p.rows.size()));
  for (const auto& row : p.rows) {
    AppendBeU32(out, static_cast<std::uint32_t>(row.size()));
    for (const auto& val : row) {
      AppendValue(out, val);
    }
  }
  AppendBeU64(out, p.affected_rows);
  AppendString(out, p.message);
  AppendString(out, p.explain_text);
  AppendBeU8(out, p.has_more ? 1U : 0U);
  return out;
}

Result<QueryResultPayload> DecodeQueryResult(std::span<const std::byte> data) {
  WireReader r(data);
  const auto ncols = r.ReadU32();
  if (!ncols.ok()) return ncols.error();
  if (ncols.value() > 1024U) {
    return Result<QueryResultPayload>::Err(ErrorCode::kCorruptedData, "column count out of bounds");
  }
  QueryResultPayload p;
  p.column_names.reserve(ncols.value());
  for (std::uint32_t i = 0; i < ncols.value(); ++i) {
    auto c = r.ReadString(4096U);
    if (!c.ok()) return c.error();
    p.column_names.push_back(std::move(c.value()));
  }

  const auto nrows = r.ReadU32();
  if (!nrows.ok()) return nrows.error();
  if (nrows.value() > kMaxWireRowsPerChunk) {
    return Result<QueryResultPayload>::Err(ErrorCode::kCorruptedData, "row count out of bounds");
  }
  p.rows.reserve(nrows.value());
  for (std::uint32_t row_i = 0; row_i < nrows.value(); ++row_i) {
    const auto rlen = r.ReadU32();
    if (!rlen.ok()) return rlen.error();
    if (rlen.value() > 1024U) {
      return Result<QueryResultPayload>::Err(ErrorCode::kCorruptedData, "row width out of bounds");
    }
    std::vector<Value> row;
    row.reserve(rlen.value());
    for (std::uint32_t col_i = 0; col_i < rlen.value(); ++col_i) {
      auto v = r.ReadValue();
      if (!v.ok()) return v.error();
      row.push_back(std::move(v.value()));
    }
    p.rows.push_back(std::move(row));
  }

  const auto aff = r.ReadU64();
  if (!aff.ok()) return aff.error();
  p.affected_rows = aff.value();

  auto msg = r.ReadString();
  if (!msg.ok()) return msg.error();
  p.message = std::move(msg.value());

  auto exp = r.ReadString();
  if (!exp.ok()) return exp.error();
  p.explain_text = std::move(exp.value());

  const auto hm = r.ReadU8();
  if (!hm.ok()) return hm.error();
  p.has_more = (hm.value() != 0U);

  if (!r.AtEnd()) return Result<QueryResultPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return p;
}

std::vector<std::byte> EncodeErrorResp(const ErrorRespPayload& p) {
  std::vector<std::byte> out;
  AppendBeU16(out, static_cast<std::uint16_t>(p.code));
  AppendString(out, SanitizeNetworkError(p.message));
  return out;
}

Result<ErrorRespPayload> DecodeErrorResp(std::span<const std::byte> data) {
  WireReader r(data);
  const auto code = r.ReadU16();
  if (!code.ok()) return code.error();
  auto msg = r.ReadString(16384U);
  if (!msg.ok()) return msg.error();
  if (!r.AtEnd()) return Result<ErrorRespPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return ErrorRespPayload{static_cast<ErrorCode>(code.value()), std::move(msg.value())};
}

std::vector<std::byte> EncodePrepareReq(const PrepareReqPayload& p) {
  std::vector<std::byte> out;
  AppendString(out, p.sql);
  return out;
}

Result<PrepareReqPayload> DecodePrepareReq(std::span<const std::byte> data) {
  WireReader r(data);
  auto sql = r.ReadString();
  if (!sql.ok()) return sql.error();
  if (!r.AtEnd()) return Result<PrepareReqPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return PrepareReqPayload{std::move(sql.value())};
}

std::vector<std::byte> EncodePrepareResp(const PrepareRespPayload& p) {
  std::vector<std::byte> out;
  AppendBeU64(out, p.statement_id);
  AppendBeU32(out, p.param_count);
  AppendBeU32(out, static_cast<std::uint32_t>(p.param_types.size()));
  for (const auto& t : p.param_types) {
    AppendString(out, t);
  }
  return out;
}

Result<PrepareRespPayload> DecodePrepareResp(std::span<const std::byte> data) {
  WireReader r(data);
  const auto sid = r.ReadU64();
  if (!sid.ok()) return sid.error();
  const auto pcnt = r.ReadU32();
  if (!pcnt.ok()) return pcnt.error();
  const auto tcnt = r.ReadU32();
  if (!tcnt.ok()) return tcnt.error();
  if (tcnt.value() > 1024U) {
    return Result<PrepareRespPayload>::Err(ErrorCode::kCorruptedData, "param_types count too large");
  }
  PrepareRespPayload p{sid.value(), pcnt.value(), {}};
  p.param_types.reserve(tcnt.value());
  for (std::uint32_t i = 0; i < tcnt.value(); ++i) {
    auto t = r.ReadString(256U);
    if (!t.ok()) return t.error();
    p.param_types.push_back(std::move(t.value()));
  }
  if (!r.AtEnd()) return Result<PrepareRespPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return p;
}

std::vector<std::byte> EncodeExecuteReq(const ExecuteReqPayload& p) {
  std::vector<std::byte> out;
  AppendBeU64(out, p.statement_id);
  AppendBeU32(out, static_cast<std::uint32_t>(p.params.size()));
  for (const auto& v : p.params) {
    AppendValue(out, v);
  }
  return out;
}

Result<ExecuteReqPayload> DecodeExecuteReq(std::span<const std::byte> data) {
  WireReader r(data);
  const auto sid = r.ReadU64();
  if (!sid.ok()) return sid.error();
  const auto cnt = r.ReadU32();
  if (!cnt.ok()) return cnt.error();
  if (cnt.value() > 1024U) {
    return Result<ExecuteReqPayload>::Err(ErrorCode::kCorruptedData, "parameter count too large");
  }
  ExecuteReqPayload p{sid.value(), {}};
  p.params.reserve(cnt.value());
  for (std::uint32_t i = 0; i < cnt.value(); ++i) {
    auto v = r.ReadValue();
    if (!v.ok()) return v.error();
    p.params.push_back(std::move(v.value()));
  }
  if (!r.AtEnd()) return Result<ExecuteReqPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return p;
}

std::vector<std::byte> EncodeCloseStmtReq(const CloseStmtReqPayload& p) {
  std::vector<std::byte> out;
  AppendBeU64(out, p.statement_id);
  return out;
}

Result<CloseStmtReqPayload> DecodeCloseStmtReq(std::span<const std::byte> data) {
  WireReader r(data);
  const auto sid = r.ReadU64();
  if (!sid.ok()) return sid.error();
  if (!r.AtEnd()) return Result<CloseStmtReqPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return CloseStmtReqPayload{sid.value()};
}

std::vector<std::byte> EncodeAdminStatsResp(const AdminStatsRespPayload& p) {
  std::vector<std::byte> out;
  AppendString(out, p.json);
  return out;
}

Result<AdminStatsRespPayload> DecodeAdminStatsResp(std::span<const std::byte> data) {
  WireReader r(data);
  auto json = r.ReadString(1024U * 1024U);
  if (!json.ok()) return json.error();
  if (!r.AtEnd()) return Result<AdminStatsRespPayload>::Err(ErrorCode::kCorruptedData, "trailing bytes");
  return AdminStatsRespPayload{std::move(json.value())};
}

std::string SanitizeNetworkError(std::string_view msg) {
  // Strip local filesystem paths like /Users/... or /var/... or /tmp/...
  std::string out;
  out.reserve(msg.size());
  std::size_t i = 0;
  while (i < msg.size()) {
    if (msg[i] == '/' && (i == 0 || msg[i - 1] == ' ' || msg[i - 1] == '\'' || msg[i - 1] == '"')) {
      out += "<path>";
      while (i < msg.size() && msg[i] != ' ' && msg[i] != '\'' && msg[i] != '"' && msg[i] != ':') {
        ++i;
      }
      continue;
    }
    out.push_back(msg[i++]);
  }
  return out;
}

}  // namespace reltran::net
