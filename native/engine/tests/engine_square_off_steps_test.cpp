#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"
#include "tp/engine/journal.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <tuple>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::dec;

// Square off's bounded steps (IMPL-252): each phase ends at its deadline, the dispatch deadline
// (1 ms here).
class EngineSquareOffStepsTest : public tp::engine::test::SquareOffTest {
protected:
  void past_deadline() { settle(1'000'000); }
  void cancel_ack_lost() { // long 100 and target 2, whose cancel is never answered
    long_100();
    target_sell_20();
    fake().faults().lose_next_cancel_ack = true;
    ASSERT_TRUE(engine().square_off());
  }
  void crash_square_off(FaultPoint point, std::int64_t by = 0) { // then reopens, by ns later
    crash(point, [&] { std::ignore = engine().square_off(); });
    ASSERT_FALSE(HasFatalFailure());
    later(by);
    reopen();
  }
  std::string operations() {
    return query("SELECT group_concat(id || ' ' || state, ', ') FROM operations");
  }
  std::string deadline() { return query("SELECT coalesce(deadline_ns, '-') FROM operation_steps"); }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
// The target's cancel is never answered: at the deadline it is unconfirmed, never resent, and the
// operation ends, so Start is allowed again.
TEST_F(EngineSquareOffStepsTest, CancelAckLostMakesIncomplete) {
  cancel_ack_lost();
  EXPECT_EQ(deadline(), std::to_string(4'100 + 1'000'000)); // cancel phase, from the cancel
  settle();
  EXPECT_EQ(operations(), "1 running");
  past_deadline();
  const Order &target = EngineTestAccess::order(engine(), 2);
  EXPECT_TRUE(target.cancel_pending && target.cancel_unconfirmed);
  EXPECT_EQ(received_cancels(), 1U);
  EXPECT_EQ(received(), 2U); // no close
  EXPECT_EQ(steps(), "NSE:INFY INCOMPLETE_UNKNOWN 0 platform orders cancelled, 1 not final, "
                     "CANCEL_UNCONFIRMED");
  EXPECT_EQ(operations(), "1 incomplete");
  EXPECT_TRUE(engine().start("d1"));
}

// A target whose submit was never answered is UNKNOWN: no cancel, no close; the bucket is
// INCOMPLETE_UNKNOWN at once, as nothing is left to wait on.
TEST_F(EngineSquareOffStepsTest, UnknownOrderIncomplete) {
  long_100();
  fake().faults().lose_next_ack = true;
  target_sell_20();
  past_deadline();
  ASSERT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::unknown);
  ASSERT_TRUE(engine().square_off());
  EXPECT_EQ(received_cancels(), 0U);
  EXPECT_EQ(received(), 2U);
  EXPECT_EQ(steps(), "NSE:INFY INCOMPLETE_UNKNOWN 0 platform orders cancelled, 1 unknown, "
                     "UNKNOWN_ORDER");
  EXPECT_EQ(operations(), "1 incomplete");
}

// The broker answers nothing by the close deadline: the close becomes UNKNOWN, never resent.
TEST_F(EngineSquareOffStepsTest, CloseUnansweredAtDeadlineIncomplete) {
  long_100();
  fake().faults().delay_ns = 5'000'000;
  ASSERT_TRUE(engine().square_off());
  EXPECT_EQ(received(), 2U);
  EXPECT_EQ(deadline(), std::to_string(2'100 + 1'000'000)); // the close's, from its send
  past_deadline();
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::unknown);
  EXPECT_EQ(received(), 2U);
  EXPECT_EQ(steps(), "NSE:INFY INCOMPLETE_UNKNOWN 0 platform orders cancelled, 1 unknown, "
                     "UNKNOWN_ORDER");
  EXPECT_EQ(operations(), "1 incomplete");
}

// After a restart no tick has come yet: the uncapped MARKET close needs no price and is sent
// at once (owner 2026-11-08: no NO_REFERENCE_PRICE wait).
TEST_F(EngineSquareOffStepsTest, CloseNeedsNoTickAfterRestart) {
  long_100();
  restart();
  ASSERT_TRUE(engine().square_off());
  EXPECT_EQ(received(), 2U); // the buy and the close
  settle();
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 0 platform orders cancelled");
  EXPECT_EQ(operations(), "1 complete");
}

// The target is cancelled and the close of 100 sent, then a late fill of 20 on the target: short
// 20 at the close deadline, reported and never corrected.
TEST_F(EngineSquareOffStepsTest, LateFillAfterCloseReportsResidual) {
  long_100();
  target_sell_20();
  ASSERT_TRUE(engine().square_off());
  settle();
  ASSERT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::cancelled);
  ASSERT_EQ(received(), 3U); // the close
  spy().inject(tp::adapters::BrokerFill{.broker_order_id =
                                            EngineTestAccess::order(engine(), 2).broker_order_id,
                                        .tag = journal().tag(2),
                                        .bucket = bucket("NSE:INFY"),
                                        .fill = {.broker_fill_id = "late-1",
                                                 .side = Side::sell,
                                                 .quantity = Quantity(20),
                                                 .price = dec("1600"),
                                                 .provider_ns = 50'000'000}});
  spy().inject(position(-20, 50'000'001)); // the broker's, after it: not ambiguous
  settle();
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(-20));
  EXPECT_EQ(operations(), "1 running"); // waits for fills until the close deadline
  past_deadline();
  EXPECT_EQ(received(), 3U);
  EXPECT_EQ(steps(), "NSE:INFY INCOMPLETE_RESIDUAL 1 platform orders cancelled, platform net -20");
  EXPECT_EQ(operations(), "1 incomplete");
}

// After CancelAckLostMakesIncomplete the cancel's answer arrives: a new Square off is a new
// operation, with its own close key.
TEST_F(EngineSquareOffStepsTest, RerunAfterIncompleteIsNewOperation) {
  cancel_ack_lost();
  past_deadline();
  ASSERT_EQ(operations(), "1 incomplete");
  update_of(2, OrderStatus::cancelled, 0, 5'000,
            EngineTestAccess::order(engine(), 2).broker_order_id.value());
  settle();
  ASSERT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::cancelled);
  const SquareOffResult again = engine().square_off();
  ASSERT_TRUE(again);
  EXPECT_EQ(again->operation.id, 2U);
  const Order &close = EngineTestAccess::order(engine(), 3);
  EXPECT_EQ(close.request_key.value(), "sq:2:1");
  EXPECT_TRUE(close.resolved.side == Side::sell && close.resolved.quantity == Quantity(100));
  settle();
  EXPECT_EQ(query("SELECT state FROM operation_steps WHERE operation_id = 2"), "CLOSED");
  EXPECT_EQ(operations(), "1 incomplete, 2 complete");
  EXPECT_EQ(received(), 3U);
}

