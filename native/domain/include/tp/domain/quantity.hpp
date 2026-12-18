#pragma once

#include <compare>
#include <cstdint>
#include <expected>

namespace tp::domain {

enum class QuantityError : std::uint8_t {
  overflow, // result outside the int64 range
};

// Count of units, i.e. shares or contracts, never lots (ADR-0005). Positive in requests, signed
// in positions. Arithmetic never wraps: results that do not fit are errors.
class Quantity {
public:
  constexpr Quantity() noexcept = default;
  explicit constexpr Quantity(std::int64_t units) noexcept : units_(units) {}

  [[nodiscard]] constexpr std::int64_t units() const noexcept { return units_; }

  [[nodiscard]] std::expected<Quantity, QuantityError> add(Quantity other) const noexcept;
  [[nodiscard]] std::expected<Quantity, QuantityError> sub(Quantity other) const noexcept;

  // True if this is a whole number of lots. A lot <= 0 is never satisfied.
  [[nodiscard]] constexpr bool is_multiple_of(Quantity lot) const noexcept {
    return lot.units_ > 0 && units_ % lot.units_ == 0;
  }

  friend constexpr auto operator<=>(const Quantity &, const Quantity &) noexcept = default;

private:
  std::int64_t units_ = 0;
};

} // namespace tp::domain
