#include "engine_fixture.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"

#include <cstdint>
#include <format>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <tuple>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;
using tp::engine::test::id;

// Full recovery (ADR-0004, REQ-208): what a restart keeps from the journal, and what it reads from
// the broker again (its replay, BrokerAdapter::resync). Restarts reopen the same file with the
// same fake broker and clock (EngineTest::reopen).
class CrashRecoveryTest : public tp::engine::test::EngineTest {
protected:
  // NSE:INFY's platform and broker nets ("-" if unknown) and the ambiguous buckets.
  std::string infy() {
    const std::optional<Quantity> broker =
        EngineTestAccess::broker_net(engine(), bucket("NSE:INFY"));
    return std::format("platform {}, broker {}, marked '{}'",
                       EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")).units(),
                       broker ? std::to_string(broker->units()) : "-", buckets());
  }
  // The manual's example: platform long 100 (order 1, F1-1 at 1100), then a manual sell of 40 in
  // Kite (X1-1 at 2100): ambiguous, broker 60 (at 2101), then a restart.
  void long_100_manual_sell_40_then_restart() {
    EXPECT_EQ(submit(crossing()), std::nullopt);
    engine().tick(1'100);
    fake().external_fill(bucket("NSE:INFY"), Side::sell, Quantity(40), dec("1500"));
    engine().tick(2'100);
    EXPECT_EQ(infy(), "platform 100, broker 60, marked 'NSE:INFY EXTERNAL_FILL 100'");
    position_ns_ = EngineTestAccess::position_ns(engine(), bucket("NSE:INFY"));
    events_ = events();
    reopen();
    EXPECT_EQ(infy(), "platform 100, broker -, marked 'NSE:INFY EXTERNAL_FILL 100'");
  }
  // The statuses reported (on_order), then the fills and positions reported and the submits the
  // broker received.
  std::string reported() {
    std::string statuses;
    for (const Order &order : sink().orders()) {
      statuses += std::format("{} ", to_string(order.status));
    }
    return std::format("{}/ fills {}, positions {}, sent {}", statuses, sink().fills().size(),
                       sink().positions(), received());
  }
  [[nodiscard]] std::int64_t position_ns() const { return position_ns_; }
  [[nodiscard]] const std::string &events_before() const { return events_; }

private:
  std::int64_t position_ns_ = 0; // of the broker's position before the restart
  std::string events_;           // the audit events before the restart
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each reply is checked first
// C5: the crash came before the fill's commit. Two restarts before any poll queue two replays;
// the fill is counted once, with its position, and the broker's replayed position matches it.
// Beyond CrashRestartTest.FillBeforeCommitCountedOnceAfterRestart: the broker net, the sink and
// two queued replays.
TEST_F(CrashRecoveryTest, LostFillRedeliveredCountedOnce) {
  EXPECT_EQ(submit(crossing()), std::nullopt);
  crash(FaultPoint::before_fill_commit, [&] { engine().tick(1'100); });
  ASSERT_FALSE(HasFatalFailure());
  EXPECT_EQ(query("SELECT count(*) FROM fills") + "; " + reported(), // the fill not committed
            "0; working / fills 0, positions [], sent 1");
  reopen();
  restart();
  engine().tick(1'200);
  EXPECT_EQ(query("SELECT status || ' ' || (SELECT count(*) || ' ' || sum(quantity) FROM fills) "
                  "FROM orders"),
            "filled 1 100");
  EXPECT_EQ(std::format("{}; {}; {}", EngineTestAccess::order(engine(), 1).filled.units(), infy(),
                        reported()),
            "100; platform 100, broker 100, marked ''; working filled / fills 1, positions [100], "
            "sent 1");
}

// FU-1, C3 with the broker's answer still in flight at the crash: the order comes back UNKNOWN,
// and the answer, delivered after the restart, makes it WORKING. Never resent.
TEST_F(CrashRecoveryTest, AckInFlightAtCrashResolvesUnknown) {
  crash(FaultPoint::after_adapter_submit, [&] { std::ignore = submit(buy_infy()); });
  ASSERT_FALSE(HasFatalFailure());
  reopen();
  EXPECT_EQ(query("SELECT status FROM orders"), "unknown");
  engine().tick(1'100);
  EXPECT_EQ(query("SELECT status || ' ' || broker_order_id FROM orders"), "working F1");
  EXPECT_EQ(reported(), "working / fills 0, positions [], sent 1");
  EXPECT_TRUE(replies().empty()); // none to the crashed submit
}

// Orders with their fills, platform positions, ambiguity (OVERFILL and EXTERNAL_FILL) and a
// stopped deployment survive a restart; the broker's replay changes nothing and reports nothing.
TEST_F(CrashRecoveryTest, RecoversOrdersPositionsAmbiguity) {
  fake().faults().overfill_next = 5;
  EXPECT_EQ(submit(crossing()), std::nullopt);     // 1: F1-1 100, then F1-2 5
  EXPECT_EQ(submit(buy_infy("k2")), std::nullopt); // 2: rests at 1400
  fake().external_fill(bucket("NSE:TCS"), Side::buy, Quantity(7), dec("1500"));
  engine().tick(1'100);
  ASSERT_TRUE(engine().stop_algo("d1"));
  const std::string before = events();
  const auto told = [&] { return std::format("{}; {}", reported(), sink().ambiguous().size()); };
  const std::string before_told = told();
  reopen(); // from the journal alone
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(105));
  EXPECT_EQ(buckets(), "NSE:INFY OVERFILL 100, NSE:TCS EXTERNAL_FILL 100");
  engine().tick(1'200); // the replay
  const Order &first = EngineTestAccess::order(engine(), 1);
  const Order &second = EngineTestAccess::order(engine(), 2);
  EXPECT_EQ(std::format("{} {}, {} {}", to_string(first.status), first.filled.units(),
                        to_string(second.status), second.filled.units()),
            "filled 105, working 0");
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(105));
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:TCS")), Quantity(0));
  EXPECT_EQ(buckets(), "NSE:INFY OVERFILL 100, NSE:TCS EXTERNAL_FILL 100");
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")) &&
              EngineTestAccess::ambiguous(engine(), bucket("NSE:TCS")));
  EXPECT_EQ(code(submit(buy_infy("k3"))), RejectCode::algo_stopped);
  SubmitCommand full_close = close_sell("c1", std::nullopt); // the operator's: not gated
  full_close.scope = std::string{kOperatorScope};
  full_close.deployment_id.clear();
  EXPECT_EQ(code(submit(full_close)), RejectCode::ambiguous_bucket);
  EXPECT_EQ(events(), before);
  EXPECT_EQ(told(), before_told);
}

// An external fill recorded before the restart keeps its bucket ambiguous after it. The broker
// position is not kept: unknown until the broker's replay reports it again (the fake's with its
// original provider_ns). The replay marks nothing by itself: NSE:TCS, long 1 on both, stays clean.
TEST_F(CrashRecoveryTest, ExternalFillStaysAmbiguousBrokerNetReread) {
  SubmitCommand tcs = crossing();
  tcs.request_key = "t1";
  tcs.params.instrument = id("NSE:TCS");
  tcs.params.quantity = Quantity(1);
  tcs.params.price = dec("4000");
  EXPECT_EQ(submit(tcs), std::nullopt);
  long_100_manual_sell_40_then_restart();
  EXPECT_EQ(code(submit(close_sell("c1", 60))), RejectCode::broker_position_unknown);
  engine().tick(2'200); // the replay
  EXPECT_EQ(infy(), "platform 100, broker 60, marked 'NSE:INFY EXTERNAL_FILL 100'");
  EXPECT_EQ(EngineTestAccess::position_ns(engine(), bucket("NSE:INFY")), position_ns());
  EXPECT_EQ(EngineTestAccess::broker_net(engine(), bucket("NSE:TCS")), Quantity(1));
  EXPECT_EQ(events(), events_before());
  EXPECT_EQ(code(submit(close_sell("c2", std::nullopt))), RejectCode::ambiguous_bucket);
  EXPECT_EQ(code(submit(close_sell("c3", 61))), RejectCode::ambiguous_exceeds_broker_position);
  EXPECT_EQ(submit(close_sell("c4", 60)), std::nullopt);
}

// A replay without positions (the broker's position fetch failed) leaves the broker net unknown,
// so an explicit exit in the ambiguous bucket is BROKER_POSITION_UNKNOWN until a new report.
TEST_F(CrashRecoveryTest, ReplayWithoutPositionsBrokerNetStaysUnknown) {
  fake().faults().resync_without_positions = true;
  long_100_manual_sell_40_then_restart();
  engine().tick(2'200); // the replay
  EXPECT_EQ(infy(), "platform 100, broker -, marked 'NSE:INFY EXTERNAL_FILL 100'");
  EXPECT_EQ(code(submit(close_sell("c1", 60))), RejectCode::broker_position_unknown);
  fake().set_account_position(bucket("NSE:INFY"), Quantity(60));
  engine().tick(3'300);
  EXPECT_EQ(infy(), "platform 100, broker 60, marked 'NSE:INFY EXTERNAL_FILL 100'");
  EXPECT_EQ(submit(close_sell("c2", 60)), std::nullopt);
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
