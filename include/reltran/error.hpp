#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace reltran {

/// Structured error categories for RelTran-DB subsystems.
enum class ErrorCode : std::uint16_t {
  kOk = 0,
  kInvalidArgument,
  kOutOfRange,
  kOverflow,
  kBufferTooSmall,
  kCorruptedData,
  kChecksumMismatch,
  kUnsupportedVersion,
  kIoError,
  kNotFound,
  kAlreadyExists,
  kResourceExhausted,
  kInternalError,
};

/// Returns a stable human-readable name for an ErrorCode.
[[nodiscard]] std::string_view ErrorCodeName(ErrorCode code) noexcept;

/// Structured error value carrying an ErrorCode, descriptive message, and optional OS errno.
class Error {
 public:
  Error() = default;
  Error(ErrorCode code, std::string message, int sys_errno = 0)
      : code_(code), message_(std::move(message)), sys_errno_(sys_errno) {}

  [[nodiscard]] ErrorCode code() const noexcept { return code_; }
  [[nodiscard]] const std::string& message() const noexcept { return message_; }
  [[nodiscard]] int sys_errno() const noexcept { return sys_errno_; }
  [[nodiscard]] bool ok() const noexcept { return code_ == ErrorCode::kOk; }

  [[nodiscard]] std::string ToString() const;

  bool operator==(const Error& other) const = default;

 private:
  ErrorCode code_{ErrorCode::kOk};
  std::string message_;
  int sys_errno_{0};
};

/// Represents the outcome of an operation that produces no value on success.
class [[nodiscard]] Status {
 public:
  Status() = default;
  explicit Status(Error err) : error_(std::move(err)) {}

  [[nodiscard]] static Status Ok() { return Status(); }
  [[nodiscard]] static Status Err(ErrorCode code, std::string message, int sys_errno = 0) {
    return Status(Error(code, std::move(message), sys_errno));
  }

  [[nodiscard]] bool ok() const noexcept { return !error_.has_value() || error_->ok(); }
  [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

  [[nodiscard]] ErrorCode code() const noexcept {
    return error_.has_value() ? error_->code() : ErrorCode::kOk;
  }
  [[nodiscard]] const Error& error() const noexcept {
    static const Error kOkError{};
    return error_.has_value() ? *error_ : kOkError;
  }

 private:
  std::optional<Error> error_;
};

/// Represents either a value of type T on success or an Error on failure.
template <typename T>
class [[nodiscard]] Result {
 public:
  Result(T value) : storage_(std::in_place_index<0>, std::move(value)) {}
  Result(Error err) : storage_(std::in_place_index<1>, std::move(err)) {}

  [[nodiscard]] static Result Err(ErrorCode code, std::string message, int sys_errno = 0) {
    return Result(Error(code, std::move(message), sys_errno));
  }

  [[nodiscard]] bool ok() const noexcept { return storage_.index() == 0; }
  [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

  [[nodiscard]] T& value() & { return std::get<0>(storage_); }
  [[nodiscard]] const T& value() const& { return std::get<0>(storage_); }
  [[nodiscard]] T&& value() && { return std::get<0>(std::move(storage_)); }

  [[nodiscard]] const Error& error() const& { return std::get<1>(storage_); }
  [[nodiscard]] ErrorCode code() const noexcept {
    return ok() ? ErrorCode::kOk : std::get<1>(storage_).code();
  }

 private:
  std::variant<T, Error> storage_;
};

}  // namespace reltran
