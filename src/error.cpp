#include "reltran/error.hpp"

#include <cstring>
#include <sstream>

namespace reltran {

std::string_view ErrorCodeName(ErrorCode code) noexcept {
  switch (code) {
    case ErrorCode::kOk:
      return "OK";
    case ErrorCode::kInvalidArgument:
      return "INVALID_ARGUMENT";
    case ErrorCode::kOutOfRange:
      return "OUT_OF_RANGE";
    case ErrorCode::kOverflow:
      return "OVERFLOW";
    case ErrorCode::kBufferTooSmall:
      return "BUFFER_TOO_SMALL";
    case ErrorCode::kCorruptedData:
      return "CORRUPTED_DATA";
    case ErrorCode::kChecksumMismatch:
      return "CHECKSUM_MISMATCH";
    case ErrorCode::kUnsupportedVersion:
      return "UNSUPPORTED_VERSION";
    case ErrorCode::kIoError:
      return "IO_ERROR";
    case ErrorCode::kNotFound:
      return "NOT_FOUND";
    case ErrorCode::kAlreadyExists:
      return "ALREADY_EXISTS";
    case ErrorCode::kResourceExhausted:
      return "RESOURCE_EXHAUSTED";
    case ErrorCode::kInternalError:
      return "INTERNAL_ERROR";
  }
  return "UNKNOWN";
}

std::string Error::ToString() const {
  if (code_ == ErrorCode::kOk) {
    return "OK";
  }
  std::ostringstream out;
  out << ErrorCodeName(code_);
  if (!message_.empty()) {
    out << ": " << message_;
  }
  if (sys_errno_ != 0) {
    out << " (errno=" << sys_errno_ << ": " << std::strerror(sys_errno_) << ")";
  }
  return out.str();
}

}  // namespace reltran
