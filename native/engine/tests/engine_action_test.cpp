#include "engine_fixture.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"
#include "tp/engine/journal.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::code;
using tp::engine::test::dec;

// Fixture: order 1 (strategy s1 of d1, buy 100 NSE:INFY at 1400) is WORKING (broker order id F1)
// at clock 2000; a modify or cancel sent then has its deadline at 1'002'000.
class EngineActionTest : public tp::engine::test::ModifyTest {
protected:
  void unknown(std::int64_t quantity, std::string_view key = "m1") { // answer lost past deadline
    modify_unanswered(quantity, key);
    engine().tick(1'002'000);
  }
  // The broker's report of order 1: status, filled, its quantity (if any) and price, at
  // provider_ns.
  void report(OrderStatus status, std::int64_t filled, std::optional<std::int64_t> quantity,
              std::int64_t provider_ns, std::string_view price = "1400") {
    update_of(1, status, filled, provider_ns, "F1",
              {.quantity = quantity.transform([](std::int64_t units) { return Quantity(units); }),
               .price = dec(price)});
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
TEST_F(EngineActionTest, ModifyAckLostBecomesUnknownNotResent) {
  working();
  modify_unanswered(80);
  engine().tick(1'001'999);
  EXPECT_EQ(actions(), "modify pending 80 - -");
  engine().tick(1'002'000); // the deadline
  EXPECT_EQ(actions(), "modify unknown 80 - -");
  EXPECT_EQ(modify("m1", 80).value().action.action.status, ActionStatus::unknown);
  engine().tick(5'000'000);
  EXPECT_EQ(received_modifies(), 1U);
  EXPECT_EQ(query("SELECT count(*) FROM events WHERE kind = 'modify_unknown'"), "1");
}

// The deadline's commit fails: the modify stays pending, and is marked UNKNOWN at the next tick.
TEST_F(EngineActionTest, ModifyDeadlineCommitFailureRetried) {
  working();
  modify_unanswered(80);
  ASSERT_TRUE(fail("f", "BEFORE INSERT ON events"));
  engine().tick(1'002'000);
  EXPECT_EQ(actions(), "modify pending 80 - -");
  EXPECT_EQ(modify("m1", 80).value().action.action.status, ActionStatus::pending);
  ASSERT_TRUE(db().exec("DROP TRIGGER f"));
  engine().tick(1'002'001);
  EXPECT_EQ(actions(), "modify unknown 80 - -");
}

TEST_F(EngineActionTest, ModifyUnknownKeepsConfirmedParams) {
  working();
  unknown(80);
  EXPECT_EQ(order(), "working 100 1400 1");
  const ModifyReply again = modify("m1", 80);
  EXPECT_EQ(again.value().order.resolved.quantity, Quantity(100));
  EXPECT_EQ(again->order.modify_quantity, Quantity(80)); // it may still be applied
  EXPECT_EQ(again->order.params.price, dec("1400"));
  EXPECT_EQ(code(modify("m2", 70)), RejectCode::action_pending);
  restart();
  EXPECT_EQ(order(), "working 100 1400 1");
  EXPECT_EQ(actions(), "modify unknown 80 - -");
}

// A late answer is evidence: it resolves the UNKNOWN modify.
TEST_F(EngineActionTest, LateResultResolvesUnknownModify) {
  working();
  unknown(80);
  accept();
  engine().tick(2'000'000);
  EXPECT_EQ(order(), "working 80 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 80 - -");
  EXPECT_TRUE(modify("m2", 70)); // modifiable again
}

// The broker's report replayed by resync shows the new quantity: confirmed.
TEST_F(EngineActionTest, LaterUpdateResolvesUnknownModify) {
  working();
  unknown(80);
  spy().resync();
  engine().tick(2'000'000);
  EXPECT_EQ(order(), "working 80 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 80 - -");
  EXPECT_EQ(received_modifies(), 1U);
}

// 100 modified to 50, UNKNOWN; the broker applied it, 50 fill: FILLED at 50, and settled.
TEST_F(EngineActionTest, UnknownDecreaseFilledSettles) {
  working();
  unknown(50);
  fake().set_price(tp::engine::test::id("NSE:INFY"), dec("1400"));
  engine().tick(3'000'000);
  EXPECT_EQ(order(), "filled 50 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 50 - -");
  EXPECT_TRUE(EngineTestAccess::settled(engine(), bucket("NSE:INFY")));
}

// 60 modified to 100, UNKNOWN, 80 filled; a live report still at 60 shows nothing, a final one
// does: not applied, an overfill.
TEST_F(EngineActionTest, UnknownIncreaseRefusedOverfills) {
  working(tp::engine::test::buy_infy("k1", 60));
  unknown(100);
  spy().inject(fill_of_1("F1-1", 80));
  report(OrderStatus::partially_filled, 80, 60, 2'000'000);
  engine().tick(2'000'000);
  EXPECT_EQ(order(), "partially_filled 60 1400 1");
  report(OrderStatus::cancelled, 80, 60, 3'000'000);
  engine().tick(3'000'000);
  EXPECT_EQ(order(), "cancelled 60 1400 0");
  EXPECT_EQ(actions(), "modify rejected 100 - cancelled");
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:INFY OVERFILL"});
}

// 100 to 80 confirmed (its report at 3000), then back to 100, UNKNOWN: a report at 100 older than
// that one, or as old, shows nothing; a newer one confirms.
TEST_F(EngineActionTest, StaleUpdateShowsNoModify) {
  working();
  ASSERT_TRUE(modify("m1", 80));
  engine().tick(3'000);
  unknown(100, "m2");
  report(OrderStatus::working, 0, 100, 2'000);
  report(OrderStatus::working, 0, 100, 3'000); // as old as the one at 80
  engine().tick(1'500'000);
  EXPECT_EQ(actions(), "modify confirmed 80 - -, modify unknown 100 - -");
  report(OrderStatus::working, 0, 100, 4'000);
  engine().tick(1'600'000);
  EXPECT_EQ(order(), "working 100 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 80 - -, modify confirmed 100 - -");
}

// Each deadline tick must run at, until it passes: a submit's, a modify's, a cancel's, then a
// Square off phase's.
TEST_F(EngineActionTest, NextDeadlineIsTheEarliest) {
  EXPECT_EQ(engine().next_deadline(), std::nullopt);
  ASSERT_EQ(submit(tp::engine::test::buy_infy()), std::nullopt); // at clock 100
  EXPECT_EQ(engine().next_deadline(), 1'000'100);
  engine().tick(1'100); // WORKING
  EXPECT_EQ(engine().next_deadline(), std::nullopt);
  ASSERT_TRUE(clock().set(2'000));
  unknown(80);
  EXPECT_EQ(engine().next_deadline(), std::nullopt); // UNKNOWN: none
  ASSERT_TRUE(clock().set(1'003'000));
  fake().faults().lose_next_cancel_ack = true;
  ASSERT_TRUE(cancel());
  EXPECT_EQ(engine().next_deadline(), 2'003'000);
  engine().tick(2'003'000); // unconfirmed: none
  EXPECT_EQ(engine().next_deadline(), std::nullopt);
  ASSERT_TRUE(clock().set(2'004'000));
  ASSERT_TRUE(engine().square_off()); // waits for the cancel
  EXPECT_EQ(engine().next_deadline(), 3'004'000);
}

// A pending modify's deadline, earlier than a later submit's.
TEST_F(EngineActionTest, NextDeadlineOfPendingModify) {
  working();
  modify_unanswered(80);
  ASSERT_TRUE(clock().set(5'000));
  ASSERT_EQ(submit(tp::engine::test::buy_infy("k2")), std::nullopt);
  EXPECT_EQ(engine().next_deadline(), 1'002'000);
}

// 100 to 80 confirmed by its answer alone, then back to 100, UNKNOWN: a report at 100 may come from
// before the first modify, so a live one confirms only after a report at 80.
TEST_F(EngineActionTest, ResultConfirmedThenOldReportShowsNoModify) {
  working();
  modify_unanswered(80);
  accept();
  engine().tick(5'000);
  unknown(100, "m2");
  report(OrderStatus::working, 0, 100, 1'500'000);
  engine().tick(1'500'000);
  EXPECT_EQ(order(), "working 80 1400 1");
  report(OrderStatus::working, 0, 80, 1'600'000);
  report(OrderStatus::working, 0, 100, 1'700'000);
  engine().tick(1'700'000);
  EXPECT_EQ(order(), "working 100 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 80 - -, modify confirmed 100 - -");
}

// Across a restart nothing shows which terms a report predates: as after a confirmed modify.
TEST_F(EngineActionTest, RestartedModifyNeedsReportOfConfirmedTerms) {
  working();
  unknown(80);
  restart();
  report(OrderStatus::working, 0, 80, 2'000'000);
  engine().tick(2'000'000);
  EXPECT_EQ(actions(), "modify unknown 80 - -");
  report(OrderStatus::working, 0, 100, 2'100'000);
  report(OrderStatus::working, 0, 80, 2'200'000);
  engine().tick(2'200'000);
  EXPECT_EQ(actions(), "modify confirmed 80 - -");
}

// 60 modified to 100, UNKNOWN; the broker applied it and 100 filled before its report: FILLED at
// 100, and settled.
TEST_F(EngineActionTest, UnknownIncreaseFilledSettles) {
  working(tp::engine::test::buy_infy("k1", 60));
  unknown(100);
  fake().set_price(tp::engine::test::id("NSE:INFY"), dec("1400"));
  engine().tick(3'000'000);
  EXPECT_EQ(order(), "filled 100 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 100 - -");
  EXPECT_TRUE(EngineTestAccess::settled(engine(), bucket("NSE:INFY")));
}

// The answer accepting 60 -> 100 comes after the 100 filled: FILLED at 100, no overfill.
TEST_F(EngineActionTest, ResultAfterFillsTakesIncrease) {
  working(tp::engine::test::buy_infy("k1", 60));
  modify_unanswered(100);
  spy().inject(fill_of_1("F1-1", 100));
  accept();
  engine().tick(5'000);
  EXPECT_EQ(order(), "filled 100 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 100 - -");
  EXPECT_TRUE(sink().ambiguous().empty());
}

// A pending price-only modify, before its deadline: the report at the new price confirms it.
TEST_F(EngineActionTest, PendingPriceModifyResolvedByReport) {
  working();
  fake().faults().lose_next_modify_ack = true;
  ASSERT_TRUE(modify("m1", std::nullopt, "1410"));
  report(OrderStatus::working, 0, 100, 3'000, "1410");
  engine().tick(3'000);
  EXPECT_EQ(order(), "working 100 1410 0");
  EXPECT_EQ(actions(), "modify confirmed - 1410 -");
}

// A final report without the new quantity shows nothing; a conflicting final one ends the modify.
TEST_F(EngineActionTest, FinalReportWithoutValueThenConflictRejects) {
  working();
  unknown(80);
  report(OrderStatus::cancelled, 0, std::nullopt, 2'000'000);
  engine().tick(2'000'000);
  EXPECT_EQ(order(), "cancelled 100 1400 1");
  EXPECT_EQ(actions(), "modify unknown 80 - -");
  report(OrderStatus::filled, 100, 100, 2'100'000);
  engine().tick(2'100'000);
  EXPECT_EQ(order(), "cancelled 100 1400 0");
  EXPECT_EQ(actions(), "modify rejected 80 - order_update_conflict");
}

// The verdict's commit fails: the modify and order stay as they were; the report again confirms.
TEST_F(EngineActionTest, ReportVerdictCommitFailureRetried) {
  working();
  unknown(80);
  ASSERT_TRUE(fail("f", "BEFORE INSERT ON events"));
  report(OrderStatus::working, 0, 80, 2'000'000);
  engine().tick(2'000'000);
  EXPECT_EQ(order(), "working 100 1400 1");
  EXPECT_EQ(modify("m1", 80).value().action.action.status, ActionStatus::unknown);
  ASSERT_TRUE(db().exec("DROP TRIGGER f"));
  report(OrderStatus::working, 0, 80, 2'000'000);
  engine().tick(2'000'001);
  EXPECT_EQ(actions(), "modify confirmed 80 - -");
}

TEST_F(EngineActionTest, ModifyWhileCancelPendingRejected) {
  working();
  fake().faults().lose_next_cancel_ack = true;
  ASSERT_TRUE(cancel());
  EXPECT_EQ(code(modify("m1", 80)), RejectCode::action_pending);
  engine().tick(1'002'000); // cancel_unconfirmed: still refused
  EXPECT_EQ(code(modify("m1", 80)), RejectCode::action_pending);
  EXPECT_EQ(actions(), "cancel pending - - -"); // nothing recorded
  EXPECT_EQ(received_modifies(), 0U);
}

TEST_F(EngineActionTest, CancelWhileModifyPendingRejected) {
  working();
  modify_unanswered(80);
  EXPECT_EQ(code(cancel()), RejectCode::action_pending);
  EXPECT_EQ(actions(), "modify pending 80 - -"); // nothing recorded
  EXPECT_EQ(received_cancels(), 0U);
  engine().tick(1'002'000); // UNKNOWN: a cancel is sent (ADR-0006 B)
  EXPECT_TRUE(cancel().value().cancel_pending);
  EXPECT_EQ(received_cancels(), 1U);
}

TEST_F(EngineActionTest, CrashBeforeModifyCommitRecordsNothing) {
  working();
  crash(FaultPoint::before_modify_commit, [&] { EXPECT_TRUE(modify("m1", 80)); });
  if (HasFatalFailure()) {
    return;
  }
  reopen();
  EXPECT_EQ(order(), "working 100 1400 0");
  EXPECT_EQ(actions(), "");
  EXPECT_TRUE(modify("m1", 80)); // a new modify is sent
  EXPECT_EQ(received_modifies(), 1U);
}

// Recorded but never sent: UNKNOWN after the restart, and the same key sends nothing.
TEST_F(EngineActionTest, CrashAfterModifyCommitUnknownNotSent) {
  working();
  crash(FaultPoint::after_modify_commit, [&] { EXPECT_TRUE(modify("m1", 80)); });
  if (HasFatalFailure()) {
    return;
  }
  reopen();
  EXPECT_EQ(order(), "working 100 1400 1");
  EXPECT_EQ(modify("m1", 80).value().action.action.status, ActionStatus::unknown);
  EXPECT_EQ(code(modify("m2", 70)), RejectCode::action_pending);
  EXPECT_EQ(received_modifies(), 0U);
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
