#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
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
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;

// Fixture: order 1 (strategy s1 of d1, buy 100 NSE:INFY at 1400) is WORKING (broker order id F1)
// at clock 2000; a modify sent then is answered at 3000.
class EngineModifyTest : public tp::engine::test::ModifyTest {};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
TEST_F(EngineModifyTest, SentWithModifyPending) {
  working();
  const ModifyReply sent = modify("m1", 80, "1410");
  ASSERT_TRUE(sent);
  EXPECT_TRUE(sent->order.modify_pending);
  EXPECT_EQ(sent->action.action.status, ActionStatus::pending);
  EXPECT_EQ(order(), "working 100 1400 1");
  EXPECT_EQ(actions(), "modify pending 80 1410 -");
  const std::string tag = journal().tag(1);
  EXPECT_EQ(events(), "order_intent " + tag + ", order_working " + tag + ", modify_requested " +
                          tag + " 1"); // action 1
  EXPECT_EQ(received_modifies(), 1U);
  EXPECT_EQ(sink().orders().back(), sent->order);
}

TEST_F(EngineModifyTest, ModifyKeyReplay) {
  working();
  const ModifyReply sent = modify("m1", 80);
  ASSERT_TRUE(sent);
  EXPECT_EQ(modify("m1", 80).value().action, sent->action); // nothing sent again
  EXPECT_EQ(code(modify("m1", 70)), RejectCode::key_conflict);
  EXPECT_EQ(code(modify("m1", 80, "1410")), RejectCode::key_conflict);
  ASSERT_TRUE(engine().stop_algo());
  EXPECT_EQ(modify("m1", 80).value().order, sent->order); // looked up before the algo gate
  EXPECT_EQ(received_modifies(), 1U);
  EXPECT_EQ(actions(), "modify pending 80 - -");
}

