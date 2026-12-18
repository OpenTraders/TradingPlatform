#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/fault_hook.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;

// Broker positions (AccountPosition): the broker net and the POSITION_MISMATCH settle rule (D5).
class EnginePositionTest : public tp::engine::test::EngineTest {
protected:
  std::optional<Quantity> broker_net(std::string_view instrument) {
    return EngineTestAccess::broker_net(engine(), bucket(instrument));
  }
  // In memory: order 1's status and filled units, NSE:INFY's platform and broker nets ("-" if
  // unknown), then the ambiguous buckets.
  std::string state() {
    const Order &order = EngineTestAccess::order(engine(), 1);
    const std::optional<Quantity> broker = broker_net("NSE:INFY");
    return std::format("{} {}, platform {}, broker {}, marked '{}'", to_string(order.status),
                       order.filled.units(),
                       EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")).units(),
                       broker ? std::to_string(broker->units()) : "-", buckets());
  }
  // A manual sell of 40 in Kite (no tag, broker order id X1) at provider_ns.
  tp::adapters::BrokerFill manual_sell_40(std::int64_t provider_ns) {
    tp::adapters::BrokerFill manual = fill_of_1("X1-1", 40);
    manual.tag.reset();
    manual.broker_order_id = "X1";
    manual.fill.side = Side::sell;
    manual.fill.provider_ns = provider_ns;
    return manual;
  }
  static constexpr std::string_view kMarked = "NSE:INFY POSITION_MISMATCH 100";
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each net is checked first
// A pre-existing holding, with no platform order in the bucket, marks it once; the broker net is
// remembered and moves with later reports, which write nothing more. A position of another
// account is ignored.
TEST_F(EnginePositionTest, PreExistingHoldingMarksMismatch) {
  tp::adapters::AccountPosition foreign = position(70, 1'000);
  foreign.bucket.account = "ZZ9999";
  spy().inject(foreign);
  fake().set_account_position(bucket("NSE:INFY"), Quantity(50));
  engine().tick(1'100);
  EXPECT_EQ(EngineTestAccess::broker_net(engine(), foreign.bucket), std::nullopt);
  EXPECT_EQ(events(), "broker_position NSE:INFY intraday 50 platform 0, bucket_ambiguous "
                      "NSE:INFY intraday POSITION_MISMATCH");
  EXPECT_EQ(buckets(), kMarked);
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:INFY POSITION_MISMATCH"});
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(50));
  const std::string before = events();
  spy().inject(position(60, 2'000));
  spy().inject(position(60, 2'000));
  engine().tick(1'200);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(60));
  EXPECT_EQ(events(), before);
  EXPECT_EQ(sink().ambiguous().size(), 1U);
}

// A matching broker net, here delivered before the fill it counts, marks nothing; repeated
// reports (polls) write no audit event, and the broker net is memory only.
TEST_F(EnginePositionTest, MatchMarksNothingAndPollsWriteNothing) {
  fake().faults().deliver_position_before_fill = true;
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100); // the fake's position 100, then the fill of 100
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(100));
  spy().inject(position(100, 2'000));
  spy().inject(position(100, 2'001));
  engine().tick(1'200);
  EXPECT_EQ(kinds(), "order_intent order_working fill"); // no broker_position
  fake().faults().resync_without_positions = true;       // forgotten at a restart until replayed
  reopen();
  engine().tick(1'300); // the replay is due after the last poll
  EXPECT_EQ(broker_net("NSE:INFY"), std::nullopt);
  restart();
  engine().tick(1'400);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(100));
}

// While a platform order rests the mismatch is not evaluated; once the order is final it marks the
// bucket with the kept broker net.
TEST_F(EnginePositionTest, RestingOrderDefersMismatchUntilFinal) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt); // rests at 1400
  fake().set_account_position(bucket("NSE:INFY"), Quantity(50));
  engine().tick(1'100);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(50));
  EXPECT_EQ(buckets(), "");
  update_1(OrderStatus::cancelled, 0);
  engine().tick(1'200);
  EXPECT_EQ(buckets(), kMarked);
}

// A final update that reports fills the engine has not had yet is not settled: the position that
// counts them marks nothing, and once the fill comes the nets match.
TEST_F(EnginePositionTest, FinalUpdateBeforeItsFillMarksNothing) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  update_1(OrderStatus::cancelled, 40);
  spy().inject(position(40, 1'600));
  engine().tick(1'200);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(40));
  spy().inject(fill_of_1("F1-1", 40));
  spy().inject(position(40, 1'700));
  engine().tick(1'300);
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(40));
  EXPECT_EQ(buckets(), "");
}

// A position reported before the bucket's last platform fill (provider_ns) but delivered after it
// marks nothing; a newer mismatching one does.
TEST_F(EnginePositionTest, PositionOlderThanLastFillMarksNothing) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  spy().inject(fill_of_1("F1-1", 100)); // provider_ns 1000: FILLED
  spy().inject(position(0, 999));
  engine().tick(1'200);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(0));
  EXPECT_EQ(buckets(), "");
  spy().inject(position(70, 1'001));
  engine().tick(1'300);
  EXPECT_EQ(buckets(), kMarked);
}

// The mark is durable, the broker net is not: after a restart it is unknown until the replay,
// which marks nothing again.
TEST_F(EnginePositionTest, MarkSurvivesRestartAndReplayMarksOnce) {
  fake().set_account_position(bucket("NSE:INFY"), Quantity(50));
  engine().tick(1'100);
  const std::string before = events();
  reopen();
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  EXPECT_EQ(broker_net("NSE:INFY"), std::nullopt);
  restart(); // two resyncs before one poll
  engine().tick(1'100);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(50));
  EXPECT_EQ(events(), before);
  EXPECT_EQ(sink().ambiguous().size(), 1U);
}

// A position older than the bucket's latest is ignored: the broker net stays, nothing is marked.
TEST_F(EnginePositionTest, OlderPositionIsIgnored) {
  set_net("NSE:INFY", 60);
  spy().inject(position(60, 2'000));
  engine().tick(1'100);
  spy().inject(position(10, 1'500));
  engine().tick(1'200);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(60));
  EXPECT_EQ(buckets(), "");
}

// The bucket's last platform fill time is recovered at a restart: a position older than it marks
// nothing, a newer one does.
TEST_F(EnginePositionTest, LastFillTimeRecoveredAtRestart) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  spy().inject(fill_of_1("F1-1", 100)); // provider_ns 1000: FILLED
  engine().tick(1'200);
  fake().faults().resync_without_positions = true;
  reopen();
  spy().inject(position(0, 999));
  engine().tick(1'300);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(0));
  EXPECT_EQ(buckets(), "");
  spy().inject(position(70, 1'001));
  engine().tick(1'400);
  EXPECT_EQ(buckets(), kMarked);
}

// A final update before its last fill, with a mismatching position: the fill settles the bucket
// and marks it, with no further position report.
TEST_F(EnginePositionTest, LastFillAfterFinalUpdateMarksMismatch) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  update_1(OrderStatus::cancelled, 40);
  spy().inject(position(50, 1'600));
  engine().tick(1'200);
  EXPECT_EQ(buckets(), "");
  spy().inject(fill_of_1("F1-1", 40));
  engine().tick(1'300);
  EXPECT_EQ(buckets(), kMarked);
}

// With one order of the bucket FILLED and another resting, nothing is compared; once the resting
// one is final the mismatch marks the bucket.
TEST_F(EnginePositionTest, SeveralOrdersCompareOnceAllFinal) {
  EXPECT_EQ(submit(crossing()), std::nullopt);
  EXPECT_EQ(submit(buy_infy("k2")), std::nullopt); // rests at 1400
  engine().tick(1'100);
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).status, OrderStatus::filled);
  fake().set_account_position(bucket("NSE:INFY"), Quantity(150)); // due 1000 after the poll
  engine().tick(2'100);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(150));
  EXPECT_EQ(buckets(), "");
  fake().cancel({.action_id = 1, .broker_order_id = "F2"});
  engine().tick(3'100);
  EXPECT_EQ(EngineTestAccess::order(engine(), 2).status, OrderStatus::cancelled);
  EXPECT_EQ(buckets(), kMarked);
}

// The resync replay contract (BrokerAdapter::resync): a crash lost the last fill of an order
// recorded CANCELLED (the broker delivered the fill after the final update), and the restart
// forgot the update's filled quantity. The replay brings the fill and the update before the
// position, so the fill is counted and nothing is marked.
TEST_F(EnginePositionTest, ReplayAfterLostLastFillMarksNothing) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt); // rests at 1400
  engine().tick(1'100);
  fake().faults().fill_during_cancel = true; // one lot fills, then CANCELLED with it
  fake().cancel({.action_id = 1, .broker_order_id = "F1"});
  std::vector<tp::adapters::BrokerEvent> polled = fake().poll(2'100); // returned, so replayed
  const auto late = std::ranges::stable_partition(polled, [](const auto &event) {
    return !std::holds_alternative<tp::adapters::BrokerFill>(event); // the fill delivered last
  });
  ASSERT_EQ(late.size(), 1U);
  for (const tp::adapters::BrokerEvent &event : polled) {
    spy().inject(event);
  }
  crash(FaultPoint::before_fill_commit, [&] { engine().tick(2'100); });
  ASSERT_FALSE(HasFatalFailure());
  reopen();
  EXPECT_EQ(state(), "cancelled 0, platform 0, broker -, marked ''");
  engine().tick(2'200); // the replay
  EXPECT_EQ(state(), "cancelled 1, platform 1, broker 1, marked ''");
}

// An exit in an ambiguous bucket is sized only by a broker net reported after the bucket's last
// recorded fill: an older report (here the long 100 before the manual sell) counts as unknown,
// a newer one allows a close within it.
TEST_F(EnginePositionTest, AmbiguousExitUsesOnlyFreshBrokerNet) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  spy().inject(fill_of_1("F1-1", 100)); // provider_ns 1000: FILLED, platform long 100
  spy().inject(manual_sell_40(1'000));
  spy().inject(position(100, 999)); // taken before F1-1 and the manual sell
  engine().tick(1'200);
  EXPECT_EQ(buckets(), "NSE:INFY EXTERNAL_FILL 100");
  EXPECT_EQ(code(submit(close_sell("c1", 60, dec("1400")))), RejectCode::broker_position_unknown);
  spy().inject(position(60, 1'001));
  engine().tick(1'300);
  EXPECT_EQ(code(submit(close_sell("c2", 61, dec("1400")))),
            RejectCode::ambiguous_exceeds_broker_position);
  EXPECT_EQ(submit(close_sell("c3", 60, dec("1400"))), std::nullopt);
}

// A recorded external fill makes an older broker position stale, as a platform fill does, also
// after a restart: the long 100 reported between the platform fill and a later manual sell of 40
// no longer sizes a close, so a close of 60 cannot flip the account short.
TEST_F(EnginePositionTest, ExternalFillMakesOlderPositionStale) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100);
  spy().inject(fill_of_1("F1-1", 100)); // provider_ns 1000: FILLED, platform long 100
  spy().inject(position(100, 1'500));
  engine().tick(1'200);
  EXPECT_EQ(broker_net("NSE:INFY"), Quantity(100));
  spy().inject(manual_sell_40(2'000));
  engine().tick(1'300);
  EXPECT_EQ(buckets(), "NSE:INFY EXTERNAL_FILL 100");
  EXPECT_EQ(code(submit(close_sell("c1", 60, dec("1400")))), RejectCode::broker_position_unknown);
  fake().faults().resync_without_positions = true;
  reopen(); // the external fill's time is recovered
  spy().inject(position(100, 1'999));
  engine().tick(1'400);
  EXPECT_EQ(code(submit(close_sell("c2", 60, dec("1400")))), RejectCode::broker_position_unknown);
  spy().inject(position(60, 2'001));
  engine().tick(1'500);
  EXPECT_EQ(submit(close_sell("c3", 60, dec("1400"))), std::nullopt);
}

// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
