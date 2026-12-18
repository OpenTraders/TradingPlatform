#include "engine_fixture.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"

#include <expected>
#include <gtest/gtest.h>
#include <optional>
#include <string>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;

class EngineIdempotencyTest : public tp::engine::test::EngineTest {
protected:
  // The reply to command, which a taken key gets at once.
  SubmitResult retry(const SubmitCommand &command) {
    std::optional<SubmitResult> got;
    engine().submit(command, [&](const SubmitResult &result) { got = result; });
    EXPECT_TRUE(got.has_value()) << "a taken key is answered at once";
    return got.value_or(std::unexpected(Rejection{.code = RejectCode::internal, .message = {}}));
  }
  std::string written() { // orders and events
    return query("SELECT count(*) FROM orders") + query("SELECT count(*) FROM events");
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each reply is checked first
TEST_F(EngineIdempotencyTest, SameKeySameParamsReturnsExisting) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  const SubmitResult sending = retry(buy_infy()); // before the broker answers
  ASSERT_TRUE(sending.has_value());
  EXPECT_EQ(sending->status, OrderStatus::pending_submit);
  engine().tick(1'100);
  ASSERT_TRUE(engine().stop_algo()); // the checks would refuse it now: ALGO_STOPPED
  SubmitCommand same = buy_infy();
  same.params.price = dec("1400.00"); // the same price
  const std::string before = written();
  const SubmitResult working = retry(same);
  ASSERT_TRUE(working.has_value());
  EXPECT_EQ(working->status, OrderStatus::working);
  ASSERT_EQ(sink().orders().size(), 1U);
  EXPECT_EQ(*working, sink().orders()[0]);
  EXPECT_EQ(replies().size(), 1U); // the first submit's only
  EXPECT_EQ(received(), 1U);
  EXPECT_EQ(written(), before); // the retry wrote nothing
}

TEST_F(EngineIdempotencyTest, ChangedParamsKeyConflict) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  SubmitCommand changed = buy_infy();
  changed.params.price = dec("1501");
  SubmitCommand over_cap = buy_infy();
  over_cap.params.quantity = Quantity(101);
  EXPECT_EQ(code(retry(changed)), RejectCode::key_conflict);
  EXPECT_EQ(code(retry(over_cap)), RejectCode::key_conflict); // looked up before the cap check
  EXPECT_EQ(written(), "11");
  EXPECT_EQ(received(), 1U);
  changed.scope = "s2"; // another strategy's keys are its own
  EXPECT_EQ(submit(changed), std::nullopt);
  EXPECT_EQ(received(), 2U);
}

TEST_F(EngineIdempotencyTest, OmittedQuantityDiffersFromResolved) {
  set_net("NSE:INFY", 100);
  SubmitCommand close = buy_infy("c1");
  close.params.side = Side::sell;
  close.params.purpose = Purpose::close;
  close.params.quantity = std::nullopt;
  EXPECT_EQ(submit(close), std::nullopt); // recorded as sell 100
  SubmitCommand sell_100 = close;
  sell_100.params.quantity = Quantity(100);
  EXPECT_EQ(code(retry(sell_100)), RejectCode::key_conflict);
  EXPECT_EQ(code(retry(close)), std::nullopt);
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineIdempotencyTest, LostAckBecomesUnknownAndRetryReturnsIt) {
  fake().faults().lose_next_ack = true;
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'000'099);
  EXPECT_TRUE(replies().empty());
  engine().tick(1'000'100); // the dispatch deadline
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_TRUE(replies()[0].has_value());
  EXPECT_EQ(replies()[0]->status, OrderStatus::unknown);
  EXPECT_EQ(query("SELECT status || revision FROM orders"), "unknown1");
  EXPECT_EQ(query("SELECT group_concat(kind, ' ') FROM events"), "order_intent order_unknown");
  ASSERT_EQ(sink().orders().size(), 1U);
  EXPECT_EQ(sink().orders()[0], *replies()[0]);
  engine().tick(2'000'100);
  EXPECT_EQ(replies().size(), 1U); // replied once
  EXPECT_EQ(retry(buy_infy()), replies()[0]);
  restart(); // keys are kept
  EXPECT_EQ(retry(buy_infy()), replies()[0]);
  EXPECT_EQ(received(), 1U); // never resent
  EXPECT_EQ(EngineConfig{}.dispatch_deadline_ns, 10'000'000'000) << "the manual's 10 seconds";
}

TEST_F(EngineIdempotencyTest, LateAnswerResolvesUnknown) {
  fake().faults().delay_ns = 2'000'000; // answered at 2'001'100
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'000'100);
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_TRUE(replies()[0].has_value());
  EXPECT_EQ(replies()[0]->status, OrderStatus::unknown);
  engine().tick(2'001'100);
  EXPECT_EQ(query("SELECT status FROM orders"), "working");
  EXPECT_EQ(replies().size(), 1U);
  ASSERT_EQ(sink().orders().size(), 2U);
  EXPECT_EQ(retry(buy_infy()), sink().orders()[1]);
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineIdempotencyTest, RejectedKeyNotReusable) {
  fake().faults().reject_next = true;
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  const SubmitResult same = retry(buy_infy()); // the rejected order, not a new one
  ASSERT_TRUE(same.has_value());
  EXPECT_EQ(same->status, OrderStatus::rejected);
  EXPECT_EQ(same->reject_reason, "injected reject");
  SubmitCommand smaller = buy_infy();
  smaller.params.quantity = Quantity(50);
  EXPECT_EQ(code(retry(smaller)), RejectCode::key_conflict);
  EXPECT_EQ(received(), 1U);
}

// Recovery itself: EngineResultsTest.InFlightUnconfirmedAfterRestart. Here, a retry after it.
TEST_F(EngineIdempotencyTest, PendingSubmitRecoveredAsUnknown) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt); // its answer is due at 1100
  restart();
  const SubmitResult recovered = retry(buy_infy());
  ASSERT_TRUE(recovered.has_value());
  EXPECT_EQ(recovered->status, OrderStatus::unknown);
  engine().tick(1'100); // the broker's answer resolves it
  const SubmitResult resolved = retry(buy_infy());
  ASSERT_TRUE(resolved.has_value());
  EXPECT_EQ(resolved->status, OrderStatus::working);
  EXPECT_EQ(received(), 1U);
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
