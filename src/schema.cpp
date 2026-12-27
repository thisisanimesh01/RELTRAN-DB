#include "reltran/schema.hpp"

#include "reltran/config.hpp"
#include "reltran/serialization.hpp"

#include <cstring>
#include <unordered_set>

namespace reltran {

std::string_view ColumnTypeName(ColumnType type) noexcept {
  switch (type) {
    case ColumnType::kBoolean:
      return "BOOLEAN";
    case ColumnType::kInt32:
      return "INT32";
    case ColumnType::kInt64:
      return "INT64";
    case ColumnType::kFloat64:
      return "FLOAT64";
    case ColumnType::kVarchar:
      return "VARCHAR";
  }
  return "UNKNOWN";
}

std::optional<ColumnType> Value::Type() const noexcept {
  switch (storage_.index()) {
    case 1:
      return ColumnType::kBoolean;
    case 2:
      return ColumnType::kInt32;
    case 3:
      return ColumnType::kInt64;
    case 4:
      return ColumnType::kFloat64;
    case 5:
      return ColumnType::kVarchar;
    default:
      return std::nullopt;
  }
}

Status Schema::Validate() const {
  if (columns_.empty()) {
    return Status::Err(ErrorCode::kInvalidArgument, "schema must have at least one column");
  }
  if (columns_.size() > 1024) {
    return Status::Err(ErrorCode::kOutOfRange, "schema exceeds maximum column count");
  }
  std::unordered_set<std::string_view> seen;
  for (const auto& col : columns_) {
    if (const Status s = ValidateIdentifier(col.name); !s.ok()) {
      return s;
    }
    if (!seen.insert(col.name).second) {
      return Status::Err(ErrorCode::kAlreadyExists, "duplicate column name in schema");
    }
    if (col.type < ColumnType::kBoolean || col.type > ColumnType::kVarchar) {
      return Status::Err(ErrorCode::kInvalidArgument, "invalid column type");
    }
  }
  return Status::Ok();
}

std::optional<std::size_t> Schema::FindColumn(std::string_view name) const noexcept {
  for (std::size_t i = 0; i < columns_.size(); ++i) {
    if (columns_[i].name == name) {
      return i;
    }
  }
  return std::nullopt;
}

Result<std::vector<std::byte>> Schema::EncodeTuple(std::span<const Value> values) const {
  if (values.size() != columns_.size()) {
    return Result<std::vector<std::byte>>::Err(ErrorCode::kInvalidArgument,
                                               "value count does not match schema");
  }

  const std::size_t bitmap_bytes = (columns_.size() + 7U) / 8U;
  std::vector<std::byte> null_bitmap(bitmap_bytes, std::byte{0});

  BinaryWriter body;
  for (std::size_t i = 0; i < columns_.size(); ++i) {
    const auto& col = columns_[i];
    const auto& val = values[i];

    if (val.IsNull()) {
      if (!col.nullable) {
        return Result<std::vector<std::byte>>::Err(ErrorCode::kInvalidArgument,
                                                   "null value for non-nullable column");
      }
      null_bitmap[i / 8U] |= static_cast<std::byte>(1U << (i % 8U));
      continue;
    }

    if (val.Type() != col.type) {
      return Result<std::vector<std::byte>>::Err(ErrorCode::kInvalidArgument,
                                                 "value type does not match column type");
    }

    switch (col.type) {
      case ColumnType::kBoolean:
        body.WriteU8(val.AsBool() ? 1U : 0U);
        break;
      case ColumnType::kInt32:
        body.WriteI32(val.AsInt32());
        break;
      case ColumnType::kInt64:
        body.WriteI64(val.AsInt64());
        break;
      case ColumnType::kFloat64: {
        std::uint64_t bits = 0;
        const double d = val.AsFloat64();
        std::memcpy(&bits, &d, sizeof(double));
        body.WriteU64(bits);
        break;
      }
      case ColumnType::kVarchar: {
        const auto& str = val.AsVarchar();
        if (col.max_length > 0 && str.size() > col.max_length) {
          return Result<std::vector<std::byte>>::Err(ErrorCode::kOutOfRange,
                                                     "varchar exceeds column max_length");
        }
        if (const Status s = body.WriteString(str); !s.ok()) {
          return s.error();
        }
        break;
      }
    }
  }

  BinaryWriter out(bitmap_bytes + body.Size());
  out.WriteRawBytes(null_bitmap);
  out.WriteRawBytes(body.View());
  return out.TakeBuffer();
}

Result<std::vector<Value>> Schema::DecodeTuple(std::span<const std::byte> bytes) const {
  const std::size_t bitmap_bytes = (columns_.size() + 7U) / 8U;
  BinaryReader reader(bytes);
  if (reader.Remaining() < bitmap_bytes) {
    return Result<std::vector<Value>>::Err(ErrorCode::kCorruptedData,
                                           "truncated tuple null bitmap");
  }
  std::vector<std::byte> null_bitmap(bitmap_bytes);
  if (const Status s = reader.ReadRawBytes(null_bitmap); !s.ok()) {
    return s.error();
  }

  std::vector<Value> values;
  values.reserve(columns_.size());
  for (std::size_t i = 0; i < columns_.size(); ++i) {
    const bool is_null =
        (std::to_integer<std::uint8_t>(null_bitmap[i / 8U]) & (1U << (i % 8U))) != 0U;
    if (is_null) {
      values.push_back(Value::Null());
      continue;
    }

    const auto& col = columns_[i];
    switch (col.type) {
      case ColumnType::kBoolean: {
        const auto b = reader.ReadU8();
        if (!b.ok()) return b.error();
        values.push_back(Value::Bool(b.value() != 0U));
        break;
      }
      case ColumnType::kInt32: {
        const auto v = reader.ReadI32();
        if (!v.ok()) return v.error();
        values.push_back(Value::Int32(v.value()));
        break;
      }
      case ColumnType::kInt64: {
        const auto v = reader.ReadI64();
        if (!v.ok()) return v.error();
        values.push_back(Value::Int64(v.value()));
        break;
      }
      case ColumnType::kFloat64: {
        const auto bits = reader.ReadU64();
        if (!bits.ok()) return bits.error();
        double d = 0.0;
        const std::uint64_t raw = bits.value();
        std::memcpy(&d, &raw, sizeof(double));
        values.push_back(Value::Float64(d));
        break;
      }
      case ColumnType::kVarchar: {
        const auto s = reader.ReadString();
        if (!s.ok()) return s.error();
        values.push_back(Value::Varchar(s.value()));
        break;
      }
    }
  }
  if (reader.Remaining() != 0) {
    return Result<std::vector<Value>>::Err(ErrorCode::kCorruptedData,
                                           "trailing bytes in encoded tuple");
  }
  return values;
}

Result<std::vector<std::byte>> Schema::Serialize() const {
  if (const Status s = Validate(); !s.ok()) {
    return s.error();
  }
  BinaryWriter writer;
  writer.WriteU32(static_cast<std::uint32_t>(columns_.size()));
  for (const auto& col : columns_) {
    if (const Status s = writer.WriteString(col.name); !s.ok()) return s.error();
    writer.WriteU8(static_cast<std::uint8_t>(col.type));
    writer.WriteU8(col.nullable ? 1U : 0U);
    writer.WriteU32(col.max_length);
  }
  return writer.TakeBuffer();
}

Result<Schema> Schema::Deserialize(std::span<const std::byte> bytes) {
  BinaryReader reader(bytes);
  const auto count = reader.ReadU32();
  if (!count.ok()) return count.error();
  if (count.value() == 0 || count.value() > 1024) {
    return Result<Schema>::Err(ErrorCode::kCorruptedData, "invalid column count in schema");
  }

  std::vector<Column> cols;
  cols.reserve(count.value());
  for (std::uint32_t i = 0; i < count.value(); ++i) {
    const auto name = reader.ReadString(256);
    if (!name.ok()) return name.error();
    const auto type = reader.ReadU8();
    if (!type.ok()) return type.error();
    const auto nullable = reader.ReadU8();
    if (!nullable.ok()) return nullable.error();
    const auto max_len = reader.ReadU32();
    if (!max_len.ok()) return max_len.error();

    cols.push_back(Column{name.value(), static_cast<ColumnType>(type.value()),
                          nullable.value() != 0U, max_len.value()});
  }
  Schema schema(std::move(cols));
  if (const Status s = schema.Validate(); !s.ok()) {
    return s.error();
  }
  return schema;
}

}  // namespace reltran
