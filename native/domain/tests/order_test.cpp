#include "order_fixture.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <utility>

namespace {

using namespace tp::domain;
using enum OrderStatus;

using test::order_in;

BrokerOrderUpdate update(OrderStatus status, std::string id = "B1", Quantity filled = Quantity(0)) {
  return {.broker_order_id = std::move(id), .status = status, .filled = filled};
}

// The outcome, and that only an applied update changed the order (and bumped the revision).
void expect_update(OrderStatus from, OrderStatus reported, UpdateOutcome outcome,
                   OrderStatus result, std::string id = "B1") {
  SCOPED_TRACE(std::string(to_string(from)) + " <- " + std::string(to_string(reported)));
  Order order = order_in(from);
  EXPECT_EQ(apply_update(order, update(reported, std::move(id))), outcome);
  EXPECT_EQ(order.status, result);
  EXPECT_EQ(order.revision, outcome == UpdateOutcome::applied ? 1U : 0U);
}

TEST(OrderLifecycle, ForwardStepsApplied) {
  expect_update(pending_submit, working, UpdateOutcome::applied, working);
  expect_update(working, partially_filled, UpdateOutcome::applied, partially_filled);
  expect_update(partially_filled, filled, UpdateOutcome::applied, filled);
  expect_update(working, cancelled, UpdateOutcome::applied, cancelled);
  expect_update(pending_submit, rejected, UpdateOutcome::applied, rejected);
  expect_update(working, expired, UpdateOutcome::applied, expired);
}

TEST(OrderLifecycle, StaleWorkingAfterFilledIgnored) {
  expect_update(filled, working, UpdateOutcome::ignored_stale, filled);
}

TEST(OrderLifecycle, OlderOrSameStatusIgnored) {
  expect_update(partially_filled, working, UpdateOutcome::ignored_stale, partially_filled);
  expect_update(working, working, UpdateOutcome::ignored_stale, working);
  expect_update(filled, filled, UpdateOutcome::ignored_stale, filled);
  expect_update(working, unknown, UpdateOutcome::ignored_stale, working);
}

TEST(OrderLifecycle, FinalStatusNeverReverts) {
  for (const OrderStatus final_status : {filled, rejected, cancelled, expired}) {
    for (const OrderStatus reported : {pending_submit, working, partially_filled, unknown}) {
      expect_update(final_status, reported, UpdateOutcome::ignored_stale, final_status);
    }
  }
}

TEST(OrderLifecycle, OtherFinalStatusIsConflict) {
  expect_update(filled, cancelled, UpdateOutcome::conflict, filled);
  expect_update(cancelled, filled, UpdateOutcome::conflict, cancelled);
  expect_update(rejected, expired, UpdateOutcome::conflict, rejected);
  Order order = order_in(filled);
  order.broker_order_id.reset();
  EXPECT_EQ(apply_update(order, update(cancelled)), UpdateOutcome::conflict);
  EXPECT_EQ(order.broker_order_id, std::nullopt);
}

TEST(OrderLifecycle, OtherBrokerOrderIdIsConflict) {
  Order order = order_in(working);
  EXPECT_EQ(apply_update(order, update(filled, "B2")), UpdateOutcome::conflict);
  EXPECT_EQ(order.status, working);
  EXPECT_EQ(order.broker_order_id, "B1");
  EXPECT_EQ(order.revision, 0U);
}

TEST(OrderLifecycle, UnknownResolvedByEvidence) {
  for (const OrderStatus reported :
       {working, partially_filled, filled, rejected, cancelled, expired}) {
    Order order = order_in(unknown);
    EXPECT_EQ(apply_update(order, update(reported, "B5")), UpdateOutcome::applied);
    EXPECT_EQ(order.status, reported);
    EXPECT_EQ(order.broker_order_id, "B5");
  }
  expect_update(unknown, pending_submit, UpdateOutcome::ignored_stale, unknown);
  expect_update(unknown, unknown, UpdateOutcome::ignored_stale, unknown);
}

TEST(OrderLifecycle, BrokerOrderIdLearnedFromStaleUpdate) {
  for (const OrderStatus status : {partially_filled, filled}) {
    Order order = order_in(status);
    order.broker_order_id.reset();
    order.cancel_pending = true;
    EXPECT_EQ(apply_update(order, update(working)), UpdateOutcome::applied);
    EXPECT_EQ(order.status, status);
    EXPECT_EQ(order.broker_order_id, "B1");
    EXPECT_TRUE(order.revision == 1U && order.cancel_pending); // flags untouched
  }
}

TEST(OrderLifecycle, EmptyBrokerOrderIdIsAbsent) {
  Order order = order_in(pending_submit);
  ASSERT_EQ(apply_update(order, update(working, "")), UpdateOutcome::applied);
  EXPECT_EQ(order.broker_order_id, std::nullopt);
  ASSERT_EQ(apply_update(order, update(filled, "B7")), UpdateOutcome::applied);
  EXPECT_EQ(order.broker_order_id, "B7");
  expect_update(working, filled, UpdateOutcome::applied, filled, "");
}

TEST(OrderLifecycle, FilledQuantityNeverTakenFromUpdate) {
  Order order = order_in(partially_filled);
  order.filled = Quantity(40);
  ASSERT_EQ(apply_update(order, update(filled, "B1", Quantity(100))), UpdateOutcome::applied);
  EXPECT_EQ(order.status, filled);
  EXPECT_EQ(order.filled, Quantity(40));
}

void expect_flags_after(OrderStatus final_status) {
  SCOPED_TRACE(to_string(final_status));
  Order order = order_in(working);
  order.cancel_pending = order.cancel_unconfirmed = order.modify_pending = true;
  ASSERT_EQ(apply_update(order, update(partially_filled)), UpdateOutcome::applied);
  EXPECT_EQ(apply_update(order, update(working)), UpdateOutcome::ignored_stale);
  EXPECT_EQ(apply_update(order, update(final_status, "B2")), UpdateOutcome::conflict);
  EXPECT_TRUE(order.cancel_pending && order.cancel_unconfirmed); // kept until final
  ASSERT_EQ(apply_update(order, update(final_status)), UpdateOutcome::applied);
  // Cancel flags cleared; the modify action is resolved separately.
  EXPECT_TRUE(!order.cancel_pending && !order.cancel_unconfirmed && order.modify_pending);
}

TEST(OrderLifecycle, FinalStatusClearsCancelFlags) {
  for (const OrderStatus final_status : {filled, rejected, cancelled, expired}) {
    expect_flags_after(final_status);
  }
}

TEST(OrderLifecycle, RejectedKeepsReason) {
  Order order = order_in(pending_submit);
  BrokerOrderUpdate rejected = update(OrderStatus::rejected, "");
  rejected.reject_reason = "no margin";
  ASSERT_EQ(apply_update(order, rejected), UpdateOutcome::applied);
  EXPECT_EQ(order.reject_reason, "no margin");
  rejected.reject_reason = "other";
  EXPECT_EQ(apply_update(order, rejected), UpdateOutcome::ignored_stale);
  EXPECT_EQ(order.reject_reason, "no margin");
}

// Settled (D5): final with all its fills, as many as its quantity if FILLED and at least the
// broker's final cumulative filled quantity, if known.
TEST(OrderSettled, FinalWithAllItsFills) {
  EXPECT_FALSE(settled(order_in(working), std::nullopt));
  EXPECT_FALSE(settled(order_in(unknown), std::nullopt));
  Order order = order_in(filled);
  order.filled = Quantity(60);
  EXPECT_FALSE(settled(order, std::nullopt));
  order.filled = Quantity(100);
  EXPECT_TRUE(settled(order, std::nullopt));
  EXPECT_TRUE(settled(order, Quantity(100)));
  order = order_in(cancelled);
  order.filled = Quantity(40);
  EXPECT_TRUE(settled(order, std::nullopt));
  EXPECT_TRUE(settled(order, Quantity(40)));
  EXPECT_FALSE(settled(order, Quantity(41)));
}

// Left: what may still fill, with a pending modify the larger of its quantity and the current one.
TEST(OrderLeft, LargerOfCurrentAndPendingLessFilled) {
  Order order = order_in(partially_filled);
  order.filled = Quantity(40);
  EXPECT_EQ(left(order), Quantity(60));
  order.modify_quantity = Quantity(50); // a pending decrease: 100 may still fill
  EXPECT_EQ(left(order), Quantity(60));
  order.modify_quantity = Quantity(120);
  EXPECT_EQ(left(order), Quantity(80));
  order.filled = Quantity(130); // overfilled
  EXPECT_EQ(left(order), Quantity{});
  order.filled = Quantity(40);
  order.status = cancelled;
  EXPECT_EQ(left(order), Quantity{});
}

TEST(OrderLifecycle, NamesOtherOrder) {
  const Order order = order_in(working); // broker order id B1
  EXPECT_FALSE(names_other_order(order, update(filled)));
  EXPECT_FALSE(names_other_order(order, update(filled, "")));
  EXPECT_TRUE(names_other_order(order, update(filled, "B2")));
  EXPECT_FALSE(names_other_order(order_in(pending_submit), update(filled, "B2")));
}

TEST(OrderLifecycle, BrokerKnown) {
  EXPECT_TRUE(broker_known(order_in(working))); // broker order id B1
  EXPECT_FALSE(broker_known(order_in(pending_submit)));
  Order unknown_order = order_in(working);
  unknown_order.status = unknown;
  EXPECT_FALSE(broker_known(unknown_order));
  Order no_id = order_in(working);
  no_id.broker_order_id.reset();
  EXPECT_FALSE(broker_known(no_id));
}

} // namespace
