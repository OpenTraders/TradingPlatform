#include "engine_fixture.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <format>
#include <gtest/gtest.h>
#include <iostream>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;

// ADR-0004 crash points: a FaultHook throws SimulatedCrash at its point, the test drops the
// engine and its Db as they are and reopens the same file with the same fake broker and clock.
class CrashRestartTest : public tp::engine::test::EngineTest {
protected:
  void crash_at(FaultPoint point) {
    crash(point, [&] { std::ignore = submit(buy_infy()); });
  }
  // Sends buy_infy at 1500, which fills at once (F1-1 of 100), and crashes at point in its fill,
  // after its WORKING answer (the one sink event): no fill is yet applied in memory or reported.
  void crash_at_fill(FaultPoint point) {
    std::ignore = submit(crossing()); // accepted: the state shows it
    crash(point, [&] { engine().tick(1'100); });
    EXPECT_EQ(sink().orders().size() + sink().fills().size() + sink().positions().size(), 1U);
    EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(0));
  }
  std::string state() { // the order's status, its fills' count and quantity
    return query("SELECT status || ' ' || (SELECT count(*) || ' ' || total(quantity) FROM fills) "
                 "FROM orders");
  }
  // After a restart, and again after a second one, the fill is counted once.
  void expect_filled_once_after_restarts() {
    reopen();
    for (const std::int64_t now_ns : {1'200, 1'300}) {
      engine().tick(now_ns); // the replay
      EXPECT_EQ(state(), "filled 1 100.0");
      EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(100));
      EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(100));
      restart();
    }
    EXPECT_EQ(received(), 1U);
  }
  // The status in the reply to a retry with a taken key, which comes at once (nullopt if none).
  std::optional<OrderStatus> retried_status() {
    std::optional<OrderStatus> status;
    engine().submit(buy_infy(), [&](const SubmitResult &result) {
      if (result) {
        status = result->status;
      }
    });
    return status;
  }
};

TEST(FaultHookTest, NamesRoundTrip) {
  for (std::uint8_t value = 0; value <= std::to_underlying(FaultPoint::after_modify_commit);
       ++value) {
    const auto point = static_cast<FaultPoint>(value);
    EXPECT_EQ(parse_fault_point(to_string(point)), point);
  }
  EXPECT_EQ(parse_fault_point("C1"), std::nullopt);
}

TEST(FaultHookTest, ProcessModeExits) {
  EXPECT_EXIT(
      {
        FaultHook hook;
        hook.arm(FaultPoint::after_adapter_submit, FaultHook::Mode::exit_process);
        hook.hit(FaultPoint::before_intent_commit); // not armed there
        hook.hit(FaultPoint::after_adapter_submit);
      },
      testing::ExitedWithCode(FaultHook::kExitCode), "");
}

// NOLINTBEGIN(bugprone-unchecked-optional-access): each reply is checked first
// C1: nothing was recorded or sent, so the same key creates the order, once.
TEST_F(CrashRestartTest, C1BeforeIntentCommitRetryCreatesOnce) {
  crash_at(FaultPoint::before_intent_commit);
  ASSERT_FALSE(HasFatalFailure());
  reopen();
  EXPECT_EQ(query("SELECT count(*) FROM orders") + query("SELECT count(*) FROM events"), "00");
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_TRUE(replies()[0].has_value());
  EXPECT_EQ(replies()[0]->status, OrderStatus::working);
  EXPECT_EQ(query("SELECT count(*) FROM orders"), "1");
  EXPECT_EQ(received(), 1U);
}

// C2: recorded, never sent. It comes back UNKNOWN and stays so: no evidence can come, and a retry
// returns it without sending it (Phase 2 limitation).
TEST_F(CrashRestartTest, C2IntentCommittedNotSentStaysUnknown) {
  crash_at(FaultPoint::after_intent_commit);
  ASSERT_FALSE(HasFatalFailure());
  reopen();
  EXPECT_EQ(query("SELECT status FROM orders"), "unknown");
  EXPECT_EQ(retried_status(), OrderStatus::unknown);
  engine().tick(2'000'100); // past any answer and the dispatch deadline
  restart();
  engine().tick(2'000'200);
  EXPECT_EQ(retried_status(), OrderStatus::unknown);
  EXPECT_EQ(query("SELECT status FROM orders"), "unknown");
  EXPECT_EQ(received(), 0U);
  EXPECT_TRUE(replies().empty() && sink().orders().empty());
}

// C3: sent, and the broker's answer reached the engine but was not recorded. It comes back
// UNKNOWN; resync replays the broker's WORKING report with its tag, which resolves it. Never
// resent.
TEST_F(CrashRestartTest, C3SentUnrecordedResolvedByResync) {
  crash_at(FaultPoint::after_adapter_submit);
  ASSERT_FALSE(HasFatalFailure());
  std::ignore = fake().poll(1'100); // the old engine got the answer, then crashed
  reopen();
  EXPECT_EQ(query("SELECT status FROM orders"), "unknown");
  EXPECT_EQ(retried_status(), OrderStatus::unknown);
  engine().tick(1'200); // the replay
  EXPECT_EQ(query("SELECT status || ' ' || broker_order_id FROM orders"), "working F1");
  ASSERT_EQ(sink().orders().size(), 1U);
  EXPECT_EQ(sink().orders()[0].status, OrderStatus::working);
  EXPECT_EQ(retried_status(), OrderStatus::working);
  EXPECT_EQ(received(), 1U);
  EXPECT_TRUE(replies().empty()); // none to the crashed submit
}

// C5: the crash came before the fill's commit; resync redelivers the fill and it is counted.
TEST_F(CrashRestartTest, FillBeforeCommitCountedOnceAfterRestart) {
  crash_at_fill(FaultPoint::before_fill_commit);
  ASSERT_FALSE(HasFatalFailure());
  EXPECT_EQ(state(), "working 0 0.0");
  expect_filled_once_after_restarts();
}

// The fill was committed, then the crash: recovered from the journal, its replay is a duplicate.
TEST_F(CrashRestartTest, FillAfterCommitCountedOnceAfterRestart) {
  crash_at_fill(FaultPoint::after_fill_commit);
  ASSERT_FALSE(HasFatalFailure());
  EXPECT_EQ(state(), "filled 1 100.0");
  expect_filled_once_after_restarts();
}
// NOLINTEND(bugprone-unchecked-optional-access)

// Informational (ADR-0004): one audit event per FULL commit, as the engine's smallest transaction.
TEST_F(CrashRestartTest, PrintsMedianCommitLatency) {
  constexpr int kCommits = 11;
  std::vector<std::int64_t> micros;
  for (int commit = 0; commit < kCommits; ++commit) {
    const auto start = std::chrono::steady_clock::now();
    auto tx = journal().begin();
    ASSERT_TRUE(tx.has_value());
    ASSERT_TRUE(journal().append_event(1, "latency_probe", "-"));
    ASSERT_TRUE(std::move(*tx).commit());
    micros.push_back(std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count());
  }
  const auto middle = micros.begin() + (kCommits / 2);
  std::ranges::nth_element(micros, middle);
  std::cout << std::format("median commit latency: {} us over {} FULL commits\n", *middle,
                           kCommits);
}

} // namespace
