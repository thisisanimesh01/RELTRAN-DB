#include "reltran/checksum.hpp"

#include <array>

namespace reltran {
namespace {

constexpr std::uint32_t kCrc32cPolynomial = 0x82F63B78U;

constexpr std::array<std::uint32_t, 256> BuildCrc32cTable() noexcept {
  std::array<std::uint32_t, 256> table{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 1U) != 0U) {
        crc = (crc >> 1U) ^ kCrc32cPolynomial;
      } else {
        crc >>= 1U;
      }
    }
    table[i] = crc;
  }
  return table;
}

inline constexpr std::array<std::uint32_t, 256> kCrc32cTable = BuildCrc32cTable();

}  // namespace

std::uint32_t Crc32c(std::span<const std::byte> data) noexcept {
  return Crc32cExtend(0U, data);
}

std::uint32_t Crc32cExtend(std::uint32_t initial_crc,
                           std::span<const std::byte> data) noexcept {
  std::uint32_t crc = ~initial_crc;
  for (const std::byte b : data) {
    const std::uint8_t idx = static_cast<std::uint8_t>((crc ^ static_cast<std::uint8_t>(b)) & 0xFFU);
    crc = (crc >> 8U) ^ kCrc32cTable[idx];
  }
  return ~crc;
}

}  // namespace reltran
