#pragma once

#include <compare>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace tp::domain {

enum class DecimalError : std::uint8_t {
  syntax,   // malformed text (see parse)
  overflow, // value outside the int64 range of ten-thousandths
};

// Exact decimal with a fixed scale of 10^-4, stored as an int64 count of ten-thousandths
// (ADR-0005). Nothing is ever rounded: values that do not fit are errors.
class Decimal {
public:
  static constexpr int kPlaces = 4;
  static constexpr std::int64_t kScale = 10'000;

  constexpr Decimal() noexcept = default;

  // From a raw count of ten-thousandths, e.g. from_scaled(1'000'500) is 100.05.
  [[nodiscard]] static constexpr Decimal from_scaled(std::int64_t scaled) noexcept {
    return Decimal(scaled);
  }

  // Strict: accepts only -?\d+(\.\d{1,4})?. No '+', spaces, exponents or NaN.
  [[nodiscard]] static std::expected<Decimal, DecimalError> parse(std::string_view text) noexcept;

  // Canonical form: trailing zeros dropped ("100", "100.05"), never "-0".
  [[nodiscard]] std::string to_string() const;

  [[nodiscard]] constexpr std::int64_t scaled() const noexcept { return scaled_; }

  [[nodiscard]] std::expected<Decimal, DecimalError> add(Decimal other) const noexcept;
  [[nodiscard]] std::expected<Decimal, DecimalError> sub(Decimal other) const noexcept;
  [[nodiscard]] std::expected<Decimal, DecimalError> mul(std::int64_t factor) const noexcept;

  // True if this is a whole multiple of step. A step <= 0 is never satisfied.
  [[nodiscard]] constexpr bool is_multiple_of(Decimal step) const noexcept {
    return step.scaled_ > 0 && scaled_ % step.scaled_ == 0;
  }

  friend constexpr auto operator<=>(const Decimal &, const Decimal &) noexcept = default;

private:
  explicit constexpr Decimal(std::int64_t scaled) noexcept : scaled_(scaled) {}

  std::int64_t scaled_ = 0;
};

// Stable lower_snake_case name, as used in tests/vectors/decimal.tsv.
[[nodiscard]] std::string_view to_string(DecimalError error) noexcept;

} // namespace tp::domain
