#include "reltran/config.hpp"

#include "reltran/checked_math.hpp"

#include <bit>
#include <cctype>

namespace reltran {

Status ValidateResourceLimits(const ResourceLimits& limits) {
  if (limits.max_memory_bytes < kMinPageSize) {
    return Status::Err(ErrorCode::kInvalidArgument,
                       "max_memory_bytes must be at least one minimum page");
  }
  if (limits.max_open_files == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "max_open_files must be positive");
  }
  if (limits.max_pages == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "max_pages must be positive");
  }
  if (limits.max_record_size == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "max_record_size must be positive");
  }
  return Status::Ok();
}

Status ValidateConfig(const DatabaseConfig& config) {
  if (const Status s = ValidatePath(config.data_directory); !s.ok()) {
    return s;
  }
  if (const Status s = ValidateResourceLimits(config.limits); !s.ok()) {
    return s;
  }
  if (config.page_size < kMinPageSize || config.page_size > kMaxPageSize) {
    return Status::Err(ErrorCode::kInvalidArgument, "page_size out of supported range");
  }
  if (!std::has_single_bit(config.page_size)) {
    return Status::Err(ErrorCode::kInvalidArgument, "page_size must be a power of two");
  }
  if (config.buffer_pool_pages == 0) {
    return Status::Err(ErrorCode::kInvalidArgument, "buffer_pool_pages must be positive");
  }

  const Result<std::uint64_t> pool_bytes = CheckedMul<std::uint64_t>(
      static_cast<std::uint64_t>(config.buffer_pool_pages), config.page_size);
  if (!pool_bytes.ok()) {
    return Status(pool_bytes.error());
  }
  if (pool_bytes.value() > config.limits.max_memory_bytes) {
    return Status::Err(ErrorCode::kResourceExhausted,
                       "configured buffer pool exceeds max_memory_bytes");
  }
  return Status::Ok();
}

Status ValidateIdentifier(std::string_view name) {
  if (name.empty()) {
    return Status::Err(ErrorCode::kInvalidArgument, "identifier must not be empty");
  }
  if (name.size() > 128) {
    return Status::Err(ErrorCode::kInvalidArgument, "identifier exceeds 128 characters");
  }
  const unsigned char first = static_cast<unsigned char>(name.front());
  if (!std::isalpha(first) && first != '_') {
    return Status::Err(ErrorCode::kInvalidArgument,
                       "identifier must start with an ASCII letter or underscore");
  }
  for (const char ch : name) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if (!std::isalnum(uch) && uch != '_') {
      return Status::Err(ErrorCode::kInvalidArgument,
                         "identifier contains invalid character");
    }
  }
  return Status::Ok();
}

Status ValidatePath(const std::filesystem::path& path) {
  const std::string native = path.string();
  if (native.empty()) {
    return Status::Err(ErrorCode::kInvalidArgument, "path must not be empty");
  }
  if (native.find('\0') != std::string::npos) {
    return Status::Err(ErrorCode::kInvalidArgument, "path must not contain NUL bytes");
  }
  return Status::Ok();
}

}  // namespace reltran
