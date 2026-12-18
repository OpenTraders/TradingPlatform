#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <expected>

namespace tp::domain {

std::expected<Quantity, QuantityError> Quantity::add(Quantity other) const noexcept {
  std::int64_t result = 0;
  if (__builtin_add_overflow(units_, other.units_, &result)) {
    return std::unexpected(QuantityError::overflow);
  }
  return Quantity(result);
}

std::expected<Quantity, QuantityError> Quantity::sub(Quantity other) const noexcept {
  std::int64_t result = 0;
  if (__builtin_sub_overflow(units_, other.units_, &result)) {
    return std::unexpected(QuantityError::overflow);
  }
  return Quantity(result);
}

} // namespace tp::domain
