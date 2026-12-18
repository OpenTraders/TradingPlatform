#include "tp/domain/order_params.hpp"

#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"

#include <expected>
#include <utility>

namespace tp::domain {

namespace {

struct PriceFields {
  bool price = false;
  bool trigger = false;
};

PriceFields required_fields(OrderType type) noexcept {
  switch (type) {
  case OrderType::market:
    return {.price = false, .trigger = false};
  case OrderType::limit:
    return {.price = true, .trigger = false};
  case OrderType::sl:
    return {.price = true, .trigger = true};
  case OrderType::sl_m:
    return {.price = false, .trigger = true};
  }
  std::unreachable();
}

bool on_tick(Decimal value, Decimal tick) noexcept {
  return value > Decimal{} && value.is_multiple_of(tick);
}

} // namespace

std::expected<void, OrderParamsError> validate(const OrderParams &params,
                                               const InstrumentSpec &spec) noexcept {
  using enum OrderParamsError;
  const PriceFields required = required_fields(params.type);
  if (params.price.has_value() != required.price) {
    return std::unexpected(required.price ? price_required : price_forbidden);
  }
  if (params.trigger.has_value() != required.trigger) {
    return std::unexpected(required.trigger ? trigger_required : trigger_forbidden);
  }
  if (params.price && !on_tick(*params.price, spec.tick_size)) {
    return std::unexpected(price_invalid);
  }
  if (params.trigger && !on_tick(*params.trigger, spec.tick_size)) {
    return std::unexpected(trigger_invalid);
  }
  if (!params.quantity) {
    if (params.purpose == Purpose::order) {
      return std::unexpected(quantity_required);
    }
  } else if (params.quantity->units() <= 0 || !params.quantity->is_multiple_of(spec.lot_size)) {
    return std::unexpected(quantity_invalid);
  }
  return {};
}

OrderParams repriced(OrderParams params, const OrderTerms &terms) {
  params.price = terms.price ? terms.price : params.price;
  params.trigger = terms.trigger ? terms.trigger : params.trigger;
  return params;
}

} // namespace tp::domain
