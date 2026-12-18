#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"

#include <cstdint>
#include <format>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;
using tp::engine::test::id;

// Deployment d1 ACTIVE (strategy s1), cap 100 units; the fake prices NSE:INFY at 1500.
class EngineSquareOffTest : public tp::engine::test::EngineTest {
protected:
  void settle() { // every answer due by then (latency 1 µs) is applied
    at_ += 2'000;
    ASSERT_TRUE(clock().set(at_));
    engine().tick(at_);
  }
  void long_100(std::string_view key = "k1") { // a buy of 100 that fills at once
    SubmitCommand buy = crossing();
    buy.request_key = std::string{key};
    ASSERT_EQ(submit(buy), std::nullopt);
    settle();
  }
  void target_sell_20() { // rests: above the market
    SubmitCommand sell = buy_infy("t1");
    sell.params.side = Side::sell;
    sell.params.purpose = Purpose::target;
    sell.params.quantity = Quantity(20);
    sell.params.price = dec("1600");
    ASSERT_EQ(submit(sell), std::nullopt);
    settle();
  }
  void resting_buy() { // INFY intraday, key k1: WORKING
    ASSERT_EQ(submit(buy_infy()), std::nullopt);
    settle();
  }
  std::string steps() { // each bucket's instrument, state and detail
    return query("SELECT group_concat(instrument || ' ' || state || ' ' || detail, ', ') "
                 "FROM operation_steps");
  }
  std::string operation() {
    return query("SELECT group_concat(state || ' ' || coalesce(detail, '-')) FROM operations");
  }
  std::int64_t close_quantity(std::uint64_t id) { // of the close, engine order id
    const Order &close = EngineTestAccess::order(engine(), id);
    EXPECT_EQ(close.scope, kOperatorScope);
    EXPECT_EQ(close.params.type, OrderType::market);
    return close.resolved.quantity.units();
  }
  void nifty_round_trip() { // bought and sold 75, both filled at once
    for (SubmitCommand order : {buy_infy("n1"), close_sell("n2", 75)}) {
      order.params.instrument = id("NFO:NIFTY26NOVFUT");
      order.params.quantity = Quantity(75);
      order.params.price = dec(order.params.side == Side::buy ? "25000" : "23000");
      ASSERT_EQ(submit(order), std::nullopt);
      settle();
    }
  }

private:
  std::int64_t at_ = 100;
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
TEST_F(EngineSquareOffTest, StopsAlgoFirst) {
  long_100();
  const SquareOffResult started = engine().square_off();
  ASSERT_TRUE(started);
  EXPECT_EQ(started->state, OperationState::running); // the close is sent, not yet filled
  EXPECT_EQ(started->operation.deployment_id, "d1");
  ASSERT_EQ(sink().stopped().size(), 1U);
  EXPECT_EQ(sink().stopped().front().reason, "SQUARE_OFF");
  EXPECT_TRUE(kinds().ends_with("algo_stopped square_off_started order_intent")) << kinds();
  EXPECT_EQ(code(submit(buy_infy("k2"))), RejectCode::algo_stopped);
  EXPECT_EQ(query("SELECT state || ' ' || reason FROM deployments"), "stopped SQUARE_OFF");
  settle();
  EXPECT_EQ(close_quantity(2), 100);
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 0 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
}

// The stop and the operation commit together: a failed operation write leaves the algo ACTIVE.
TEST_F(EngineSquareOffTest, StopIsNotKeptWithoutItsOperation) {
  ASSERT_TRUE(fail("no_operation", "BEFORE INSERT ON operations"));
  EXPECT_EQ(code(engine().square_off()), RejectCode::internal);
  EXPECT_EQ(query("SELECT state FROM deployments"), "active");
  EXPECT_TRUE(sink().stopped().empty());
  ASSERT_TRUE(db().exec("DROP TRIGGER no_operation"));
  EXPECT_EQ(engine().square_off().value().operation.deployment_id, "d1");
}

// Selected: INFY intraday, net 0 but FILLED with no fills received; INFY delivery, net 0 with a
// WORKING order. Not: NIFTY, bought and sold 75, all filled; TCS, a manual position only.
TEST_F(EngineSquareOffTest, SelectsOnlyPlatformBuckets) {
  resting_buy();
  update_1(OrderStatus::filled, 100);
  fake().external_fill(bucket("NSE:TCS"), Side::buy, Quantity(7), dec("3500"));
  SubmitCommand delivery = buy_infy("k2");
  delivery.params.product = Product::delivery;
  ASSERT_EQ(submit(delivery), std::nullopt);
  nifty_round_trip();
  ASSERT_EQ(EngineTestAccess::order(engine(), 1).status, OrderStatus::filled);
  ASSERT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::working);
  ASSERT_EQ(EngineTestAccess::order(engine(), 4).status, OrderStatus::filled);       // NIFTY now 0
  ASSERT_EQ(EngineTestAccess::broker_net(engine(), bucket("NSE:TCS")), Quantity(7)); // it exists
  ASSERT_TRUE(engine().square_off());
  settle();
  EXPECT_EQ(received(), 4U); // no close while its fills are missing
  EXPECT_EQ(steps(), "NSE:INFY cancelling selected, NSE:INFY NOTHING_TO_DO 1 platform orders "
                     "cancelled"); // intraday, delivery
  EXPECT_EQ(operation(), "running -");
}

