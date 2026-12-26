#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <ostream>

namespace reltran {

/// Strongly typed identifier wrapper preventing accidental mixing of distinct ID domains.
template <typename Tag, typename ValueType, ValueType InvalidValue = std::numeric_limits<ValueType>::max()>
class StrongId {
 public:
  using value_type = ValueType;
  static constexpr ValueType kInvalidValue = InvalidValue;

  constexpr StrongId() noexcept : value_(InvalidValue) {}
  constexpr explicit StrongId(ValueType value) noexcept : value_(value) {}

  [[nodiscard]] static constexpr StrongId Invalid() noexcept { return StrongId(InvalidValue); }

  [[nodiscard]] constexpr ValueType value() const noexcept { return value_; }
  [[nodiscard]] constexpr bool IsValid() const noexcept { return value_ != InvalidValue; }

  constexpr auto operator<=>(const StrongId&) const noexcept = default;
  constexpr bool operator==(const StrongId&) const noexcept = default;

 private:
  ValueType value_;
};

template <typename Tag, typename ValueType, ValueType InvalidValue>
inline std::ostream& operator<<(std::ostream& os,
                                const StrongId<Tag, ValueType, InvalidValue>& id) {
  return os << id.value();
}

namespace detail {
struct PageIdTag {};
struct SlotIdTag {};
struct TxnIdTag {};
struct TableIdTag {};
struct IndexIdTag {};
struct LsnTag {};
struct FileOffsetTag {};
}  // namespace detail

using PageId = StrongId<detail::PageIdTag, std::uint32_t>;
using SlotId = StrongId<detail::SlotIdTag, std::uint16_t>;
using TxnId = StrongId<detail::TxnIdTag, std::uint64_t, 0>;
using TableId = StrongId<detail::TableIdTag, std::uint32_t, 0>;
using IndexId = StrongId<detail::IndexIdTag, std::uint32_t, 0>;
using Lsn = StrongId<detail::LsnTag, std::uint64_t, 0>;
using FileOffset =
    StrongId<detail::FileOffsetTag, std::uint64_t, std::numeric_limits<std::uint64_t>::max()>;

/// Physical location of a record within a slotted page.
struct RecordId {
  PageId page_id{PageId::Invalid()};
  SlotId slot_id{SlotId::Invalid()};

  [[nodiscard]] constexpr bool IsValid() const noexcept {
    return page_id.IsValid() && slot_id.IsValid();
  }

  constexpr auto operator<=>(const RecordId&) const noexcept = default;
  constexpr bool operator==(const RecordId&) const noexcept = default;
};

inline std::ostream& operator<<(std::ostream& os, const RecordId& rid) {
  return os << '(' << rid.page_id << ", " << rid.slot_id << ')';
}

}  // namespace reltran

template <typename Tag, typename ValueType, ValueType InvalidValue>
struct std::hash<reltran::StrongId<Tag, ValueType, InvalidValue>> {
  std::size_t operator()(
      const reltran::StrongId<Tag, ValueType, InvalidValue>& id) const noexcept {
    return std::hash<ValueType>{}(id.value());
  }
};

template <>
struct std::hash<reltran::RecordId> {
  std::size_t operator()(const reltran::RecordId& rid) const noexcept {
    const std::size_t h1 = std::hash<reltran::PageId>{}(rid.page_id);
    const std::size_t h2 = std::hash<reltran::SlotId>{}(rid.slot_id);
    return h1 ^ (h2 + 0x9e3779b9U + (h1 << 6U) + (h1 >> 2U));
  }
};
