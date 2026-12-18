#include "tp/domain/order_cap.hpp"

#include "tp/domain/decimal.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"

#include <expected>
#include <optional>

namespace tp::domain {

std::expected<void, RejectCode> check_cap(const OrderCap &cap, const OrderParams &params,
                                          Quantity quantity,
                                          std::optional<Decimal> last_price) noexcept {
  using enum RejectCode;
  if (quantity <= Quantity{}) {
    return std::unexpected(invalid_argument);
  }
  if (quantity > cap.max_quantity) { // needs no price, and is permanent (a tick may still come)
    return std::unexpected(cap_quantity);
  }
  std::optional<Decimal> reference = params.price;
  if (!reference) {
    reference = params.type == OrderType::sl_m ? params.trigger : last_price;
  }
  if (!reference || *reference <= Decimal{}) {
    return std::unexpected(no_reference_price);
  }
  // Both factors are > 0 here, so an overflow means a value above any cap that fits a Decimal.
  const auto value = reference->mul(quantity.units());
  if (!value || *value > cap.max_value) {
    return std::unexpected(cap_value);
  }
  return {};
}

} // namespace tp::domain
