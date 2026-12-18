#include "engine_fixture.hpp"
#include "order_fixture.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"

#include <cstdint>
#include <expected>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::domain::test::order_in;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using EngineResultsTest = tp::engine::test::EngineTest;

// NOLINTBEGIN(bugprone-unchecked-optional-access): each reply is checked first
TEST_F(EngineResultsTest, BrokerRejectRecorded) {
  fake().faults().reject_next = true;
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'099);
  EXPECT_TRUE(replies().empty());
  engine().tick(1'100); // the answer: 1 µs after the submit at 100
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_TRUE(replies()[0].has_value()) << "a broker refusal is a recorded order, not an error";
  EXPECT_EQ(replies()[0]->status, OrderStatus::rejected);
  EXPECT_EQ(replies()[0]->reject_reason, "injected reject");
  // Then the REJECTED OrderUpdate names the broker order id SubmitRejected did not.
  EXPECT_EQ(query("SELECT status || ' ' || reject_reason || ' ' || revision FROM orders"),
            "rejected injected reject 2");
  EXPECT_EQ(query("SELECT group_concat(kind || ' ' || detail, ', ') FROM events"),
            "order_intent " + journal().tag(1) + ", order_rejected " + journal().tag(1) +
                " injected reject, order_broker_id " + journal().tag(1));
  ASSERT_EQ(sink().orders().size(), 2U);
  EXPECT_EQ(sink().orders()[0], *replies()[0]);
  EXPECT_EQ(sink().orders()[1].broker_order_id, "F1");
}

TEST_F(EngineResultsTest, AcceptCommittedBeforeReply) {
  std::vector<std::string> seen; // the committed row and the events reported, at the reply
  engine().submit(buy_infy(), [&](const SubmitResult &result) {
    ASSERT_TRUE(result.has_value());
    seen.push_back(std::string{to_string(result->status)} + " " +
                   result->broker_order_id.value_or("-"));
    seen.push_back(db().autocommit() ? query("SELECT status || ' ' || broker_order_id FROM orders")
                                     : "open transaction");
    seen.push_back(std::to_string(sink().orders().size()));
  });
  engine().tick(1'100);
  EXPECT_EQ(seen, (std::vector<std::string>{"working F1", "working F1", "0"}));
  ASSERT_EQ(sink().orders().size(), 1U); // on_order after the reply
  EXPECT_EQ(sink().orders()[0].status, OrderStatus::working);
  EXPECT_EQ(query("SELECT kind FROM events WHERE id = 2"), "order_working");
}

TEST_F(EngineResultsTest, RepeatedResultChangesNothing) {
  fake().faults().duplicate_next_events = 1; // SubmitAccepted comes twice
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  EXPECT_EQ(replies().size(), 1U);
  EXPECT_EQ(sink().orders().size(), 1U);
  EXPECT_EQ(query("SELECT revision FROM orders") + query("SELECT count(*) FROM events"), "12");
}

TEST_F(EngineResultsTest, FailedResultCommitRepliesInternal) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  ASSERT_TRUE(fail("no_update", "BEFORE UPDATE ON orders"));
  engine().tick(1'100);
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_FALSE(replies()[0].has_value());
  EXPECT_EQ(replies()[0].error().code, RejectCode::internal);
  EXPECT_NE(replies()[0].error().message.find("injected store fault"), std::string::npos);
  EXPECT_TRUE(sink().orders().empty());
  EXPECT_EQ(query("SELECT status FROM orders") + query("SELECT count(*) FROM events"),
            "pending_submit1");
}

// The manual's "Refused by a check" row: an error, nothing recorded or sent, the key still free.
TEST_F(EngineResultsTest, RefusedByCheckNotRecorded) {
  SubmitCommand over = buy_infy();
  over.params.quantity = Quantity(101);
  EXPECT_EQ(code(submit(over)), RejectCode::cap_quantity);
  EXPECT_EQ(query("SELECT count(*) FROM orders") + query("SELECT count(*) FROM events"), "00");
  EXPECT_EQ(received(), 0U);
  EXPECT_EQ(submit(buy_infy()), std::nullopt); // same key
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineResultsTest, InFlightUnconfirmedAfterRestart) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt); // sent; its answer is due at 1100
  Order cancelling = order_in(OrderStatus::working);
  cancelling.request_key = RequestKey::parse("k2").value();
  cancelling.cancel_pending = true;
  auto tx = journal().begin().value();
  cancelling.engine_order_id =
      std::get<std::uint64_t>(journal().insert_order_intent("AB1234", cancelling).value());
  ASSERT_TRUE(journal().update_order(cancelling));
  ASSERT_TRUE(journal().insert_order_action(
      {.engine_order_id = 2, .kind = ActionKind::cancel, .scope = "s1"}));
  ASSERT_TRUE(std::move(tx).commit());
  restart();
  EXPECT_EQ(query("SELECT group_concat(status || cancel_pending || cancel_unconfirmed || revision, "
                  "' ') FROM orders"),
            "unknown001 working111");
  EXPECT_EQ(query("SELECT status FROM order_actions"), "pending"); // UNKNOWN is for modify only
  EXPECT_EQ(query("SELECT group_concat(kind, ' ') FROM events"),
            "order_intent recovered_unknown cancel_unconfirmed");
  engine().tick(1'100); // the answer sent before the restart: evidence for the UNKNOWN order
  EXPECT_EQ(query("SELECT status FROM orders WHERE id = 1"), "working");
  EXPECT_TRUE(replies().empty()); // the reply did not survive the restart
  ASSERT_EQ(sink().orders().size(), 1U);
  EXPECT_EQ(sink().orders()[0].status, OrderStatus::working);
}

TEST_F(EngineResultsTest, StoppedAlgoAndOperationRestored) {
  auto tx = journal().begin().value();
  ASSERT_TRUE(journal().set_deployment_state("d1", DeploymentState::stopped, "OPERATOR_STOP", 1));
  ASSERT_EQ(journal().create_operation("square_off", "d1", 2), 1U);
  ASSERT_TRUE(std::move(tx).commit());
  restart();
  EXPECT_EQ(code(submit(buy_infy())), RejectCode::algo_stopped);
  EXPECT_EQ(engine().start("d1").error().code, RejectCode::square_off_running);
  ASSERT_TRUE(EngineTestAccess::running(engine()).has_value());
  EXPECT_EQ(EngineTestAccess::running(engine())->id, 1U);
  SubmitCommand square_off = buy_infy();
  square_off.scope = kOperatorScope;
  EXPECT_EQ(submit(square_off), std::nullopt);
}

TEST_F(EngineResultsTest, RecoveredUnknownRejectedKeepsReason) {
  fake().faults().reject_next = true;
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  restart(); // UNKNOWN; the broker's answer is still due at 1100
  engine().tick(1'100);
  ASSERT_EQ(sink().orders().size(), 2U); // REJECTED, then its broker order id (OrderUpdate)
  EXPECT_EQ(sink().orders()[0].reject_reason, "injected reject");
  EXPECT_EQ(query("SELECT status || ' ' || reject_reason FROM orders"), "rejected injected reject");
}

TEST_F(EngineResultsTest, OverflowingNetFailsOpen) {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  record_filled("NSE:INFY", Side::buy, kMax, {kMax});
  record_filled("NSE:INFY", Side::buy, kMax, {kMax});
  try {
    restart();
    ADD_FAILURE() << "opened";
  } catch (const std::bad_expected_access<tp::store::DbError> &failed) {
    EXPECT_EQ(failed.error().code, SQLITE_CORRUPT);
    EXPECT_EQ(failed.error().message, "platform net overflow");
  }
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
