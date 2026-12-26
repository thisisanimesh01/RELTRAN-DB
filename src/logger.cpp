#include "reltran/logger.hpp"

#include <chrono>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace reltran {

std::string_view LogLevelName(LogLevel level) noexcept {
  switch (level) {
    case LogLevel::kTrace:
      return "TRACE";
    case LogLevel::kDebug:
      return "DEBUG";
    case LogLevel::kInfo:
      return "INFO";
    case LogLevel::kWarn:
      return "WARN";
    case LogLevel::kError:
      return "ERROR";
    case LogLevel::kFatal:
      return "FATAL";
    case LogLevel::kOff:
      return "OFF";
  }
  return "UNKNOWN";
}

Logger& Logger::Instance() {
  static Logger instance;
  return instance;
}

void Logger::SetLevel(LogLevel level) noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  min_level_ = level;
}

LogLevel Logger::Level() const noexcept {
  std::lock_guard<std::mutex> lock(mutex_);
  return min_level_;
}

void Logger::SetSink(Sink sink) {
  std::lock_guard<std::mutex> lock(mutex_);
  custom_sink_ = std::move(sink);
}

void Logger::ResetDefaultSink() {
  std::lock_guard<std::mutex> lock(mutex_);
  custom_sink_ = nullptr;
}

void Logger::Log(LogLevel level, std::string_view component, std::string_view message) {
  Sink sink_copy;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (level < min_level_ || min_level_ == LogLevel::kOff) {
      return;
    }
    sink_copy = custom_sink_;
  }

  if (sink_copy) {
    sink_copy(level, component, message);
    return;
  }

  const auto now = std::chrono::system_clock::now();
  const std::time_t now_c = std::chrono::system_clock::to_time_t(now);
  std::tm tm_buf{};
#if defined(_WIN32)
  gmtime_s(&tm_buf, &now_c);
#else
  gmtime_r(&now_c, &tm_buf);
#endif

  std::ostringstream line;
  line << std::put_time(&tm_buf, "%Y-%m-%dT%H:%M:%SZ") << " [" << LogLevelName(level) << "] ["
       << component << "] " << message << '\n';

  std::lock_guard<std::mutex> lock(mutex_);
  std::cerr << line.str();
}

}  // namespace reltran