// A resting buy, no position: cancelled, nothing to close.
TEST_F(EngineSquareOffTest, CancelsOpenOrderNothingToClose) {
  resting_buy();
  ASSERT_TRUE(engine().square_off());
  EXPECT_EQ(steps(), "NSE:INFY cancelling cancel_sent 1");
  settle();
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).status, OrderStatus::cancelled);
  EXPECT_EQ(received(), 1U);
  EXPECT_EQ(steps(), "NSE:INFY NOTHING_TO_DO 1 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
  settle();
  EXPECT_EQ(query("SELECT count(*) FROM events WHERE kind = 'square_off_finished'"), "1");
}

// The final steps commit with the operation's end: a failed end leaves both as they were.
TEST_F(EngineSquareOffTest, FinalStepsCommitWithTheEnd) {
  resting_buy();
  ASSERT_TRUE(engine().square_off());
  ASSERT_TRUE(fail("no_end", "BEFORE UPDATE ON operations"));
  settle();
  EXPECT_EQ(steps(), "NSE:INFY cancelling cancel_sent 1");
  EXPECT_EQ(operation(), "running -");
  ASSERT_TRUE(db().exec("DROP TRIGGER no_end"));
  settle();
  EXPECT_EQ(steps(), "NSE:INFY NOTHING_TO_DO 1 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
}

// The broker refuses the cancel (its answer injected; the fake's own is lost): the buy stays
// WORKING and is waited on, never sent a second cancel.
TEST_F(EngineSquareOffTest, RefusedCancelIsWaitedOnNotResent) {
  resting_buy();
  fake().faults().lose_next_cancel_ack = true;
  ASSERT_TRUE(engine().square_off());
  spy().inject(tp::adapters::CancelResult{.action_id = 1, .accepted = false, .reason = "no"});
  settle();
  settle();
  const Order &buy = EngineTestAccess::order(engine(), 1);
  EXPECT_EQ(buy.status, OrderStatus::working);
  EXPECT_FALSE(buy.cancel_pending);
  EXPECT_EQ(received_cancels(), 1U);
  EXPECT_EQ(steps(), "NSE:INFY cancelling cancel_sent 1");
  EXPECT_EQ(operation(), "running -");
}

// An operator order sent into a selected bucket while Square off runs is cancelled too.
TEST_F(EngineSquareOffTest, OrderAddedDuringOperationIsCancelled) {
  resting_buy();
  ASSERT_TRUE(engine().square_off());
  SubmitCommand added = buy_infy("op1");
  added.scope = std::string{kOperatorScope};
  ASSERT_EQ(submit(added), std::nullopt);
  settle();
  settle();
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::cancelled);
  EXPECT_EQ(received_cancels(), 2U);
  EXPECT_EQ(steps(), "NSE:INFY NOTHING_TO_DO 2 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
}

// +100, then a manual sell of 40: ambiguous. The resting target is cancelled; no close (Q5).
TEST_F(EngineSquareOffTest, AmbiguousBucketCancelsOwnOrdersNoClose) {
  long_100();
  target_sell_20();
  fake().external_fill(bucket("NSE:INFY"), Side::sell, Quantity(40), dec("1500"));
  settle();
  ASSERT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  ASSERT_TRUE(engine().square_off());
  EXPECT_EQ(received_cancels(), 1U);
  settle();
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::cancelled);
  EXPECT_EQ(received(), 2U); // the buy and the target: no close
  EXPECT_EQ(steps(), "NSE:INFY SKIPPED_AMBIGUOUS 1 platform orders cancelled");
  EXPECT_EQ(operation(), "incomplete algo_stopped");
}

// A manual-only TCS position (an external fill, no platform order) is never touched.
TEST_F(EngineSquareOffTest, ClosesClearLeavesManualOnly) {
  long_100();
  fake().external_fill(bucket("NSE:TCS"), Side::buy, Quantity(7), dec("3500"));
  settle();
  ASSERT_TRUE(engine().square_off());
  settle();
  EXPECT_EQ(received(), 2U); // the buy and the INFY close
  EXPECT_EQ(close_quantity(2), 100);
  EXPECT_EQ(query("SELECT count(*) FROM orders WHERE instrument = 'NSE:TCS'"), "0");
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 0 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
}

