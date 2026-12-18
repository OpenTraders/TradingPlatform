#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <expected>
#include <optional>

namespace tp::domain {

// The fields of an order as sent. An absent price, trigger or quantity is "not given", which is
// different from zero. Side is always required (ADR-0006), also when quantity is omitted.
// The enums have no default on purpose, so a missing field fails to compile (no default
// constructor via InstrumentId, -Wmissing-field-initializers) instead of becoming buy/market.
struct OrderParams { // NOLINT(cppcoreguidelines-pro-type-member-init): see above
  InstrumentId instrument;
  Product product;
  Side side;
  OrderType type;
  Purpose purpose;
  std::optional<Quantity> quantity; // omitted: full-position exit
  std::optional<Decimal> price;
  std::optional<Decimal> trigger;
  friend bool operator==(const OrderParams &, const OrderParams &) = default;
};

// An order's terms, as absolute values (not deltas); see adapters::OrderTerms.
struct OrderTerms {
  // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::optional<Quantity> quantity{};
  std::optional<Decimal> price{};
  std::optional<Decimal> trigger{};
  // NOLINTEND(readability-redundant-member-init)
};

// params with the price and trigger of terms where given (a modify's); quantity is unchanged.
[[nodiscard]] OrderParams repriced(OrderParams params, const OrderTerms &terms);

// Each is RejectCode::invalid_argument on the wire.
enum class OrderParamsError : std::uint8_t {
  price_required,    // LIMIT or SL without a price
  price_forbidden,   // MARKET or SL_M with a price
  trigger_required,  // SL or SL_M without a trigger
  trigger_forbidden, // MARKET or LIMIT with a trigger
  price_invalid,     // not > 0, or not a multiple of the tick size
  trigger_invalid,   // not > 0, or not a multiple of the tick size
  quantity_required, // omitted for purpose ORDER
  quantity_invalid,  // not > 0, or not a multiple of the lot size
};

// Step 1 of the engine checks (ADR-0005), in the order listed above; the first failure is
// returned. spec must be the one for params.instrument. Checks that need engine state (unknown
// instrument, caps, and whether the side opposes the platform position) are not done here.
[[nodiscard]] std::expected<void, OrderParamsError> validate(const OrderParams &params,
                                                             const InstrumentSpec &spec) noexcept;

} // namespace tp::domain
