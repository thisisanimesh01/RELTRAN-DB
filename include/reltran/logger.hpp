#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace reltran {

enum class LogLevel : int {
  kTrace = 0,
  kDebug = 1,
  kInfo = 2,
  kWarn = 3,
  kError = 4,
  kFatal = 5,
  kOff = 6,
};

[[nodiscard]] std::string_view LogLevelName(LogLevel level) noexcept;

/// Thread-safe structured logger with configurable minimum level and sink.
class Logger {
 public:
  using Sink = std::function<void(LogLevel level, std::string_view component, std::string_view msg)>;

  static Logger& Instance();

  void SetLevel(LogLevel level) noexcept;
  [[nodiscard]] LogLevel Level() const noexcept;

  void SetSink(Sink sink);
  void ResetDefaultSink();

  void Log(LogLevel level, std::string_view component, std::string_view message);

 private:
  Logger() = default;

  mutable std::mutex mutex_;
  LogLevel min_level_{LogLevel::kInfo};
  Sink custom_sink_;
};

}  // namespace reltran
