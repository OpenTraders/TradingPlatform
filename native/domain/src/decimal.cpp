#include "tp/domain/decimal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace tp::domain {

namespace {

bool all_digits(std::string_view text) noexcept {
  return !text.empty() && std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; });
}

// magnitude = magnitude * 10 + digit; false on uint64 overflow.
bool push_digit(std::uint64_t &magnitude, unsigned digit) noexcept {
  return !__builtin_mul_overflow(magnitude, 10U, &magnitude) &&
         !__builtin_add_overflow(magnitude, digit, &magnitude);
}

} // namespace

std::expected<Decimal, DecimalError> Decimal::parse(std::string_view text) noexcept {
  const bool negative = text.starts_with('-');
  if (negative) {
    text.remove_prefix(1);
  }
  const std::size_t dot = text.find('.');
  const std::string_view whole = text.substr(0, dot);
  const bool has_dot = dot != std::string_view::npos;
  const std::string_view frac = has_dot ? text.substr(dot + 1) : std::string_view{};
  const bool frac_ok = !has_dot || (frac.size() <= kPlaces && all_digits(frac));
  if (!all_digits(whole) || !frac_ok) {
    return std::unexpected(DecimalError::syntax);
  }

  std::uint64_t magnitude = 0;
  for (const char c : whole) {
    if (!push_digit(magnitude, static_cast<unsigned>(c - '0'))) {
      return std::unexpected(DecimalError::overflow);
    }
  }
  for (std::size_t i = 0; i < kPlaces; ++i) {
    const unsigned digit = i < frac.size() ? static_cast<unsigned>(frac[i] - '0') : 0U;
    if (!push_digit(magnitude, digit)) {
      return std::unexpected(DecimalError::overflow);
    }
  }

  constexpr auto kMax = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
  if (magnitude > (negative ? kMax + 1 : kMax)) {
    return std::unexpected(DecimalError::overflow);
  }
  // Unsigned negation wraps; the conversion to int64 is modular (C++20), so -2^63 is exact.
  return Decimal(static_cast<std::int64_t>(negative ? std::uint64_t{0} - magnitude : magnitude));
}

std::string Decimal::to_string() const {
  const auto bits = static_cast<std::uint64_t>(scaled_);
  const std::uint64_t magnitude = scaled_ < 0 ? std::uint64_t{0} - bits : bits;
  constexpr auto kUScale = static_cast<std::uint64_t>(kScale);

  std::string out = scaled_ < 0 ? "-" : "";
  out += std::to_string(magnitude / kUScale);
  if (const std::uint64_t frac = magnitude % kUScale; frac != 0) {
    std::string digits = std::to_string(kUScale + frac).substr(1); // zero-padded to kPlaces
    digits.erase(digits.find_last_not_of('0') + 1);
    out += '.';
    out += digits;
  }
  return out;
}

std::expected<Decimal, DecimalError> Decimal::add(Decimal other) const noexcept {
  std::int64_t result = 0;
  if (__builtin_add_overflow(scaled_, other.scaled_, &result)) {
    return std::unexpected(DecimalError::overflow);
  }
  return Decimal(result);
}

std::expected<Decimal, DecimalError> Decimal::sub(Decimal other) const noexcept {
  std::int64_t result = 0;
  if (__builtin_sub_overflow(scaled_, other.scaled_, &result)) {
    return std::unexpected(DecimalError::overflow);
  }
  return Decimal(result);
}

std::expected<Decimal, DecimalError> Decimal::mul(std::int64_t factor) const noexcept {
  std::int64_t result = 0;
  if (__builtin_mul_overflow(scaled_, factor, &result)) {
    return std::unexpected(DecimalError::overflow);
  }
  return Decimal(result);
}

std::string_view to_string(DecimalError error) noexcept {
  switch (error) {
  case DecimalError::syntax:
    return "syntax";
  case DecimalError::overflow:
    return "overflow";
  }
  std::unreachable();
}

} // namespace tp::domain
