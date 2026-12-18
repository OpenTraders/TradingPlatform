#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace tp::domain;
using enum OrderParamsError;

constexpr std::optional<OrderParamsError> kOk = std::nullopt;

struct Row {
  OrderType type;
  std::string_view price;   // "" means not given
  std::string_view trigger; // "" means not given
  std::optional<std::int64_t> quantity;
  Purpose purpose;
  std::optional<OrderParamsError> error;
};

std::optional<Decimal> decimal_or_none(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  const auto value = Decimal::parse(text);
  EXPECT_TRUE(value.has_value()) << "bad Decimal in row: '" << text << "'";
  return value ? std::optional(*value) : std::nullopt;
}

// By default lot size 75 and tick 0.05, as for a NIFTY future.
void expect_rows(const std::vector<Row> &rows, Decimal tick = Decimal::from_scaled(500),
                 Quantity lot = Quantity(75)) {
  const auto id = InstrumentId::parse("NFO:NIFTY26NOVFUT");
  if (!id) {
    FAIL() << "bad instrument id";
  }
  const InstrumentSpec spec{.id = *id, .tick_size = tick, .lot_size = lot};
  for (const Row &row : rows) {
    SCOPED_TRACE(std::string(to_string(row.type)) + " price '" + std::string(row.price) +
                 "' trigger '" + std::string(row.trigger) + "' quantity " +
                 (row.quantity ? std::to_string(*row.quantity) : "none") + " " +
                 std::string(to_string(row.purpose)));
    std::optional<Quantity> quantity;
    if (row.quantity) {
      quantity = Quantity(*row.quantity);
    }
    const OrderParams params{.instrument = spec.id,
                             .product = Product::normal,
                             .side = Side::buy,
                             .type = row.type,
                             .purpose = row.purpose,
                             .quantity = quantity,
                             .price = decimal_or_none(row.price),
                             .trigger = decimal_or_none(row.trigger)};
    const auto result = validate(params, spec);
    EXPECT_EQ(result ? kOk : std::optional(result.error()), row.error);
  }
}

TEST(OrderParams, PricesPerOrderType) {
  using enum OrderType;
  expect_rows({
      {market, "", "", 75, Purpose::order, kOk},
      {market, "100", "", 75, Purpose::order, price_forbidden},
      {market, "", "99.5", 75, Purpose::order, trigger_forbidden},
      {limit, "100.05", "", 75, Purpose::order, kOk},
      {limit, "", "", 75, Purpose::order, price_required},
      {limit, "100.05", "99.5", 75, Purpose::order, trigger_forbidden},
      {sl, "100", "99.5", 75, Purpose::order, kOk},
      {sl, "", "99.5", 75, Purpose::order, price_required},
      {sl, "100", "", 75, Purpose::order, trigger_required},
      {sl_m, "", "99.5", 75, Purpose::order, kOk},
      {sl_m, "100", "99.5", 75, Purpose::order, price_forbidden},
      {sl_m, "", "", 75, Purpose::order, trigger_required},
  });
}

TEST(OrderParams, TickMultiples) {
  using enum OrderType;
  expect_rows({
      {limit, "100.05", "", 75, Purpose::order, kOk},
      {limit, "100.0500", "", 75, Purpose::order, kOk},
      {limit, "0.05", "", 75, Purpose::order, kOk},
      {limit, "100.03", "", 75, Purpose::order, price_invalid},
      {limit, "0", "", 75, Purpose::order, price_invalid},
      {limit, "-100", "", 75, Purpose::order, price_invalid},
      {sl, "100", "99.97", 75, Purpose::order, trigger_invalid},
      {sl_m, "", "0", 75, Purpose::order, trigger_invalid},
      {sl_m, "", "-99.5", 75, Purpose::order, trigger_invalid},
      {sl_m, "", "99.97", 75, Purpose::order, trigger_invalid},
  });
}

TEST(OrderParams, LotMultiplesAndOmittedQuantity) {
  using enum OrderType;
  expect_rows({
      {market, "", "", 75, Purpose::order, kOk},
      {market, "", "", 150, Purpose::close, kOk},
      {market, "", "", 100, Purpose::order, quantity_invalid},
      {market, "", "", 0, Purpose::order, quantity_invalid},
      {market, "", "", -75, Purpose::close, quantity_invalid},
      {market, "", "", std::nullopt, Purpose::order, quantity_required},
      {market, "", "", std::nullopt, Purpose::close, kOk},
      {sl_m, "", "99.5", std::nullopt, Purpose::stoploss, kOk},
      {limit, "110", "", std::nullopt, Purpose::target, kOk},
  });
}

// Prices are checked before quantity; the first failure is reported.
TEST(OrderParams, FirstFailureWins) {
  expect_rows({{OrderType::limit, "", "", 100, Purpose::order, price_required}});
}

// A spec with a step of 0 accepts nothing, so a bad registry entry fails closed.
TEST(OrderParams, ZeroStepsFailClosed) {
  expect_rows({{OrderType::limit, "100", "", 75, Purpose::order, price_invalid}}, Decimal{});
  expect_rows({{OrderType::market, "", "", 75, Purpose::order, quantity_invalid}},
              Decimal::from_scaled(500), Quantity(0));
}

} // namespace
