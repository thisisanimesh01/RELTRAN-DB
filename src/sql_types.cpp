#include "reltran/sql_types.hpp"

#include "reltran/checked_math.hpp"

#include <cmath>
#include <limits>

namespace reltran::sql {

namespace {

Result<double> ToDouble(const Value& v) {
  const auto t = v.Type();
  if (t == ColumnType::kInt32) return static_cast<double>(v.AsInt32());
  if (t == ColumnType::kInt64) return static_cast<double>(v.AsInt64());
  if (t == ColumnType::kFloat64) return v.AsFloat64();
  return Result<double>::Err(ErrorCode::kInvalidArgument, "value is not numeric");
}

Result<std::int64_t> ToInt64(const Value& v) {
  const auto t = v.Type();
  if (t == ColumnType::kInt32) return static_cast<std::int64_t>(v.AsInt32());
  if (t == ColumnType::kInt64) return v.AsInt64();
  return Result<std::int64_t>::Err(ErrorCode::kInvalidArgument, "value is not integer");
}

TriBool CompareNonNull(BinaryOp op, const Value& lhs, const Value& rhs) {
  const auto lt = lhs.Type();
  const auto rt = rhs.Type();

  if (lt == ColumnType::kBoolean && rt == ColumnType::kBoolean) {
    const int a = lhs.AsBool() ? 1 : 0;
    const int b = rhs.AsBool() ? 1 : 0;
    switch (op) {
      case BinaryOp::kEq:
        return (a == b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kNeq:
        return (a != b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kLt:
        return (a < b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kLe:
        return (a <= b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kGt:
        return (a > b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kGe:
        return (a >= b) ? TriBool::kTrue : TriBool::kFalse;
      default:
        return TriBool::kUnknown;
    }
  }

  if (lt == ColumnType::kVarchar && rt == ColumnType::kVarchar) {
    const int cmp = lhs.AsVarchar().compare(rhs.AsVarchar());
    switch (op) {
      case BinaryOp::kEq:
        return (cmp == 0) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kNeq:
        return (cmp != 0) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kLt:
        return (cmp < 0) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kLe:
        return (cmp <= 0) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kGt:
        return (cmp > 0) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kGe:
        return (cmp >= 0) ? TriBool::kTrue : TriBool::kFalse;
      default:
        return TriBool::kUnknown;
    }
  }

  if (lt == ColumnType::kFloat64 || rt == ColumnType::kFloat64) {
    const double a = ToDouble(lhs).value();
    const double b = ToDouble(rhs).value();
    if (std::isnan(a) || std::isnan(b)) {
      return (op == BinaryOp::kNeq) ? TriBool::kTrue : TriBool::kFalse;
    }
    switch (op) {
      case BinaryOp::kEq:
        return (a == b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kNeq:
        return (a != b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kLt:
        return (a < b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kLe:
        return (a <= b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kGt:
        return (a > b) ? TriBool::kTrue : TriBool::kFalse;
      case BinaryOp::kGe:
        return (a >= b) ? TriBool::kTrue : TriBool::kFalse;
      default:
        return TriBool::kUnknown;
    }
  }

  const std::int64_t a = ToInt64(lhs).value();
  const std::int64_t b = ToInt64(rhs).value();
  switch (op) {
    case BinaryOp::kEq:
      return (a == b) ? TriBool::kTrue : TriBool::kFalse;
    case BinaryOp::kNeq:
      return (a != b) ? TriBool::kTrue : TriBool::kFalse;
    case BinaryOp::kLt:
      return (a < b) ? TriBool::kTrue : TriBool::kFalse;
    case BinaryOp::kLe:
      return (a <= b) ? TriBool::kTrue : TriBool::kFalse;
    case BinaryOp::kGt:
      return (a > b) ? TriBool::kTrue : TriBool::kFalse;
    case BinaryOp::kGe:
      return (a >= b) ? TriBool::kTrue : TriBool::kFalse;
    default:
      return TriBool::kUnknown;
  }
}

TriBool ValueToTriBool(const Value& v) {
  if (v.IsNull()) return TriBool::kUnknown;
  return v.AsBool() ? TriBool::kTrue : TriBool::kFalse;
}

Value TriBoolToValue(TriBool tb) {
  if (tb == TriBool::kUnknown) return Value::Null();
  return Value::Bool(tb == TriBool::kTrue);
}

}  // namespace

Result<Value> CastValue(const Value& val, ColumnType target) {
  if (val.IsNull()) {
    return Value::Null();
  }
  const auto src = val.Type();
  if (src == target) {
    return val;
  }

  switch (target) {
    case ColumnType::kBoolean:
      return Result<Value>::Err(ErrorCode::kInvalidArgument, "cannot implicitly cast to BOOLEAN");
    case ColumnType::kInt32: {
      if (src == ColumnType::kInt64) {
        const auto c = CheckedCast<std::int32_t>(val.AsInt64());
        if (!c.ok()) return c.error();
        return Value::Int32(c.value());
      }
      if (src == ColumnType::kFloat64) {
        const double d = val.AsFloat64();
        if (std::isnan(d) || std::isinf(d) || d < -2147483648.0 || d > 2147483647.0) {
          return Result<Value>::Err(ErrorCode::kOutOfRange, "DOUBLE out of INT32 range");
        }
        return Value::Int32(static_cast<std::int32_t>(d));
      }
      return Result<Value>::Err(ErrorCode::kInvalidArgument, "cannot cast value to INT32");
    }
    case ColumnType::kInt64: {
      if (src == ColumnType::kInt32) {
        return Value::Int64(static_cast<std::int64_t>(val.AsInt32()));
      }
      if (src == ColumnType::kFloat64) {
        const double d = val.AsFloat64();
        if (std::isnan(d) || std::isinf(d) || d < -9223372036854775808.0 ||
            d >= 9223372036854775808.0) {
          return Result<Value>::Err(ErrorCode::kOutOfRange, "DOUBLE out of INT64 range");
        }
        return Value::Int64(static_cast<std::int64_t>(d));
      }
      return Result<Value>::Err(ErrorCode::kInvalidArgument, "cannot cast value to INT64");
    }
    case ColumnType::kFloat64: {
      if (src == ColumnType::kInt32) return Value::Float64(static_cast<double>(val.AsInt32()));
      if (src == ColumnType::kInt64) return Value::Float64(static_cast<double>(val.AsInt64()));
      return Result<Value>::Err(ErrorCode::kInvalidArgument, "cannot cast value to DOUBLE");
    }
    case ColumnType::kVarchar:
      return Result<Value>::Err(ErrorCode::kInvalidArgument, "cannot implicitly cast to VARCHAR");
  }
  return Result<Value>::Err(ErrorCode::kInvalidArgument, "unsupported cast target");
}

Result<Value> EvalUnaryValue(UnaryOp op, const Value& val) {
  if (val.IsNull()) {
    return Value::Null();
  }
  switch (op) {
    case UnaryOp::kNot:
      if (val.Type() != ColumnType::kBoolean) {
        return Result<Value>::Err(ErrorCode::kInvalidArgument, "NOT requires BOOLEAN operand");
      }
      return Value::Bool(!val.AsBool());
    case UnaryOp::kPlus:
      return val;
    case UnaryOp::kNegate:
      if (val.Type() == ColumnType::kInt32) {
        if (val.AsInt32() == std::numeric_limits<std::int32_t>::min()) {
          return Result<Value>::Err(ErrorCode::kOverflow, "INT32 negation overflow");
        }
        return Value::Int32(-val.AsInt32());
      }
      if (val.Type() == ColumnType::kInt64) {
        if (val.AsInt64() == std::numeric_limits<std::int64_t>::min()) {
          return Result<Value>::Err(ErrorCode::kOverflow, "INT64 negation overflow");
        }
        return Value::Int64(-val.AsInt64());
      }
      if (val.Type() == ColumnType::kFloat64) {
        return Value::Float64(-val.AsFloat64());
      }
      return Result<Value>::Err(ErrorCode::kInvalidArgument, "unary '-' requires numeric operand");
  }
  return Result<Value>::Err(ErrorCode::kInternalError, "unknown unary operator");
}

Result<Value> EvalBinaryValue(BinaryOp op, const Value& lhs, const Value& rhs) {
  if (op == BinaryOp::kAnd) {
    return TriBoolToValue(TriAnd(ValueToTriBool(lhs), ValueToTriBool(rhs)));
  }
  if (op == BinaryOp::kOr) {
    return TriBoolToValue(TriOr(ValueToTriBool(lhs), ValueToTriBool(rhs)));
  }

  if (lhs.IsNull() || rhs.IsNull()) {
    return Value::Null();
  }

  if (op == BinaryOp::kEq || op == BinaryOp::kNeq || op == BinaryOp::kLt ||
      op == BinaryOp::kLe || op == BinaryOp::kGt || op == BinaryOp::kGe) {
    return TriBoolToValue(CompareNonNull(op, lhs, rhs));
  }

  // Arithmetic
  const bool use_float =
      (lhs.Type() == ColumnType::kFloat64 || rhs.Type() == ColumnType::kFloat64);
  if (use_float) {
    const auto a = ToDouble(lhs);
    const auto b = ToDouble(rhs);
    if (!a.ok()) return a.error();
    if (!b.ok()) return b.error();
    switch (op) {
      case BinaryOp::kAdd:
        return Value::Float64(a.value() + b.value());
      case BinaryOp::kSub:
        return Value::Float64(a.value() - b.value());
      case BinaryOp::kMul:
        return Value::Float64(a.value() * b.value());
      case BinaryOp::kDiv:
        if (b.value() == 0.0) {
          return Result<Value>::Err(ErrorCode::kInvalidArgument, "division by zero");
        }
        return Value::Float64(a.value() / b.value());
      case BinaryOp::kMod:
        return Result<Value>::Err(ErrorCode::kInvalidArgument,
                                  "modulo operator not supported for DOUBLE");
      default:
        return Result<Value>::Err(ErrorCode::kInternalError, "unexpected operator");
    }
  }

  const auto a = ToInt64(lhs);
  const auto b = ToInt64(rhs);
  if (!a.ok()) return a.error();
  if (!b.ok()) return b.error();
  const std::int64_t av = a.value();
  const std::int64_t bv = b.value();

  switch (op) {
    case BinaryOp::kAdd: {
      const auto r = CheckedAdd<std::int64_t>(av, bv);
      if (!r.ok()) return r.error();
      return Value::Int64(r.value());
    }
    case BinaryOp::kSub: {
      const auto r = CheckedSub<std::int64_t>(av, bv);
      if (!r.ok()) return r.error();
      return Value::Int64(r.value());
    }
    case BinaryOp::kMul: {
      const auto r = CheckedMul<std::int64_t>(av, bv);
      if (!r.ok()) return r.error();
      return Value::Int64(r.value());
    }
    case BinaryOp::kDiv:
      if (bv == 0) {
        return Result<Value>::Err(ErrorCode::kInvalidArgument, "division by zero");
      }
      if (av == std::numeric_limits<std::int64_t>::min() && bv == -1) {
        return Result<Value>::Err(ErrorCode::kOverflow, "INT64 division overflow");
      }
      return Value::Int64(av / bv);
    case BinaryOp::kMod:
      if (bv == 0) {
        return Result<Value>::Err(ErrorCode::kInvalidArgument, "modulo by zero");
      }
      if (av == std::numeric_limits<std::int64_t>::min() && bv == -1) {
        return Result<Value>::Err(ErrorCode::kOverflow, "INT64 modulo overflow");
      }
      return Value::Int64(av % bv);
    default:
      return Result<Value>::Err(ErrorCode::kInternalError, "unexpected operator");
  }
}

int CompareValuesForSort(const Value& a, const Value& b) noexcept {
  if (a.IsNull() && b.IsNull()) return 0;
  if (a.IsNull()) return -1;
  if (b.IsNull()) return 1;

  const auto ta = a.Type();
  const auto tb = b.Type();
  if (ta == ColumnType::kBoolean && tb == ColumnType::kBoolean) {
    return (a.AsBool() == b.AsBool()) ? 0 : (a.AsBool() ? 1 : -1);
  }
  if (ta == ColumnType::kVarchar && tb == ColumnType::kVarchar) {
    const int c = a.AsVarchar().compare(b.AsVarchar());
    return (c < 0) ? -1 : (c > 0 ? 1 : 0);
  }
  if (ta == ColumnType::kFloat64 || tb == ColumnType::kFloat64) {
    const double da = ToDouble(a).value();
    const double db = ToDouble(b).value();
    if (std::isnan(da) && std::isnan(db)) return 0;
    if (std::isnan(da)) return -1;
    if (std::isnan(db)) return 1;
    return (da < db) ? -1 : (da > db ? 1 : 0);
  }
  const std::int64_t ia = ToInt64(a).value();
  const std::int64_t ib = ToInt64(b).value();
  return (ia < ib) ? -1 : (ia > ib ? 1 : 0);
}

}  // namespace reltran::sql
