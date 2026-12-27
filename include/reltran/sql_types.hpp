#pragma once

#include "reltran/error.hpp"
#include "reltran/schema.hpp"
#include "reltran/sql_ast.hpp"

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace reltran::sql {

/// SQL Three-Valued Logic truth value.
enum class TriBool {
  kFalse = 0,
  kTrue = 1,
  kUnknown = 2,
};

[[nodiscard]] constexpr TriBool TriAnd(TriBool a, TriBool b) noexcept {
  if (a == TriBool::kFalse || b == TriBool::kFalse) return TriBool::kFalse;
  if (a == TriBool::kTrue && b == TriBool::kTrue) return TriBool::kTrue;
  return TriBool::kUnknown;
}

[[nodiscard]] constexpr TriBool TriOr(TriBool a, TriBool b) noexcept {
  if (a == TriBool::kTrue || b == TriBool::kTrue) return TriBool::kTrue;
  if (a == TriBool::kFalse && b == TriBool::kFalse) return TriBool::kFalse;
  return TriBool::kUnknown;
}

[[nodiscard]] constexpr TriBool TriNot(TriBool a) noexcept {
  if (a == TriBool::kTrue) return TriBool::kFalse;
  if (a == TriBool::kFalse) return TriBool::kTrue;
  return TriBool::kUnknown;
}

[[nodiscard]] constexpr bool IsTrue(TriBool a) noexcept { return a == TriBool::kTrue; }

/// Converts a Value to a given target ColumnType according to SQL coercion rules.
/// Rejects NaN/Inf -> integer conversions and out-of-range integer narrowing.
[[nodiscard]] Result<Value> CastValue(const Value& val, ColumnType target);

/// Evaluates a binary arithmetic/comparison/logical operation on two Values.
[[nodiscard]] Result<Value> EvalBinaryValue(BinaryOp op, const Value& lhs, const Value& rhs);

/// Evaluates a unary operation on a Value.
[[nodiscard]] Result<Value> EvalUnaryValue(UnaryOp op, const Value& val);

/// Compares two Values for sorting (NULLs sort first by default; deterministic IEEE-754 order).
[[nodiscard]] int CompareValuesForSort(const Value& a, const Value& b) noexcept;

}  // namespace reltran::sql
