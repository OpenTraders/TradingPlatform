#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"

#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;

// Fixture: order 1 (strategy s1 of d1, buy 100 NSE:INFY at 1400) is WORKING (broker order id F1)
// at clock 2000; a cancel sent then is answered at 3000, and its deadline is 1'002'000.
class EngineCancelTest : public tp::engine::test::EngineTest {
protected:
  void cancel_unanswered() { // its answer is lost
    fake().faults().lose_next_cancel_ack = true;
    ASSERT_TRUE(cancel());
  }
  void crashing() { EXPECT_TRUE(cancel()); } // a crash point throws first
  std::string order() { // status, cancel_pending, cancel_unconfirmed of order 1
    return query("SELECT status || cancel_pending || cancel_unconfirmed FROM orders WHERE id = 1");
  }
  void answer(bool accepted) {
    spy().inject(tp::adapters::CancelResult{.action_id = 1, .accepted = accepted, .reason = "no"});
  }
  // Order 1 after its cancel answer was lost and the deadline passed.
  void unconfirmed() {
    working();
    cancel_unanswered();
    engine().tick(1'002'000);
    ASSERT_EQ(order(), "working11");
  }
  void restarted() {
    working();
    cancel_unanswered();
    engine().tick(3'000);
    restart(); // its resync replays the CANCELLED order
  }
  void replay_resolves() {
    EXPECT_EQ(order(), "working11");
    EXPECT_TRUE(EngineTestAccess::order(engine(), 1).cancel_unconfirmed);
    engine().tick(6'000'000);
    EXPECT_EQ(order(), "cancelled00");
    EXPECT_EQ(actions(), "cancel confirmed -");
    EXPECT_EQ(received_cancels(), 1U);
  }
  void still_unconfirmed() { // and never sent
    EXPECT_EQ(received_cancels(), 0U);
    EXPECT_EQ(order(), "working11");
    EXPECT_EQ(actions(), "cancel pending -");
  }
  std::string actions() {
    return query("SELECT group_concat(kind || ' ' || status || ' ' || coalesce(reject_reason, "
                 "'-'), ', ') FROM order_actions");
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
TEST_F(EngineCancelTest, SentOnceThenUnchanged) {
  working();
  const OrderResult sent = cancel();
  ASSERT_TRUE(sent);
  EXPECT_TRUE(sent->cancel_pending);
  EXPECT_EQ(sent->revision, sink().orders().front().revision + 1);
  EXPECT_EQ(order(), "working10");
  EXPECT_EQ(actions(), "cancel pending -");
  EXPECT_EQ(kinds(), "order_intent order_working cancel_requested");
  EXPECT_EQ(received_cancels(), 1U);
  EXPECT_TRUE(sink().orders().back().cancel_pending);
  EXPECT_EQ(cancel().value(), sent.value()); // a repeat while pending: unchanged, not resent
  EXPECT_EQ(received_cancels(), 1U);
  EXPECT_EQ(actions(), "cancel pending -");
}

TEST_F(EngineCancelTest, FinalOrderUnchanged) {
  working(crossing());
  EXPECT_EQ(cancel().value().status, OrderStatus::filled); // the order, not an error
  EXPECT_EQ(received_cancels(), 0U);
  EXPECT_EQ(actions(), "");
}

TEST_F(EngineCancelTest, RefusedNothingRecorded) {
  ASSERT_EQ(submit(buy_infy()), std::nullopt);
  EXPECT_EQ(code(cancel()), RejectCode::not_cancellable); // PENDING_SUBMIT
  engine().tick(1'100);
  EXPECT_EQ(code(cancel("s1", 9)), RejectCode::unknown_order);
  EXPECT_EQ(code(cancel("s2")), RejectCode::unknown_order); // another strategy's
  EXPECT_EQ(code(engine().cancel({.scope = "s1", .engine_order_id = 1, .deployment_id = "d9"})),
            RejectCode::not_started);
  EXPECT_EQ(received_cancels(), 0U);
  EXPECT_EQ(actions(), "");
}

TEST_F(EngineCancelTest, StoppedStrategyRefusedOperatorPasses) {
  working();
  ASSERT_TRUE(engine().stop_algo());
  EXPECT_EQ(code(cancel()), RejectCode::algo_stopped);
  EXPECT_EQ(received_cancels(), 0U);
  EXPECT_TRUE(cancel(kOperatorScope).value().cancel_pending); // Square off's cancels
  EXPECT_EQ(received_cancels(), 1U);
}

// UNKNOWN (its answer lost past the dispatch deadline), then WORKING with no broker order id.
TEST_F(EngineCancelTest, CancelUnknownNotCancellable) {
  fake().faults().lose_next_ack = true;
  ASSERT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'000'100);
  ASSERT_EQ(order(), "unknown00");
  EXPECT_EQ(code(cancel()), RejectCode::not_cancellable);
  update_1(OrderStatus::working, 0, "");
  engine().tick(1'000'200);
  ASSERT_EQ(order(), "working00");
  EXPECT_EQ(code(cancel()), RejectCode::not_cancellable);
  EXPECT_EQ(received_cancels(), 0U);
  EXPECT_EQ(actions(), "");
}

TEST_F(EngineCancelTest, CommitFailureInternalNothingSent) {
  working();
  ASSERT_TRUE(fail("f", "BEFORE INSERT ON order_actions"));
  EXPECT_EQ(code(cancel()), RejectCode::internal);
  EXPECT_FALSE(EngineTestAccess::order(engine(), 1).cancel_pending);
  EXPECT_EQ(received_cancels(), 0U);
  ASSERT_TRUE(db().exec("DROP TRIGGER f"));
  cancel_unanswered();
  ASSERT_TRUE(fail("f", "BEFORE INSERT ON events"));
  answer(false);
  engine().tick(1'002'000); // neither the refusal nor the deadline is committed
  EXPECT_EQ(order(), "working10");
  EXPECT_FALSE(EngineTestAccess::order(engine(), 1).cancel_unconfirmed);
  ASSERT_TRUE(db().exec("DROP TRIGGER f"));
  engine().tick(1'002'001); // the deadline, retried
  EXPECT_EQ(order(), "working11");
}

TEST_F(EngineCancelTest, ConfirmedThenCancelled) {
  working();
  ASSERT_TRUE(cancel());
  engine().tick(3'000);
  EXPECT_EQ(order(), "cancelled00");
  EXPECT_EQ(actions(), "cancel confirmed -");
  EXPECT_EQ(kinds(), "order_intent order_working cancel_requested cancel_accepted "
                     "order_cancelled cancel_confirmed");
  EXPECT_EQ(cancel().value().status, OrderStatus::cancelled); // final: unchanged, no new action
  EXPECT_EQ(received_cancels(), 1U);
  EXPECT_EQ(actions(), "cancel confirmed -");
}

TEST_F(EngineCancelTest, FillDuringCancelApplied) {
  working();
  fake().faults().fill_during_cancel = true;
  ASSERT_TRUE(cancel());
  engine().tick(3'000);
  EXPECT_EQ(order(), "cancelled00");
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(1));
  EXPECT_EQ(actions(), "cancel confirmed -");
}

// A fill of 30, then the cancel (sent once), then CANCELLED filled 30: net 30 at the broker too.
TEST_F(EngineCancelTest, PartialFillDuringCancelNoOverClose) {
  working();
  fake().faults().lose_next_cancel_ack = true; // the broker's answers are injected
  spy().inject(fill_of_1("F1-1", 30));
  engine().tick(2'000);
  ASSERT_EQ(order(), "partially_filled00");
  EXPECT_TRUE(cancel().value().cancel_pending);
  EXPECT_TRUE(cancel());
  EXPECT_EQ(received_cancels(), 1U);
  answer(true);
  update_1(OrderStatus::cancelled, 30);
  spy().inject(position(30, 5'000)); // fresh: after the fill's provider_ns
  engine().tick(3'000);
  EXPECT_EQ(order(), "cancelled00");
  EXPECT_EQ(actions(), "cancel confirmed -");
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(30));
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(30));
  EXPECT_EQ(buckets(), "");
}

// CANCELLED filled 30 before the fill (Kite's usual order): not settled until the fill lands.
TEST_F(EngineCancelTest, CancelledBeforePartialFill) {
  working();
  cancel_unanswered();
  update_1(OrderStatus::cancelled, 30);
  spy().inject(position(30, 5'000)); // fresh: after the fill's provider_ns
  engine().tick(3'000);
  EXPECT_EQ(order(), "cancelled00");
  EXPECT_EQ(buckets(), ""); // 30 reported filled, none recorded: no mismatch yet
  spy().inject(fill_of_1("F1-1", 30));
  engine().tick(4'000);
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(30));
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(30));
  EXPECT_EQ(buckets(), "");
}

// A 1-lot order the fill makes FILLED before the cancel lands: the cancel is rejected "filled".
TEST_F(EngineCancelTest, FilledBeforeCancelLands) {
  SubmitCommand one = buy_infy();
  one.params.quantity = Quantity(1);
  working(one);
  fake().faults().fill_during_cancel = true;
  ASSERT_TRUE(cancel());
  engine().tick(3'000);
  EXPECT_EQ(order(), "filled00");
  EXPECT_EQ(actions(), "cancel rejected filled"); // the broker's refusal comes after the fill
}

TEST_F(EngineCancelTest, FilledAfterDeadlineEndsCancel) {
  unconfirmed();
  spy().inject(fill_of_1("F1-1", 100));
  engine().tick(1'003'000);
  EXPECT_EQ(order(), "filled00");
  EXPECT_EQ(actions(), "cancel rejected filled");
  answer(true); // a late answer changes nothing
  engine().tick(1'004'000);
  EXPECT_EQ(actions(), "cancel rejected filled");
}

// Accepted but not CANCELLED by the deadline: unconfirmed, as after a restart.
TEST_F(EngineCancelTest, AcceptedThenUnconfirmedAtDeadline) {
  working();
  cancel_unanswered();
  answer(true);
  engine().tick(3'000);
  EXPECT_EQ(order(), "working10");
  EXPECT_EQ(actions(), "cancel pending -");
  engine().tick(1'002'000);
  EXPECT_EQ(order(), "working11");
  EXPECT_EQ(actions(), "cancel pending -");
}

TEST_F(EngineCancelTest, LateRefusalClearsBoth) {
  unconfirmed();
  const std::uint64_t revision = EngineTestAccess::order(engine(), 1).revision;
  answer(false);
  engine().tick(1'003'000);
  EXPECT_EQ(order(), "working00");
  EXPECT_EQ(actions(), "cancel rejected no");
  EXPECT_EQ(sink().orders().back().revision, revision + 1);
}

TEST_F(EngineCancelTest, RefusedByBrokerClearsFlags) {
  working();
  ASSERT_TRUE(cancel());
  answer(false);
  engine().tick(2'500);
  EXPECT_EQ(order(), "working00");
  EXPECT_EQ(actions(), "cancel rejected no");
  EXPECT_FALSE(sink().orders().back().cancel_pending);
  engine().tick(3'000); // the broker's own answer, ignored, then its CANCELLED report
  EXPECT_EQ(order(), "cancelled00");
  EXPECT_EQ(actions(), "cancel rejected no");
}

TEST_F(EngineCancelTest, LostAnswerUnconfirmedAtDeadlineNeverResent) {
  working();
  cancel_unanswered();
  engine().tick(1'001'999);
  EXPECT_EQ(order(), "working10");
  const std::size_t seen = sink().orders().size();
  engine().tick(1'002'000); // the deadline
  EXPECT_EQ(order(), "working11");
  EXPECT_TRUE(sink().orders().back().cancel_unconfirmed);
  EXPECT_EQ(sink().orders().size(), seen + 1); // once
  EXPECT_EQ(sink().orders().back().revision, sink().orders()[seen - 1].revision + 1);
  EXPECT_EQ(actions(), "cancel pending -"); // UNKNOWN is for modify only (D2)
  // A late acceptance: still unconfirmed until the order is final.
  answer(true);
  engine().tick(5'000'000);
  EXPECT_EQ(order(), "working11");
  EXPECT_EQ(sink().orders().size(), seen + 1);
  EXPECT_EQ(received_cancels(), 1U);
  spy().resync(); // the broker's CANCELLED, replayed: evidence that resolves it
  engine().tick(6'000'000);
  EXPECT_EQ(order(), "cancelled00");
  EXPECT_EQ(actions(), "cancel confirmed -");
  EXPECT_EQ(kinds(), "order_intent order_working cancel_requested cancel_unconfirmed "
                     "cancel_accepted order_cancelled cancel_confirmed");
}

// The cancel's answer is lost and the engine restarts: unconfirmed at once; the resync replay
// resolves it.
TEST_F(EngineCancelTest, PendingCancelUnconfirmedAfterRestart) {
  restarted();
  replay_resolves();
}

TEST_F(EngineCancelTest, CrashBeforeCommitRecordsNothing) {
  working();
  crash(FaultPoint::before_cancel_commit, [&] { crashing(); });
  if (HasFatalFailure()) {
    return;
  }
  reopen();
  EXPECT_EQ(order(), "working00");
  EXPECT_EQ(actions(), "");
  EXPECT_EQ(received_cancels(), 0U);
  EXPECT_TRUE(cancel().value().cancel_pending); // a new cancel is sent
  EXPECT_EQ(received_cancels(), 1U);
}

// Recorded but never sent: unconfirmed after the restart, and a repeat sends nothing.
TEST_F(EngineCancelTest, CrashAfterCommitUnconfirmedNotSent) {
  working();
  crash(FaultPoint::after_cancel_commit, [&] { crashing(); });
  if (HasFatalFailure()) {
    return;
  }
  reopen();
  still_unconfirmed();
  EXPECT_TRUE(cancel().value().cancel_unconfirmed);
  const std::size_t seen = sink().orders().size();
  engine().tick(2'000'000); // recovery's deadline: marked already, so no on_order
  EXPECT_EQ(sink().orders().size(), seen);
  restart(); // again: nothing new
  engine().tick(3'000'000);
  still_unconfirmed();
  EXPECT_EQ(query("SELECT count(*) FROM events WHERE kind = 'cancel_unconfirmed'"), "1");
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
