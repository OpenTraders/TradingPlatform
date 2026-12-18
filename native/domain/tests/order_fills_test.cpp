#include "order_fixture.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <string>
#include <utility>

namespace {

using namespace tp::domain;
using enum OrderStatus;
using test::order_in;

Fill fill(std::string id, std::int64_t quantity, Side side = Side::buy) {
  return {.broker_fill_id = std::move(id),
          .side = side,
          .quantity = Quantity(quantity),
          .price = Decimal::from_scaled(15'000'000), // 1500
          .provider_ns = 1};
}

TEST(OrderFills, AddFillSignsAndOverflow) {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  EXPECT_EQ(add_fill(Quantity(10), Side::buy, Quantity(5)), Quantity(15));
  EXPECT_EQ(add_fill(Quantity(10), Side::sell, Quantity(15)), Quantity(-5));
  EXPECT_EQ(add_fill(Quantity(kMax), Side::buy, Quantity(1)), std::nullopt);
  EXPECT_EQ(add_fill(Quantity(-kMax), Side::sell, Quantity(2)), std::nullopt);
}

TEST(OrderFills, PartialThenFilled) {
  Order order = order_in(working);
  EXPECT_EQ(apply_fill(order, fill("F1", 40)), FillOutcome::applied);
  EXPECT_TRUE(order.status == partially_filled && order.filled == Quantity(40));
  EXPECT_EQ(apply_fill(order, fill("F2", 60)), FillOutcome::applied);
  EXPECT_TRUE(order.status == filled && order.filled == Quantity(100) && order.revision == 2U);
}

// Accepted sets a live order's quantity (FILLED at filled); refused, or a final order, keeps it.
TEST(OrderFills, ApplyModify) {
  Order order = order_in(working);
  order.filled = Quantity(40);
  order.modify_pending = true;
  EXPECT_FALSE(apply_modify(order, false, {.quantity = Quantity(30)}));
  EXPECT_TRUE(order.resolved.quantity == Quantity(100) && order.status == working);
  EXPECT_FALSE(order.modify_pending);
  EXPECT_FALSE(apply_modify(order, true, {.quantity = Quantity(40)}));
  EXPECT_TRUE(order.resolved.quantity == Quantity(40) && order.status == filled);
  Order ended = order_in(cancelled);
  ended.filled = Quantity(40);
  EXPECT_TRUE(apply_modify(ended, true, {.quantity = Quantity(30)}));
  EXPECT_TRUE(ended.resolved.quantity == Quantity(100) && ended.status == cancelled);
  Order went = order_in(filled); // 60, FILLED at 100 under a pending 100
  went.resolved.quantity = Quantity(60);
  went.filled = Quantity(100);
  EXPECT_FALSE(apply_modify(went, true, {.quantity = Quantity(100)}));
  EXPECT_EQ(went.resolved.quantity, Quantity(100));
}

// Only the values a modify changes count; old values show it not applied only when final.
TEST(OrderFills, ModifyShown) {
  const Order order = order_in(working);                  // 100
  const Decimal price = Decimal::from_scaled(14'100'000); // 1410
  const OrderTerms to_80{.quantity = Quantity(80)};
  EXPECT_EQ(modify_shown(order, to_80, working, {.quantity = Quantity(80)}), true);
  EXPECT_EQ(modify_shown(order, to_80, working, {.quantity = Quantity(100)}), std::nullopt);
  EXPECT_EQ(modify_shown(order, to_80, cancelled, {.quantity = Quantity(100)}), false);
  EXPECT_EQ(modify_shown(order, to_80, cancelled, {}), std::nullopt); // not reported
  const OrderTerms both{.quantity = Quantity(100), .price = price};   // the quantity is unchanged
  EXPECT_EQ(modify_shown(order, both, working, {.quantity = Quantity(80), .price = price}), true);
  EXPECT_EQ(
      modify_shown(order, both, filled, {.quantity = Quantity(80), .price = order.params.price}),
      false);
  EXPECT_TRUE(terms_shown(order, {.quantity = Quantity(100), .price = order.params.price}));
  EXPECT_FALSE(terms_shown(order, {.quantity = Quantity(100)})); // its price not reported
  EXPECT_EQ(modify_shown(order, to_80, working, {.quantity = Quantity(80)}, false), std::nullopt);
  EXPECT_TRUE(live_report_counts(5, false, std::nullopt));
  EXPECT_FALSE(live_report_counts(5, true, 5)); // as old as the barrier
  EXPECT_TRUE(live_report_counts(6, true, 5) && !live_report_counts(0, false, std::nullopt));
}

// A pending modify's larger quantity may fill: no FILLED or overfill below it.
TEST(OrderFills, PendingIncreaseRaisesTheThreshold) {
  Order order = order_in(working);
  order.modify_quantity = Quantity(150);
  EXPECT_EQ(apply_fill(order, fill("F1", 120)), FillOutcome::applied);
  EXPECT_EQ(order.status, partially_filled);
  EXPECT_EQ(apply_fill(order, fill("F2", 30)), FillOutcome::applied);
  EXPECT_EQ(order.status, filled);
  Order ended = order_in(cancelled); // final: only its own quantity counts
  ended.modify_quantity = Quantity(150);
  EXPECT_EQ(apply_fill(ended, fill("F1", 120)), FillOutcome::applied_overfill);
}

TEST(OrderFills, DuplicateFillIdNoDoubleCount) {
  Order order = order_in(working);
  ASSERT_EQ(apply_fill(order, fill("F1", 40)), FillOutcome::applied);
  EXPECT_EQ(apply_fill(order, fill("F1", 40)), FillOutcome::duplicate);
  EXPECT_TRUE(order.status == partially_filled && order.filled == Quantity(40));
  EXPECT_EQ(order.revision, 1U);
}

TEST(OrderFills, SameIdOtherQuantityOrSideIsConflict) {
  Order order = order_in(working);
  ASSERT_EQ(apply_fill(order, fill("F1", 40)), FillOutcome::applied);
  EXPECT_EQ(apply_fill(order, fill("F1", 60)), FillOutcome::conflict);
  EXPECT_EQ(apply_fill(order, fill("F1", 40, Side::sell)), FillOutcome::conflict); // id first
  EXPECT_TRUE(order.filled == Quantity(40) && order.revision == 1U);
  EXPECT_TRUE(order.status == partially_filled && order.fills.size() == 1);
  EXPECT_EQ(order.fills.at("F1"), std::pair(Quantity(40), Side::buy)); // not overwritten
}

// A fill on an order the broker has not confirmed yet.
void expect_before_ack(OrderStatus from, std::int64_t quantity, OrderStatus result) {
  SCOPED_TRACE(to_string(from));
  Order order = order_in(from);
  EXPECT_EQ(apply_fill(order, fill("F1", quantity)), FillOutcome::applied);
  EXPECT_TRUE(order.status == result && order.filled == Quantity(quantity) && order.revision == 1U);
  EXPECT_EQ(order.broker_order_id, std::nullopt); // a fill names no broker order id
}

TEST(OrderFills, FillBeforeAckAccepted) {
  for (const OrderStatus status : {pending_submit, unknown}) {
    expect_before_ack(status, 40, partially_filled);
    expect_before_ack(status, 100, filled);
  }
}

TEST(OrderFills, FillDuringCancelKeepsCancelledAndCounts) {
  Order order = order_in(working);
  ASSERT_EQ(apply_fill(order, fill("F1", 40)), FillOutcome::applied);
  order.cancel_pending = true;
  ASSERT_EQ(apply_update(order, {.broker_order_id = "B1", .status = cancelled, .filled = {}}),
            UpdateOutcome::applied);
  EXPECT_EQ(apply_fill(order, fill("F2", 20)), FillOutcome::applied); // late, but real
  EXPECT_TRUE(order.status == cancelled && order.filled == Quantity(60) && !order.cancel_pending);
}

TEST(OrderFills, LateFillKeepsEveryFinalStatus) {
  for (const OrderStatus final_status : {cancelled, rejected, expired, filled}) {
    SCOPED_TRACE(to_string(final_status));
    Order order = order_in(final_status);
    EXPECT_EQ(apply_fill(order, fill("F1", 20)), FillOutcome::applied);
    EXPECT_TRUE(order.status == final_status && order.filled == Quantity(20));
  }
}

TEST(OrderFills, FillCompletingOrderClearsCancelFlags) {
  Order order = order_in(working);
  order.cancel_pending = order.cancel_unconfirmed = order.modify_pending = true;
  ASSERT_EQ(apply_fill(order, fill("F1", 40)), FillOutcome::applied);
  EXPECT_TRUE(order.cancel_pending && order.cancel_unconfirmed); // kept until final
  ASSERT_EQ(apply_fill(order, fill("F2", 60)), FillOutcome::applied);
  EXPECT_EQ(order.status, filled);
  EXPECT_TRUE(!order.cancel_pending && !order.cancel_unconfirmed && order.modify_pending);
}

TEST(OrderFills, OverfillAppliedAndReported) {
  Order order = order_in(working);
  ASSERT_EQ(apply_fill(order, fill("F1", 60)), FillOutcome::applied);
  EXPECT_EQ(apply_fill(order, fill("F2", 50)), FillOutcome::applied_overfill);
  EXPECT_TRUE(order.status == filled && order.filled == Quantity(110));
  EXPECT_EQ(apply_fill(order, fill("F3", 5)), FillOutcome::applied_overfill);
  EXPECT_EQ(order.filled, Quantity(115));
  EXPECT_EQ(apply_fill(order, fill("F2", 50)), FillOutcome::duplicate);
  Order late = order_in(cancelled);
  EXPECT_EQ(apply_fill(late, fill("F1", 101)), FillOutcome::applied_overfill);
  EXPECT_EQ(late.status, cancelled);
}

// A fill that is not applied, on an order with `start` filled.
void expect_invalid(const Fill &bad, Quantity start) {
  SCOPED_TRACE(bad.broker_fill_id);
  Order order = order_in(working);
  order.filled = start;
  EXPECT_EQ(apply_fill(order, bad), FillOutcome::invalid);
  EXPECT_TRUE(order.fills.empty() && order.filled == start);
  EXPECT_TRUE(order.status == working && order.revision == 0U);
}

TEST(OrderFills, InvalidFillNoChange) {
  expect_invalid(fill("", 10), Quantity(0));
  expect_invalid(fill("F1", 0), Quantity(0));
  expect_invalid(fill("F2", -5), Quantity(0));
  expect_invalid(fill("F4", 10, Side::sell), Quantity(0)); // the order is a buy
  expect_invalid(fill("F3", 1), Quantity(std::numeric_limits<std::int64_t>::max())); // overflow
  Order order = order_in(working);
  ASSERT_EQ(apply_fill(order, fill("F1", 0)), FillOutcome::invalid);
  EXPECT_EQ(apply_fill(order, fill("F1", 40)), FillOutcome::applied); // id not taken by it
}

// Another broker order id than the order's (B1) is invalid; one it lacks is learnt once it counts.
TEST(OrderFills, BrokerOrderIdCheckedAndLearnt) {
  Order order = order_in(working);
  EXPECT_EQ(apply_fill(order, fill("F1", 10), "B2"), FillOutcome::invalid);
  EXPECT_TRUE(order.fills.empty() && order.revision == 0U);
  Order unsent = order_in(pending_submit); // none yet
  EXPECT_EQ(apply_fill(unsent, fill("F1", 0), "B3"), FillOutcome::invalid);
  EXPECT_EQ(apply_fill(unsent, fill("F1", 10)), FillOutcome::applied); // names none
  EXPECT_EQ(unsent.broker_order_id, std::nullopt);
  EXPECT_EQ(apply_fill(unsent, fill("F2", 10), "B3"), FillOutcome::applied);
  EXPECT_EQ(unsent.broker_order_id, "B3");
}

} // namespace
