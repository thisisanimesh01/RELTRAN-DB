#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace reltran {

/// Computes CRC32C (Castagnoli) over the given byte span.
[[nodiscard]] std::uint32_t Crc32c(std::span<const std::byte> data) noexcept;

/// Extends an existing CRC32C value with additional bytes.
[[nodiscard]] std::uint32_t Crc32cExtend(std::uint32_t initial_crc,
                                         std::span<const std::byte> data) noexcept;

}  // namespace reltran
