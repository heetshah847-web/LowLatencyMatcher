#pragma once

// FROZEN CONTRACT (P1). Changing this header is its own serial step; every
// lane rebases afterwards.

#include <compare>
#include <cstddef>
#include <functional>
#include <ostream>

namespace ome {

// A distinct type wrapping T, so that an OrderId can't be passed where a
// SymbolId is expected and a Price can't be swapped with a Quantity.
// Construction from T is explicit. With Arithmetic = true, + and - between
// two values of the same strong type are allowed.
template <class T, class Tag, bool Arithmetic = false>
class StrongType {
 public:
  using value_type = T;

  constexpr StrongType() noexcept = default;
  constexpr explicit StrongType(T value) noexcept : value_(value) {}

  [[nodiscard]] constexpr T value() const noexcept { return value_; }

  friend constexpr bool operator==(const StrongType&,
                                   const StrongType&) = default;
  friend constexpr auto operator<=>(const StrongType&,
                                    const StrongType&) = default;

  friend constexpr StrongType operator+(StrongType a, StrongType b) noexcept
    requires Arithmetic
  {
    return StrongType{static_cast<T>(a.value_ + b.value_)};
  }
  friend constexpr StrongType operator-(StrongType a, StrongType b) noexcept
    requires Arithmetic
  {
    return StrongType{static_cast<T>(a.value_ - b.value_)};
  }
  friend constexpr StrongType operator-(StrongType a) noexcept
    requires Arithmetic
  {
    return StrongType{static_cast<T>(-a.value_)};
  }
  constexpr StrongType& operator+=(StrongType other) noexcept
    requires Arithmetic
  {
    value_ = static_cast<T>(value_ + other.value_);
    return *this;
  }
  constexpr StrongType& operator-=(StrongType other) noexcept
    requires Arithmetic
  {
    value_ = static_cast<T>(value_ - other.value_);
    return *this;
  }

  friend std::ostream& operator<<(std::ostream& os, const StrongType& v) {
    return os << +v.value_;
  }

 private:
  T value_{};
};

}  // namespace ome

namespace std {

template <class T, class Tag, bool Arithmetic>
struct hash<ome::StrongType<T, Tag, Arithmetic>> {
  std::size_t operator()(
      const ome::StrongType<T, Tag, Arithmetic>& v) const noexcept {
    return std::hash<T>{}(v.value());
  }
};

}  // namespace std
