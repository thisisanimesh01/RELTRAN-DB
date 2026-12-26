#pragma once

#include "reltran/error.hpp"

#include <concepts>
#include <limits>
#include <type_traits>

namespace reltran {

/// Adds two integers, returning ErrorCode::kOverflow on signed or unsigned overflow.
template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] constexpr Result<T> CheckedAdd(T a, T b) {
  if constexpr (std::is_signed_v<T>) {
    if (b > 0 && a > std::numeric_limits<T>::max() - b) {
      return Result<T>::Err(ErrorCode::kOverflow, "signed integer addition overflow");
    }
    if (b < 0 && a < std::numeric_limits<T>::min() - b) {
      return Result<T>::Err(ErrorCode::kOverflow, "signed integer addition underflow");
    }
    return static_cast<T>(a + b);
  } else {
    if (a > std::numeric_limits<T>::max() - b) {
      return Result<T>::Err(ErrorCode::kOverflow, "unsigned integer addition overflow");
    }
    return static_cast<T>(a + b);
  }
}

/// Subtracts b from a, returning ErrorCode::kOverflow on signed or unsigned underflow/overflow.
template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] constexpr Result<T> CheckedSub(T a, T b) {
  if constexpr (std::is_signed_v<T>) {
    if (b < 0 && a > std::numeric_limits<T>::max() + b) {
      return Result<T>::Err(ErrorCode::kOverflow, "signed integer subtraction overflow");
    }
    if (b > 0 && a < std::numeric_limits<T>::min() + b) {
      return Result<T>::Err(ErrorCode::kOverflow, "signed integer subtraction underflow");
    }
    return static_cast<T>(a - b);
  } else {
    if (a < b) {
      return Result<T>::Err(ErrorCode::kOverflow, "unsigned integer subtraction underflow");
    }
    return static_cast<T>(a - b);
  }
}

/// Multiplies two integers, returning ErrorCode::kOverflow if the product cannot be represented.
template <std::integral T>
  requires(!std::same_as<T, bool>)
[[nodiscard]] constexpr Result<T> CheckedMul(T a, T b) {
  if (a == 0 || b == 0) {
    return static_cast<T>(0);
  }
  if constexpr (std::is_signed_v<T>) {
    if (a == -1 && b == std::numeric_limits<T>::min()) {
      return Result<T>::Err(ErrorCode::kOverflow, "signed integer multiplication overflow");
    }
    if (b == -1 && a == std::numeric_limits<T>::min()) {
      return Result<T>::Err(ErrorCode::kOverflow, "signed integer multiplication overflow");
    }
    if (a > 0) {
      if (b > 0) {
        if (a > std::numeric_limits<T>::max() / b) {
          return Result<T>::Err(ErrorCode::kOverflow, "signed integer multiplication overflow");
        }
      } else {
        if (b < std::numeric_limits<T>::min() / a) {
          return Result<T>::Err(ErrorCode::kOverflow, "signed integer multiplication underflow");
        }
      }
    } else {
      if (b > 0) {
        if (a < std::numeric_limits<T>::min() / b) {
          return Result<T>::Err(ErrorCode::kOverflow, "signed integer multiplication underflow");
        }
      } else {
        if (a < std::numeric_limits<T>::max() / b) {
          return Result<T>::Err(ErrorCode::kOverflow, "signed integer multiplication overflow");
        }
      }
    }
    return static_cast<T>(a * b);
  } else {
    if (a > std::numeric_limits<T>::max() / b) {
      return Result<T>::Err(ErrorCode::kOverflow, "unsigned integer multiplication overflow");
    }
    return static_cast<T>(a * b);
  }
}

/// Converts an integer from Source to Target, returning ErrorCode::kOutOfRange if unrepresentable.
template <std::integral Target, std::integral Source>
  requires(!std::same_as<Target, bool> && !std::same_as<Source, bool>)
[[nodiscard]] constexpr Result<Target> CheckedCast(Source value) {
  if constexpr (std::is_signed_v<Source> && !std::is_signed_v<Target>) {
    if (value < 0) {
      return Result<Target>::Err(ErrorCode::kOutOfRange, "negative value cast to unsigned");
    }
  }
  if constexpr (std::is_signed_v<Source> == std::is_signed_v<Target>) {
    if (value < std::numeric_limits<Target>::min() ||
        value > std::numeric_limits<Target>::max()) {
      return Result<Target>::Err(ErrorCode::kOutOfRange, "integer cast out of target range");
    }
  } else if constexpr (std::is_signed_v<Source>) {
    // Source is signed and non-negative; Target is unsigned.
    const auto uval = static_cast<std::make_unsigned_t<Source>>(value);
    if (uval > std::numeric_limits<Target>::max()) {
      return Result<Target>::Err(ErrorCode::kOutOfRange, "integer cast exceeds unsigned target");
    }
  } else {
    // Source is unsigned; Target is signed.
    const auto tmax = static_cast<std::make_unsigned_t<Target>>(std::numeric_limits<Target>::max());
    if (value > tmax) {
      return Result<Target>::Err(ErrorCode::kOutOfRange, "unsigned value exceeds signed target");
    }
  }
  return static_cast<Target>(value);
}

}  // namespace reltran
