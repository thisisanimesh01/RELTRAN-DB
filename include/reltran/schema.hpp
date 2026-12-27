#pragma once

#include "reltran/error.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace reltran {

enum class ColumnType : std::uint8_t {
  kBoolean = 1,
  kInt32 = 2,
  kInt64 = 3,
  kFloat64 = 4,
  kVarchar = 5,
};

[[nodiscard]] std::string_view ColumnTypeName(ColumnType type) noexcept;

struct Column {
  std::string name;
  ColumnType type{ColumnType::kInt64};
  bool nullable{true};
  std::uint32_t max_length{0};  // Used for kVarchar (0 = unbounded up to page limit)

  bool operator==(const Column&) const = default;
};

class Value {
 public:
  using Storage =
      std::variant<std::monostate, bool, std::int32_t, std::int64_t, double, std::string>;

  Value() = default;
  static Value Null() { return Value(); }
  static Value Bool(bool v) { return Value(Storage{v}); }
  static Value Int32(std::int32_t v) { return Value(Storage{v}); }
  static Value Int64(std::int64_t v) { return Value(Storage{v}); }
  static Value Float64(double v) { return Value(Storage{v}); }
  static Value Varchar(std::string v) { return Value(Storage{std::move(v)}); }

  [[nodiscard]] bool IsNull() const noexcept { return storage_.index() == 0; }
  [[nodiscard]] std::optional<ColumnType> Type() const noexcept;

  [[nodiscard]] bool AsBool() const { return std::get<bool>(storage_); }
  [[nodiscard]] std::int32_t AsInt32() const { return std::get<std::int32_t>(storage_); }
  [[nodiscard]] std::int64_t AsInt64() const { return std::get<std::int64_t>(storage_); }
  [[nodiscard]] double AsFloat64() const { return std::get<double>(storage_); }
  [[nodiscard]] const std::string& AsVarchar() const { return std::get<std::string>(storage_); }

  bool operator==(const Value&) const = default;

 private:
  explicit Value(Storage s) : storage_(std::move(s)) {}
  Storage storage_;
};

/// Ordered collection of Columns with tuple encoding/decoding and schema serialization.
class Schema {
 public:
  Schema() = default;
  explicit Schema(std::vector<Column> columns) : columns_(std::move(columns)) {}

  [[nodiscard]] Status Validate() const;
  [[nodiscard]] const std::vector<Column>& Columns() const noexcept { return columns_; }
  [[nodiscard]] std::size_t ColumnCount() const noexcept { return columns_.size(); }
  [[nodiscard]] std::optional<std::size_t> FindColumn(std::string_view name) const noexcept;

  [[nodiscard]] Result<std::vector<std::byte>> EncodeTuple(
      std::span<const Value> values) const;
  [[nodiscard]] Result<std::vector<Value>> DecodeTuple(
      std::span<const std::byte> bytes) const;

  [[nodiscard]] Result<std::vector<std::byte>> Serialize() const;
  [[nodiscard]] static Result<Schema> Deserialize(std::span<const std::byte> bytes);

  bool operator==(const Schema&) const = default;

 private:
  std::vector<Column> columns_;
};

}  // namespace reltran
