#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string_view>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;

// Exits in an ambiguous bucket (D5, Q4; the manual's "Exits in an ambiguous bucket"): bounded by
// the platform and the broker position, resting exits counted. NSE:INFY intraday; the fake prices
// it at 1500, so exits at 1600 (sells) or 1400 (buys) rest.
class EngineAmbiguousExitTest : public tp::engine::test::EngineTest {
protected:
  void settle() { // every answer due by then (latency 1 µs) is applied
    at_ += 2'000;
    ASSERT_TRUE(clock().set(at_));
    engine().tick(at_);
  }
  // Platform net 100 by a buy that fills at once, or -100 by a sell.
  void platform(Side side = Side::buy) {
    SubmitCommand order = crossing();
    order.params.side = side;
    ASSERT_EQ(submit(order), std::nullopt);
    settle();
  }
  // A trade outside the platform (EXTERNAL_FILL); the broker's position follows it.
  void manual(Side side, std::int64_t quantity) {
    fake().external_fill(bucket("NSE:INFY"), side, Quantity(quantity), dec("1500"));
    settle();
  }
  // Platform long 100, then a manual sell of 40: broker long 60.
  void broker_60() {
    platform();
    manual(Side::sell, 40);
    ASSERT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
    ASSERT_EQ(EngineTestAccess::broker_net(engine(), bucket("NSE:INFY")), Quantity(60));
  }
  // Long 50 held before the platform (POSITION_MISMATCH), then platform long 100: broker 150.
  void broker_150() {
    fake().set_account_position(bucket("NSE:INFY"), Quantity(50));
    settle();
    ASSERT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
    platform();
    ASSERT_EQ(EngineTestAccess::broker_net(engine(), bucket("NSE:INFY")), Quantity(150));
  }
  // An exit of quantity (none: the full position) against the platform's long, at 1600.
  static SubmitCommand sell(std::string_view key, std::optional<std::int64_t> quantity,
                            Purpose purpose = Purpose::close) {
    SubmitCommand exit = close_sell(key, quantity, dec("1600"));
    exit.params.purpose = purpose;
    return exit;
  }
  std::optional<RejectCode> refused(const SubmitCommand &command) { return code(submit(command)); }
  OrderStatus status(std::uint64_t id) { return EngineTestAccess::order(engine(), id).status; }

private:
  std::int64_t at_ = 100;
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
// Platform long 100, manual sell 40: only an exit within the broker's 60 is accepted.
TEST_F(EngineAmbiguousExitTest, ExitBoundedByBrokerAfterManualSell) {
  broker_60();
  for (const Purpose purpose : {Purpose::close, Purpose::stoploss, Purpose::target}) {
    EXPECT_EQ(refused(sell("e1", 61, purpose)), RejectCode::ambiguous_exceeds_broker_position);
  }
  EXPECT_EQ(refused(sell("e2", 100)), RejectCode::ambiguous_exceeds_broker_position);
  EXPECT_EQ(refused(sell("e3", std::nullopt)), RejectCode::ambiguous_bucket);
  EXPECT_EQ(submit(sell("e4", 60)), std::nullopt);
}

// Long 50 held before, then platform long 100: the broker's 150 leaves room for the platform's 100.
TEST_F(EngineAmbiguousExitTest, HoldingBeforePlatformAllowsPlatformSize) {
  broker_150();
  EXPECT_EQ(refused(sell("e1", std::nullopt)), RejectCode::ambiguous_bucket);
  EXPECT_EQ(submit(sell("e2", 100)), std::nullopt);
}

// Q4: a resting exit holds its room until it is cancelled.
TEST_F(EngineAmbiguousExitTest, RestingExitCountsUntilCancelled) {
  broker_60();
  ASSERT_EQ(submit(sell("q1", 60)), std::nullopt); // order 2
  settle();
  ASSERT_EQ(status(2), OrderStatus::working);
  EXPECT_EQ(refused(sell("q2", 60)), RejectCode::ambiguous_exceeds_broker_position);
  ASSERT_TRUE(engine().cancel({.scope = "s1", .engine_order_id = 2, .deployment_id = "d1"}));
  settle();
  ASSERT_EQ(status(2), OrderStatus::cancelled);
  EXPECT_EQ(submit(sell("q3", 60)), std::nullopt);
}

// Resting target sell 40 with the broker at 60: 20 more fit, 21 do not.
TEST_F(EngineAmbiguousExitTest, RestingExitLeavesTheRest) {
  broker_60();
  ASSERT_EQ(submit(sell("t1", 40, Purpose::target)), std::nullopt);
  settle();
  EXPECT_EQ(refused(sell("e1", 21)), RejectCode::ambiguous_exceeds_broker_position);
  EXPECT_EQ(submit(sell("e2", 20)), std::nullopt);
}

// A resting sell 40 filled 20 (broker now 40) counts its 20 left; the same request is replied.
TEST_F(EngineAmbiguousExitTest, PartlyFilledExitCountsItsRest) {
  broker_60();
  ASSERT_EQ(submit(sell("t1", 40, Purpose::target)), std::nullopt); // order 2
  settle();
  tp::adapters::BrokerFill fill = fill_of_1("F2-1", 20, "1600"); // made order 2's, a sell
  fill.broker_order_id = "F2";
  fill.tag = journal().tag(2);
  fill.fill.side = Side::sell;
  spy().inject(fill);
  spy().inject(position(40, 60'000));
  settle();
  std::optional<SubmitResult> again; // the same key and params: order 2 as it is
  engine().submit(sell("t1", 40, Purpose::target), [&](const SubmitResult &r) { again = r; });
  EXPECT_TRUE(again && *again && (*again)->engine_order_id == 2U);
  EXPECT_EQ(refused(sell("e1", 21)), RejectCode::ambiguous_exceeds_broker_position);
  EXPECT_EQ(submit(sell("e2", 20)), std::nullopt);
}

// Broker 150 with a resting sell 100: within the broker, but beyond the platform's 100.
TEST_F(EngineAmbiguousExitTest, RestingExitsBeyondPlatformWouldFlip) {
  broker_150();
  ASSERT_EQ(submit(sell("t1", 100, Purpose::target)), std::nullopt);
  settle();
  EXPECT_EQ(refused(sell("e1", 10)), RejectCode::purpose_would_flip);
}

// The broker flat (manual sell 100), then short 60 (manual sell 60 more): no exit fits.
TEST_F(EngineAmbiguousExitTest, BrokerFlatOrOppositeRejectsExit) {
  platform();
  manual(Side::sell, 100);
  ASSERT_EQ(EngineTestAccess::broker_net(engine(), bucket("NSE:INFY")), Quantity(0));
  EXPECT_EQ(refused(sell("e1", 10)), RejectCode::ambiguous_exceeds_broker_position);
  manual(Side::sell, 60);
  ASSERT_EQ(EngineTestAccess::broker_net(engine(), bucket("NSE:INFY")), Quantity(-60));
  EXPECT_EQ(refused(sell("e2", 10)), RejectCode::ambiguous_exceeds_broker_position);
}

// An exit not yet answered (PENDING_SUBMIT), then of unknown outcome (UNKNOWN), counts in full.
TEST_F(EngineAmbiguousExitTest, PendingAndUnknownExitsCountInFull) {
  broker_60();
  fake().faults().lose_next_ack = true;
  SubmitCommand first = sell("u1", 60);
  first.params.price = dec("2000"); // rests through the walk below
  ASSERT_EQ(submit(first), std::nullopt);
  ASSERT_EQ(status(2), OrderStatus::pending_submit);
  EXPECT_EQ(refused(sell("e1", 1)), RejectCode::ambiguous_exceeds_broker_position);
  engine().tick(1'100'000); // past its dispatch deadline
  ASSERT_EQ(status(2), OrderStatus::unknown);
  EXPECT_EQ(refused(sell("e2", 1)), RejectCode::ambiguous_exceeds_broker_position);
}

// A restart forgets the broker net (D2): with no position in the replay, an exit is
// BROKER_POSITION_UNKNOWN until the broker reports one. An exit sent before the restart, recovered
// UNKNOWN, still counts.
TEST_F(EngineAmbiguousExitTest, AmbiguousExitAfterRestartWithoutPositionReplayUnknown) {
  broker_60();
  ASSERT_EQ(submit(sell("r1", 20)), std::nullopt); // order 2, unanswered
  fake().faults().resync_without_positions = true;
  reopen();
  ASSERT_EQ(status(2), OrderStatus::unknown);
  EXPECT_EQ(refused(sell("e1", 60)), RejectCode::broker_position_unknown);
  settle(); // the replay, without positions
  EXPECT_EQ(refused(sell("e2", 10)), RejectCode::broker_position_unknown);
  fake().set_account_position(bucket("NSE:INFY"), Quantity(60));
  settle();
  EXPECT_EQ(refused(sell("e3", 41)), RejectCode::ambiguous_exceeds_broker_position);
  EXPECT_EQ(submit(sell("e4", 40)), std::nullopt);
}

// A short position mirrors it: platform short 100, manual buy 40, broker short 60.
TEST_F(EngineAmbiguousExitTest, ShortPositionMirrors) {
  platform(Side::sell);
  manual(Side::buy, 40);
  ASSERT_EQ(EngineTestAccess::broker_net(engine(), bucket("NSE:INFY")), Quantity(-60));
  SubmitCommand buy = close_sell("b1", 61, dec("1400"));
  buy.params.side = Side::buy;
  EXPECT_EQ(refused(buy), RejectCode::ambiguous_exceeds_broker_position);
  buy.params.quantity = Quantity(60);
  EXPECT_EQ(submit(buy), std::nullopt);
}

// Purpose `order` is limited only by the cap (100 units), in an ambiguous bucket too.
TEST_F(EngineAmbiguousExitTest, OrderPurposeLimitedOnlyByCap) {
  broker_60();
  EXPECT_EQ(submit(buy_infy("o1")), std::nullopt);
  SubmitCommand order = sell("o2", 100, Purpose::order);
  EXPECT_EQ(submit(order), std::nullopt);
  EXPECT_EQ(refused(sell("c1", 1)), RejectCode::ambiguous_exceeds_broker_position); // it counts
  order.request_key = "o3";
  order.params.quantity = Quantity(101);
  EXPECT_EQ(refused(order), RejectCode::cap_quantity);
}

// A clear bucket reserves nothing: a full-size stop-loss and a full-size target rest together.
TEST_F(EngineAmbiguousExitTest, ClearBucketFullSizeStoplossAndTarget) {
  platform();
  SubmitCommand stoploss = sell("s1", 100, Purpose::stoploss);
  stoploss.params.type = OrderType::sl;
  stoploss.params.price = dec("1290");
  stoploss.params.trigger = dec("1300");
  ASSERT_EQ(submit(stoploss), std::nullopt);
  ASSERT_EQ(submit(sell("t1", 100, Purpose::target)), std::nullopt);
  settle();
  EXPECT_FALSE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  EXPECT_EQ(status(2), OrderStatus::working);
  EXPECT_EQ(status(3), OrderStatus::working);
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