// The close is sent, then the engine restarts before the broker answers: the close is UNKNOWN,
// the operation resumes, finds the close by its key and takes its late answer; nothing is resent.
TEST_F(EngineSquareOffStepsTest, ResumesAfterRestartNoDuplicateClose) {
  long_100();
  fake().faults().delay_ns = 5'000;
  ASSERT_TRUE(engine().square_off());
  ASSERT_EQ(received(), 2U);
  restart();
  ASSERT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::unknown);
  EXPECT_EQ(engine().square_off()->state, OperationState::running); // resumed, nothing new
  settle(); // a tick before the answer: the UNKNOWN close is waited on
  EXPECT_EQ(operations(), "1 running");
  settle(10'000);
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::filled);
  EXPECT_EQ(received(), 2U);
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 0 platform orders cancelled");
  EXPECT_EQ(operations(), "1 complete");
}

// A crash after the cancel is recorded, before it is sent: after the restart it is unconfirmed,
// never sent, and the bucket ends at a fresh deadline from the restart.
TEST_F(EngineSquareOffStepsTest, CancelNotSentBeforeCrashIsUnconfirmed) {
  long_100();
  target_sell_20();
  crash_square_off(FaultPoint::after_cancel_commit, 10'000);
  ASSERT_FALSE(HasFatalFailure());
  settle();
  EXPECT_EQ(deadline(), std::to_string(14'100 + 1'000'000));
  past_deadline();
  EXPECT_EQ(received_cancels(), 0U);
  EXPECT_EQ(steps(), "NSE:INFY INCOMPLETE_UNKNOWN 0 platform orders cancelled, 1 not final, "
                     "CANCEL_UNCONFIRMED");
  EXPECT_EQ(operations(), "1 incomplete");
}

// NIFTY is CLOSED before a restart, INFY waits for its target's lost cancel answer: after the
// restart the replayed answer lets INFY close with its own key; NIFTY's step is kept as it was.
TEST_F(EngineSquareOffStepsTest, ResumeKeepsFinishedBucketAsRecorded) {
  long_100();
  long_nifty_75();
  target_sell_20(); // order 3
  fake().faults().lose_next_cancel_ack = true;
  ASSERT_TRUE(engine().square_off());
  settle();
  ASSERT_EQ(steps(), "NFO:NIFTY26NOVFUT CLOSED 0 platform orders cancelled, NSE:INFY cancelling "
                     "cancel_sent 3");
  restart();
  settle(); // the replayed answer: the close is sent
  settle(); // its answer
  EXPECT_EQ(EngineTestAccess::order(engine(), 5).request_key.value(), "sq:1:2");
  EXPECT_EQ(received(), 5U);
  EXPECT_EQ(received_cancels(), 1U);
  EXPECT_EQ(steps(), "NFO:NIFTY26NOVFUT CLOSED 0 platform orders cancelled, NSE:INFY CLOSED 1 "
                     "platform orders cancelled");
  EXPECT_EQ(operations(), "1 complete");
}

// The engine stops after recording the close, before sending it: after the restart the close is
// found by its key, UNKNOWN and never sent; nothing answers it by the fresh deadline.
TEST_F(EngineSquareOffStepsTest, CloseRecordedNotSentUnknownAtDeadline) {
  long_100();
  crash_square_off(FaultPoint::after_intent_commit);
  ASSERT_FALSE(HasFatalFailure());
  settle();
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).request_key.value(), "sq:1:1");
  EXPECT_EQ(operations(), "1 running");
  past_deadline();
  EXPECT_EQ(received(), 1U);
  EXPECT_EQ(steps(), "NSE:INFY INCOMPLETE_UNKNOWN 0 platform orders cancelled, 1 unknown, "
                     "UNKNOWN_ORDER");
  EXPECT_EQ(operations(), "1 incomplete");
}

// The engine stops right after sending the close: after the restart its answer is taken; it is
// never sent again.
TEST_F(EngineSquareOffStepsTest, CloseSentBeforeCrashNotSentAgain) {
  long_100();
  crash_square_off(FaultPoint::after_adapter_submit);
  ASSERT_FALSE(HasFatalFailure());
  settle();
  EXPECT_EQ(received(), 2U);
  EXPECT_EQ(steps(), "NSE:INFY CLOSED 0 platform orders cancelled");
  EXPECT_EQ(operations(), "1 complete");
}

// The target is reported CANCELLED with 20 filled, no fill arriving: after a restart the broker
// replays that report, so the bucket still waits for the fills and sends no close.
TEST_F(EngineSquareOffStepsTest, ReplayedFillsMissingStillWaitedOn) {
  long_100();
  target_sell_20();
  const std::string target = EngineTestAccess::order(engine(), 2).broker_order_id.value();
  update_of(2, OrderStatus::cancelled, 20, 5'000, target);
  settle();
  ASSERT_TRUE(engine().square_off());
  restart();
  update_of(2, OrderStatus::cancelled, 20, 5'000, target); // the broker's replay
  settle();
  past_deadline();
  EXPECT_EQ(received(), 2U); // no close
  EXPECT_EQ(steps(), "NSE:INFY INCOMPLETE_UNKNOWN 0 platform orders cancelled, 1 unknown, "
                     "ORDER_FILLS_MISSING");
  EXPECT_EQ(operations(), "1 incomplete");
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
