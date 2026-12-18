#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <optional>
#include <string>

namespace tp::domain::test {

// NOLINTBEGIN(bugprone-unchecked-optional-access): the ids are valid literals
// A buy 100 limit order in the given status; broker order id "B1" unless PENDING_SUBMIT/UNKNOWN.
inline Order order_in(OrderStatus status) {
  const bool sent = status != OrderStatus::pending_submit && status != OrderStatus::unknown;
  return Order{
      .engine_order_id = 7,
      .scope = "s1",
      .request_key = RequestKey::parse("order-1").value(),
      .params = {.instrument = InstrumentId::parse("NSE:INFY").value(),
                 .product = Product::intraday,
                 .side = Side::buy,
                 .type = OrderType::limit,
                 .purpose = Purpose::order,
                 .quantity = Quantity(100),
                 .price = Decimal::parse("1500").value(),
                 .trigger = std::nullopt},
      .resolved = {.side = Side::buy, .quantity = Quantity(100)},
      .status = status,
      .broker_order_id = sent ? std::optional<std::string>("B1") : std::nullopt,
  };
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace tp::domain::test