TEST_F(EngineModifyTest, ModifyKeyNamespaceSeparate) {
  working();
  ASSERT_TRUE(modify("k1", 80)); // order 1's own key, as a modify key
  ASSERT_EQ(submit(buy_infy("m1")), std::nullopt);
  engine().tick(3'000);
  EXPECT_TRUE(modify("k1", 80, std::nullopt, kOperatorScope, 2)); // another scope's key
  EXPECT_EQ(actions(), "modify confirmed 80 - -, modify pending 80 - -");
}

TEST_F(EngineModifyTest, ModifyKeyOtherOrderAndAsOrderKey) {
  working();
  ASSERT_TRUE(modify("m1", 80));
  ASSERT_EQ(submit(buy_infy("m1")), std::nullopt); // a modify key as an order key: order 2
  engine().tick(3'000);
  EXPECT_EQ(code(modify("m1", 80, std::nullopt, "s1", 2)), RejectCode::key_conflict);
}

TEST_F(EngineModifyTest, UnknownOrderAndStoppedAlgoRefused) {
  fake().faults().lose_next_ack = true;
  ASSERT_EQ(submit(buy_infy()), std::nullopt);
  restart();
  ASSERT_EQ(EngineTestAccess::order(engine(), 1).status, OrderStatus::unknown);
  EXPECT_EQ(code(modify("m1", 80)), RejectCode::not_modifiable);
  ASSERT_EQ(submit(buy_infy("k2")), std::nullopt); // order 2
  engine().tick(3'000);
  ASSERT_TRUE(engine().stop_algo());
  EXPECT_EQ(code(modify("m2", 80, std::nullopt, "s1", 2)), RejectCode::algo_stopped);
}

TEST_F(EngineModifyTest, ModifyReplayOnFinalOrder) {
  working();
  ASSERT_TRUE(modify("m1", 80));
  spy().inject(fill_of_1("F1-1", 100));
  engine().tick(2'000);
  const ModifyReply replayed = modify("m1", 80);
  EXPECT_EQ(replayed.value().order.status, OrderStatus::filled);
  EXPECT_EQ(replayed->action.action.status, ActionStatus::pending);
  EXPECT_EQ(code(modify("m1", 90)), RejectCode::key_conflict);
  EXPECT_EQ(code(modify("m2", 90)), RejectCode::not_modifiable);
}

TEST_F(EngineModifyTest, RefusedInOrderNothingRecorded) {
  ASSERT_EQ(submit(buy_infy()), std::nullopt);
  EXPECT_EQ(code(modify("m1", 80)), RejectCode::not_modifiable); // PENDING_SUBMIT
  engine().tick(1'100);
  EXPECT_EQ(code(modify("m1", std::nullopt)), RejectCode::invalid_argument); // no new value
  EXPECT_EQ(code(modify("bad key", 80)), RejectCode::invalid_argument);
  EXPECT_EQ(code(modify("m1", 80, std::nullopt, "s1", 9)), RejectCode::unknown_order);
  EXPECT_EQ(code(modify("m1", 80, std::nullopt, "s2")), RejectCode::unknown_order);
  EXPECT_EQ(code(engine().modify({.scope = "s1",
                                  .request_key = "m1",
                                  .engine_order_id = 1,
                                  .quantity = Quantity(80),
                                  .deployment_id = "d9"})),
            RejectCode::not_started);
  ASSERT_TRUE(modify("m1", 80));
  EXPECT_EQ(code(modify("m2", 70)), RejectCode::action_pending); // modify_pending
  EXPECT_EQ(received_modifies(), 1U);
  EXPECT_EQ(actions(), "modify pending 80 - -");
}

TEST_F(EngineModifyTest, PendingModifyUnknownAfterRestart) {
  working();
  modify_unanswered(80);
  restart();
  EXPECT_EQ(actions(), "modify unknown 80 - -");
  EXPECT_EQ(modify("m1", 80).value().action.action.status, ActionStatus::unknown);
  EXPECT_EQ(code(modify("m2", 70)), RejectCode::action_pending); // resolved by IMPL-251
}

TEST_F(EngineModifyTest, ConfirmedSetsCurrentTerms) {
  working();
  ASSERT_TRUE(modify("m1", 80, "1410"));
  engine().tick(3'000);
  EXPECT_EQ(order(), "working 80 1410 0");
  EXPECT_EQ(actions(), "modify confirmed 80 1410 -");
  EXPECT_EQ(kinds(), "order_intent order_working modify_requested modify_confirmed");
  const Order &now = EngineTestAccess::order(engine(), 1);
  EXPECT_EQ(now.params.quantity, Quantity(100)); // as sent
  EXPECT_EQ(sink().orders().back(), now);
  EXPECT_EQ(modify("m1", 80, "1410").value().action.action.status, ActionStatus::confirmed);
  spy().inject(tp::adapters::ModifyResult{.action_id = 1, .accepted = false, .reason = "late"});
  engine().tick(4'000);
  EXPECT_EQ(actions(), "modify confirmed 80 1410 -"); // an answer is taken once
  restart();
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).resolved.quantity, Quantity(80));
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).params.price, dec("1410"));
}

TEST_F(EngineModifyTest, RefusedByBrokerKeepsTerms) {
  working();
  modify_unanswered(80);
  spy().inject(tp::adapters::ModifyResult{.action_id = 1, .accepted = false, .reason = "no"});
  engine().tick(3'000);
  EXPECT_EQ(order(), "working 100 1400 0");
  EXPECT_EQ(actions(), "modify rejected 80 - no");
  EXPECT_EQ(modify("m1", 80).value().action.reject_reason, "no");
  EXPECT_TRUE(modify("m2", 90)); // modifiable again
}

TEST_F(EngineModifyTest, ModifyBelowFilledRejected) {
  working();
  spy().inject(fill_of_1("F1-1", 40));
  engine().tick(2'000);
  const ModifyReply below = modify("m1", 30);
  EXPECT_EQ(code(below), RejectCode::invalid_argument);
  EXPECT_EQ(below.error().message, "quantity 30 is below the filled 40");
  EXPECT_TRUE(modify("m2", 40)); // what is filled: nothing more
  EXPECT_EQ(actions(), "modify pending 40 - -");
}

TEST_F(EngineModifyTest, ModifyToFilledMakesFilled) {
  working();
  spy().inject(fill_of_1("F1-1", 40));
  engine().tick(2'000);
  ASSERT_TRUE(modify("m1", 40));
  engine().tick(3'000);
  EXPECT_EQ(order(), "filled 40 1400 0");
  EXPECT_EQ(buckets(), ""); // no overfill
}

TEST_F(EngineModifyTest, PendingDecreaseFilledThenConfirmed) {
  working();
  modify_unanswered(50);
  spy().inject(fill_of_1("F1-1", 50));
  engine().tick(3'000);
  EXPECT_EQ(order(), "partially_filled 100 1400 1");
  spy().inject(tp::adapters::ModifyResult{.action_id = 1, .accepted = true, .reason = "ok"});
  engine().tick(4'000);
  EXPECT_EQ(order(), "filled 50 1400 0");
  EXPECT_EQ(actions(), "modify confirmed 50 - -"); // an accepted modify has no reason
  EXPECT_EQ(buckets(), "");
}

TEST_F(EngineModifyTest, NewTermsChecked) {
  working();
  EXPECT_EQ(code(modify("m1", 101)), RejectCode::cap_quantity);
  EXPECT_EQ(code(modify("m1", std::nullopt, "1400.03")), RejectCode::invalid_argument); // tick
  EXPECT_EQ(code(engine().modify({.scope = "s1",
                                  .request_key = "m1",
                                  .engine_order_id = 1,
                                  .trigger = dec("1390"),
                                  .deployment_id = "d1"})),
            RejectCode::invalid_argument); // a LIMIT order has no trigger
  EXPECT_EQ(received_modifies(), 0U);
  EXPECT_EQ(actions(), "");
}

TEST_F(EngineModifyTest, CapOnTheWholeNewQuantity) {
  working();
  spy().inject(fill_of_1("F1-1", 40));
  engine().tick(2'000);
  EXPECT_EQ(code(modify("m1", 101)), RejectCode::cap_quantity); // 61 left, 101 in all
  start({.max_quantity = Quantity(100), .max_value = dec("100000")});
  EXPECT_EQ(code(modify("m1", 80)), RejectCode::cap_value); // 80 at 1400 is 112000
  EXPECT_TRUE(modify("m1", 70));                            // 98000
}

TEST_F(EngineModifyTest, CancelWhileModifyPending) {
  working();
  modify_unanswered(80);
  EXPECT_EQ(code(cancel()), RejectCode::action_pending);
  restart(); // the modify is UNKNOWN: a cancel is allowed (ADR-0006 B)
  EXPECT_TRUE(cancel());
  EXPECT_EQ(actions(), "modify unknown 80 - -, cancel pending - - -");
}

TEST_F(EngineModifyTest, ModifyOfCancelPendingRefused) {
  working();
  ASSERT_TRUE(cancel());
  EXPECT_EQ(code(modify("m1", 80)), RejectCode::action_pending);
  EXPECT_EQ(received_modifies(), 0U);
}

TEST_F(EngineModifyTest, FillsUpToPendingIncrease) {
  working(buy_infy("k1", 60));
  modify_unanswered(100);
  spy().inject(fill_of_1("F1-1", 80));
  engine().tick(3'000);
  EXPECT_EQ(order(), "partially_filled 60 1400 1"); // not FILLED, no overfill
  EXPECT_EQ(buckets(), "");
  spy().inject(tp::adapters::ModifyResult{.action_id = 1, .accepted = false, .reason = "no"});
  engine().tick(4'000);
  EXPECT_EQ(order(), "filled 60 1400 0"); // 80 filled of 60: an overfill
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:INFY OVERFILL"});
  EXPECT_EQ(kinds(), "order_intent order_working modify_requested fill modify_rejected "
                     "modify_overfill bucket_ambiguous");
}

TEST_F(EngineModifyTest, SquareOffCancelsDespiteUnknownModify) {
  working();
  modify_unanswered(80);
  restart(); // the modify is UNKNOWN: it does not block Square off's cancel (ADR-0006 B)
  ASSERT_TRUE(engine().square_off());
  EXPECT_EQ(received_cancels(), 1U);
}

// Exits: NSE:INFY intraday, platform long 100 (order 1, filled at 1500); exits at 1600 rest.
class EngineModifyExitTest : public EngineModifyTest {
protected:
  void SetUp() override {
    EngineModifyTest::SetUp();
    ASSERT_EQ(submit(crossing()), std::nullopt);
    settle();
  }
  void settle() {
    at_ += 2'000;
    ASSERT_TRUE(clock().set(at_));
    engine().tick(at_);
  }
  void exit(std::string_view key, std::optional<std::int64_t> quantity,
            std::string_view price = "1600") {
    ASSERT_EQ(submit(close_sell(key, quantity, dec(price))), std::nullopt);
    settle();
  }
  void broker_60() { // a manual sell of 40: the bucket is ambiguous, the broker long 60
    fake().external_fill(bucket("NSE:INFY"), Side::sell, Quantity(40), dec("1500"));
    settle();
    ASSERT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  }
  ModifyReply resize(std::string_view key, std::uint64_t id, std::optional<std::int64_t> quantity,
                     std::optional<std::string_view> price = std::nullopt) {
    return modify(key, quantity, price, "s1", id);
  }

private:
  std::int64_t at_ = 2'000;
};

TEST_F(EngineModifyExitTest, ModifyWouldFlipRejected) {
  exit("e1", 60);                                                        // order 2
  EXPECT_EQ(code(resize("m1", 2, 120)), RejectCode::purpose_would_flip); // before the cap
  EXPECT_TRUE(resize("m2", 2, 100));
}

TEST_F(EngineModifyExitTest, FullCloseFixedAfterLaterFill) {
  exit("e1", std::nullopt); // order 2: sell 100, the full position
  exit("e2", 40, "1500");   // order 3 fills: long 60
  ASSERT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(60));
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).resolved.quantity, Quantity(100)); // not resized
  EXPECT_EQ(code(resize("m1", 2, std::nullopt, "1610")), RejectCode::purpose_would_flip);
  EXPECT_TRUE(resize("m2", 2, 60));
}

TEST_F(EngineModifyExitTest, ModifyAmbiguousAboveBrokerRejected) {
  broker_60();
  exit("e1", 30); // order 2
  exit("e2", 20); // order 3: another resting exit
  EXPECT_EQ(code(resize("m1", 2, 41)), RejectCode::ambiguous_exceeds_broker_position);
  EXPECT_TRUE(resize("m2", 2, 40)); // not counted against itself
}

TEST_F(EngineModifyExitTest, PendingDecreaseHoldsItsRoom) {
  broker_60();
  exit("e1", 60); // order 2
  fake().faults().lose_next_modify_ack = true;
  ASSERT_TRUE(resize("m1", 2, 20));
  EXPECT_EQ(code(submit(close_sell("e2", 40, dec("1600")))),
            RejectCode::ambiguous_exceeds_broker_position); // 60 may still fill
  spy().inject(tp::adapters::ModifyResult{.action_id = 1, .accepted = true, .reason = {}});
  settle();
  EXPECT_EQ(submit(close_sell("e2", 40, dec("1600"))), std::nullopt);
}

TEST_F(EngineModifyExitTest, PendingDecreaseHoldsItsRoomAfterRestart) {
  broker_60();
  exit("e1", 60); // order 2
  fake().faults().lose_next_modify_ack = true;
  ASSERT_TRUE(resize("m1", 2, 20));
  restart(); // the modify is UNKNOWN: it may still be applied, or not
  settle();
  EXPECT_EQ(code(submit(close_sell("e2", 40, dec("1600")))),
            RejectCode::ambiguous_exceeds_broker_position); // 60 may still fill
}

TEST_F(EngineModifyExitTest, AmbiguousWithoutBrokerPositionRejected) {
  broker_60();
  exit("e1", 30); // order 2
  restart();      // the broker position is unknown until reported again
  EXPECT_EQ(code(resize("m1", 2, 20)), RejectCode::broker_position_unknown);
  EXPECT_EQ(code(resize("m2", 2, std::nullopt, "1610")), RejectCode::broker_position_unknown);
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
