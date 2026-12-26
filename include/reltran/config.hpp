#pragma once

#include "reltran/error.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace reltran {

inline constexpr std::uint32_t kDefaultPageSize = 4096;
inline constexpr std::uint32_t kMinPageSize = 512;
inline constexpr std::uint32_t kMaxPageSize = 65536;

/// Resource limits enforced by the engine to bound memory and file consumption.
struct ResourceLimits {
  std::uint64_t max_memory_bytes{512ULL * 1024ULL * 1024ULL};
  std::uint32_t max_open_files{256};
  std::uint32_t max_pages{1048576};
  std::uint32_t max_record_size{65536};
};

/// Top-level database engine configuration.
struct DatabaseConfig {
  std::filesystem::path data_directory{"."};
  std::uint32_t page_size{kDefaultPageSize};
  std::uint32_t buffer_pool_pages{1024};
  bool sync_on_write{false};
  ResourceLimits limits{};
};

/// Validates ResourceLimits invariants.
[[nodiscard]] Status ValidateResourceLimits(const ResourceLimits& limits);

/// Validates DatabaseConfig invariants and resource limit consistency.
[[nodiscard]] Status ValidateConfig(const DatabaseConfig& config);

/// Validates a SQL/catalog identifier (non-empty, <= 128 chars, [A-Za-z_][A-Za-z0-9_]*).
[[nodiscard]] Status ValidateIdentifier(std::string_view name);

/// Validates that a filesystem path is non-empty and free of embedded NUL bytes.
[[nodiscard]] Status ValidatePath(const std::filesystem::path& path);

}  // namespace reltran
