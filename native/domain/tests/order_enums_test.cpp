#include "tp/domain/order_enums.hpp"

#include <gtest/gtest.h>
#include <initializer_list>
#include <optional>
#include <string_view>

namespace {

using tp::domain::OrderStatus;

// names lists every enumerator in proto order, so the value of names[i] is i + 1 (0 is
// *_UNSPECIFIED). parse(name) must give that value and to_string(value) the name.
template <typename E>
void expect_round_trips(std::optional<E> (*parse)(std::string_view) noexcept,
                        std::initializer_list<std::string_view> names) {
  int number = 0;
  for (const std::string_view name : names) {
    const auto value = static_cast<E>(++number);
    ASSERT_EQ(parse(name), value) << "'" << name << "' should be " << number;
    EXPECT_EQ(tp::domain::to_string(value), name);
  }
  for (const std::string_view bad :
       {"", "BUY", "SIDE_BUY", "Market", " buy", "buy ", "bu", "buyy", "unspecified"}) {
    EXPECT_EQ(parse(bad), std::nullopt) << "'" << bad << "'";
  }
  EXPECT_EQ(parse(std::string_view{"buy\0", 4}), std::nullopt);
}

TEST(Enums, RoundTripInProtoOrder) {
  using namespace tp::domain;
  expect_round_trips(parse_side, {"buy", "sell"});
  expect_round_trips(parse_order_type, {"market", "limit", "sl", "sl_m"});
  expect_round_trips(parse_product, {"intraday", "delivery", "normal"});
  expect_round_trips(parse_purpose, {"order", "close", "stoploss", "target"});
  expect_round_trips(parse_order_status, {"pending_submit", "working", "partially_filled", "filled",
                                          "rejected", "cancelled", "expired", "unknown"});
}

TEST(Enums, NamesDoNotCrossEnums) {
  EXPECT_EQ(tp::domain::parse_side("working"), std::nullopt);
  EXPECT_EQ(tp::domain::parse_order_status("buy"), std::nullopt);
  EXPECT_EQ(tp::domain::parse_purpose("market"), std::nullopt);
}

TEST(Enums, TerminalStatuses) {
  using enum OrderStatus;
  for (const OrderStatus status : {filled, rejected, cancelled, expired}) {
    EXPECT_TRUE(tp::domain::is_terminal(status)) << tp::domain::to_string(status);
  }
  for (const OrderStatus status : {pending_submit, working, partially_filled, unknown}) {
    EXPECT_FALSE(tp::domain::is_terminal(status)) << tp::domain::to_string(status);
  }
}

} // namespace