// One unit of the target fills as it is cancelled: the close is sized from the net left, 99.
TEST_F(EngineSquareOffTest, PartialFillDuringCancelNoOverClose) {
  long_100();
  target_sell_20();
  fake().faults().fill_during_cancel = true;
  ASSERT_TRUE(engine().square_off());
  EXPECT_EQ(received(), 2U); // no close while the cancel is pending
  settle();
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).filled, Quantity(1));
  EXPECT_EQ(close_quantity(3), 99);
  settle();
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(0));
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 1 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
}

// Long 200 with a cap of 100: a strategy close of 200 is refused, Square off's close is sent.
TEST_F(EngineSquareOffTest, AboveCapCloseStillSent) {
  long_100("k1");
  long_100("k2");
  EXPECT_EQ(code(submit(close_sell("k3", 200))), RejectCode::cap_quantity);
  ASSERT_TRUE(engine().square_off());
  settle();
  EXPECT_EQ(close_quantity(3), 200);
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 0 platform orders cancelled");
}

// A symbol with "&" (not a key character): the close key is sq:<op>:<bucket index>.
TEST_F(EngineSquareOffTest, ClosesInstrumentWithAmpersand) {
  fake().set_price(id("NSE:M&M"), dec("3000"));
  SubmitCommand buy = crossing(); // fills at once at the fake's price
  buy.params.instrument = id("NSE:M&M");
  buy.params.quantity = Quantity(10);
  buy.params.price = dec("3000");
  ASSERT_EQ(submit(buy), std::nullopt);
  settle();
  ASSERT_TRUE(engine().square_off());
  settle();
  EXPECT_EQ(close_quantity(2), 10);
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).request_key.value(), "sq:1:1");
  EXPECT_EQ(steps(), "NSE:M&M CLOSED 0 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
}

// Short 100: the close is a buy of 100.
TEST_F(EngineSquareOffTest, ClosesShortWithBuy) {
  SubmitCommand sell = crossing(); // fills at once at the fake's price
  sell.params.side = Side::sell;
  ASSERT_EQ(submit(sell), std::nullopt);
  settle();
  ASSERT_TRUE(engine().square_off());
  settle();
  EXPECT_EQ(close_quantity(2), 100);
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).params.side, Side::buy);
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 0 platform orders cancelled");
  EXPECT_EQ(operation(), "complete algo_stopped engine_flat");
}

// NIFTY long 50 with a lot of 75: the engine refuses the close, nothing reaches the broker.
TEST_F(EngineSquareOffTest, CloseRefusedByEngineFails) {
  set_net("NFO:NIFTY26NOVFUT", 50);
  const SquareOffResult done = engine().square_off();
  ASSERT_TRUE(done);
  EXPECT_EQ(done->state, OperationState::incomplete);
  EXPECT_EQ(received(), 0U);
  EXPECT_EQ(steps(), std::format("NFO:NIFTY26NOVFUT FAILED 0 platform orders cancelled, platform "
                                 "net 50, CLOSE_REFUSED (reject code {})",
                                 std::to_underlying(RejectCode::invalid_argument)));
  EXPECT_EQ(operation(), "incomplete algo_stopped");
}

TEST_F(EngineSquareOffTest, SecondSquareOffWhileRunningReturnsSame) {
  long_100();
  target_sell_20();
  fake().faults().lose_next_cancel_ack = true; // the target stays working
  const SquareOffResult first = engine().square_off();
  ASSERT_TRUE(first);
  settle();
  const SquareOffResult second = engine().square_off();
  ASSERT_TRUE(second);
  EXPECT_EQ(second->state, OperationState::running);
  EXPECT_EQ(second->operation.id, first->operation.id);
  EXPECT_EQ(second->operation.steps, first->operation.steps);
  EXPECT_EQ(query("SELECT count(*) FROM operations"), "1");
  EXPECT_EQ(received_cancels(), 1U);
  EXPECT_EQ(sink().stopped().size(), 1U);
  EXPECT_EQ(steps(), "NSE:INFY cancelling cancel_sent 2");
  EXPECT_EQ(code(engine().start("d1")), RejectCode::square_off_running);
}

TEST_F(EngineSquareOffTest, StaysStoppedAfterComplete) {
  long_100();
  ASSERT_TRUE(engine().square_off());
  settle();
  ASSERT_EQ(operation(), "complete algo_stopped engine_flat");
  EXPECT_EQ(query("SELECT state || ' ' || reason FROM deployments"), "stopped SQUARE_OFF");
  EXPECT_EQ(code(submit(buy_infy("k2"))), RejectCode::algo_stopped);
  restart();
  EXPECT_EQ(code(submit(buy_infy("k2"))), RejectCode::algo_stopped);
  const SquareOffResult again = engine().square_off(); // flat, none ACTIVE: done at once
  ASSERT_TRUE(again);
  EXPECT_EQ(again->state, OperationState::complete);
  EXPECT_EQ(again->operation.id, 2U);
  EXPECT_TRUE(again->operation.steps.empty());
  ASSERT_TRUE(engine().start("d1")); // only a deliberate Start
  EXPECT_EQ(submit(buy_infy("k2")), std::nullopt);
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
