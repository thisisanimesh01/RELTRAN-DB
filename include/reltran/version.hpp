#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace reltran {

/// Semantic version components of the RelTran-DB engine.
struct Version {
  std::uint16_t major;
  std::uint16_t minor;
  std::uint16_t patch;
};

/// Returns the compile-time engine version.
[[nodiscard]] constexpr Version EngineVersion() noexcept {
  return Version{0, 1, 0};
}

/// Returns the engine version formatted as "MAJOR.MINOR.PATCH".
[[nodiscard]] std::string VersionString();

/// Returns the full engine banner string for CLI output.
[[nodiscard]] std::string BannerString();

/// Returns the engine name.
[[nodiscard]] constexpr std::string_view EngineName() noexcept {
  return "RelTran-DB";
}

}  // namespace reltran
