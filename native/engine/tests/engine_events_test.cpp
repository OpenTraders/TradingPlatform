#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"

#include <cstdint>
#include <format>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::dec;
using tp::engine::test::id;

class EngineEventsTest : public tp::engine::test::EngineTest {
protected:
  static constexpr const char *kConflicts =
      "SELECT count(*) FROM events WHERE kind IN ('order_update_conflict', 'fill_conflict')";
  // Order 1 filled (F1-1: 100) as F1, order 2 sent with its ack lost.
  void two_orders() {
    EXPECT_EQ(submit(crossing()), std::nullopt);
    fake().faults().lose_next_ack = true;
    EXPECT_EQ(submit(buy_infy("k2")), std::nullopt);
    engine().tick(1'100);
  }
  // Two conflicts (see two_orders): order 2's update partially_filled with filled, naming F1, and
  // F1-1 of quantity.
  void inject_conflicts(Quantity filled, std::int64_t quantity) {
    spy().inject(tp::adapters::OrderUpdate{.tag = journal().tag(2),
                                           .update = {.broker_order_id = "F1",
                                                      .status = OrderStatus::partially_filled,
                                                      .filled = filled},
                                           .terms = {}});
    spy().inject(fill_of_1("F1-1", quantity));
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each reply is checked first
// The manual's "How an UNKNOWN order gets resolved": the ack is lost, the order goes UNKNOWN at
// the dispatch deadline, and the broker's later fill carrying our tag and broker order id resolves
// it; its update then changes nothing.
TEST_F(EngineEventsTest, LostAckResolvedByLaterUpdate) {
  fake().faults().lose_next_ack = true;        // SubmitAccepted and WORKING never arrive
  EXPECT_EQ(submit(buy_infy()), std::nullopt); // rests at 1400

  engine().tick(1'000'100); // the dispatch deadline
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_TRUE(replies()[0].has_value());
  EXPECT_EQ(replies()[0]->status, OrderStatus::unknown);
  fake().set_price(id("NSE:INFY"), dec("1400")); // fills, due 1 µs later
  engine().tick(1'001'100);
  EXPECT_EQ(query("SELECT status || ' ' || broker_order_id FROM orders"), "filled F1");
  ASSERT_EQ(sink().orders().size(), 2U);
  EXPECT_EQ(sink().orders()[1].status, OrderStatus::filled);
  EXPECT_EQ(sink().orders()[1].filled, Quantity(100));
  EXPECT_EQ(sink().orders()[1].broker_order_id, "F1");
  EXPECT_EQ(replies().size(), 1U);                       // replied once, as UNKNOWN
  EXPECT_EQ(fake().fake_status()->received_submits, 1U); // never resent
}

TEST_F(EngineEventsTest, StaleUpdateAfterFilledIgnored) {
  fake().faults().stale_update_after_terminal = true; // WORKING again after FILLED
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100);
  EXPECT_EQ(query("SELECT status || ' ' || revision FROM orders"), "filled 2");
  EXPECT_EQ(kinds(), "order_intent order_working fill");
  ASSERT_EQ(sink().orders().size(), 2U);
  EXPECT_EQ(sink().orders()[1].status, OrderStatus::filled);
  restart(); // resync replays the FILLED update: nothing changes
  engine().tick(1'100);
  EXPECT_EQ(query("SELECT status || ' ' || revision FROM orders"), "filled 2");
  EXPECT_EQ(sink().orders().size(), 2U);
}
TEST_F(EngineEventsTest, UpdateWithoutTagMatchedByBrokerOrderId) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100); // WORKING, broker order id F1
  spy().untag();
  fake().set_price(id("NSE:INFY"), dec("1400"));
  engine().tick(2'100);
  EXPECT_EQ(query("SELECT status FROM orders"), "filled");
}
// An update with order 2's tag naming order 1's broker order id: a conflict, neither changes.
TEST_F(EngineEventsTest, UpdateNamingAnotherOrdersIdConflicts) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100); // WORKING, broker order id F1
  fake().faults().lose_next_ack = true;
  EXPECT_EQ(submit(buy_infy("k2")), std::nullopt);
  spy().inject(tp::adapters::OrderUpdate{
      .tag = journal().tag(2),
      .update = {.broker_order_id = "F1", .status = OrderStatus::working, .filled = {}},
      .terms = {}});
  engine().tick(1'200);
  EXPECT_EQ(query("SELECT group_concat(status || ifnull(broker_order_id, ''), ' ') FROM orders"),
            "workingF1 pending_submit");
  EXPECT_EQ(query("SELECT detail FROM events WHERE kind = 'order_update_conflict'"),
            journal().tag(2) + " working F1 0");
}
// A conflict is audited on first sight only (FU-3): the same conflicting update and fill again,
// and again after a restart, add no event and no error; another update or fill is audited.
TEST_F(EngineEventsTest, ConflictsAuditedOnFirstSightOnly) {
  two_orders();
  for (int round = 0; round < 2; ++round) {
    inject_conflicts(Quantity(30), 50);
    engine().tick(1'200 + round);
  }
  reopen();
  inject_conflicts(Quantity(30), 50);
  engine().tick(1'300);
  EXPECT_EQ(query(kConflicts), "2");
  EXPECT_EQ(sink().errors(), std::vector<std::string>{"fill_conflict F1-1"});
  inject_conflicts(Quantity(60), 60);
  engine().tick(1'400);
  EXPECT_EQ(query(kConflicts), "4");
  EXPECT_EQ(
      query("SELECT group_concat(detail, ', ') FROM (SELECT detail FROM events WHERE kind "
            "= 'order_update_conflict' ORDER BY id)"),
      std::format("{0} partially_filled F1 30, {0} partially_filled F1 60", journal().tag(2)));
  EXPECT_EQ(sink().errors().size(), 2U);
}
// Conflicts whose audit fails to commit are audited when delivered again, once, with one error.
TEST_F(EngineEventsTest, ConflictAuditFailureAuditedOnRedelivery) {
  two_orders();
  ASSERT_TRUE(fail("no_event", "BEFORE INSERT ON events"));
  inject_conflicts(Quantity(30), 50);
  engine().tick(1'200);
  EXPECT_EQ(query(kConflicts), "0");
  EXPECT_TRUE(sink().errors().empty());
  ASSERT_TRUE(db().exec("DROP TRIGGER no_event"));
  for (int round = 0; round < 2; ++round) {
    inject_conflicts(Quantity(30), 50);
    engine().tick(1'300 + round);
  }
  EXPECT_EQ(query(kConflicts), "2");
  EXPECT_EQ(sink().errors(), std::vector<std::string>{"fill_conflict F1-1"});
}
TEST_F(EngineEventsTest, DuplicateFillIgnored) {
  fake().faults().duplicate_next_events = 3; // SubmitAccepted, WORKING and the fill come twice
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100);
  EXPECT_EQ(query("SELECT count(*) || ' ' || sum(quantity) FROM fills"), "1 100");
  EXPECT_EQ(query("SELECT status || ' ' || revision FROM orders"), "filled 2");
  EXPECT_EQ(sink().fills().size(), 1U);
  EXPECT_EQ(sink().positions(), std::vector<std::int64_t>{100});
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(100));
}

// The fill comes before the broker's answer: it answers the submit with the broker order id it
// names, and the late answer then changes nothing.
TEST_F(EngineEventsTest, ReorderedFillBeforeAck) {
  fake().faults().deliver_fill_before_ack = true;
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100);
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_TRUE(replies()[0].has_value());
  EXPECT_EQ(replies()[0]->status, OrderStatus::filled);
  EXPECT_EQ(replies()[0]->filled, Quantity(100));
  EXPECT_EQ(replies()[0]->broker_order_id, "F1");
  EXPECT_EQ(kinds(), "order_intent fill");
  EXPECT_EQ(query("SELECT status || ' ' || broker_order_id FROM orders"), "filled F1");
  EXPECT_EQ(sink().positions(), std::vector<std::int64_t>{100});
}

// Every event is reported only after the change it reports is committed.
TEST_F(EngineEventsTest, EventsOnlyAfterCommit) {
  std::vector<std::string> seen;
  sink().observe([&](std::string_view kind) {
    seen.push_back(std::format("{} {} {}", kind, db().autocommit() ? "committed" : "open",
                               query("SELECT status || ' ' || (SELECT count(*) FROM fills) "
                                     "FROM orders")));
  });
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100);
  EXPECT_EQ(seen,
            (std::vector<std::string>{"order committed working 0", "order committed filled 1",
                                      "fill committed filled 1", "position committed filled 1"}));
}

// The fake fills 5 more than the order's 100: recorded as an overfill and counted, never dropped.
TEST_F(EngineEventsTest, OverfillRecordedAndApplied) {
  fake().faults().overfill_next = 5;
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100);
  EXPECT_EQ(query("SELECT group_concat(broker_fill_id || ' ' || quantity || ' ' || overfill, ', ') "
                  "FROM fills"),
            "F1-1 100 0, F1-2 5 1");
  EXPECT_EQ(kinds(), "order_intent order_working fill fill_overfill bucket_ambiguous");
  ASSERT_EQ(sink().fills().size(), 2U);
  EXPECT_EQ(sink().orders().back().filled, Quantity(105));
  EXPECT_EQ(sink().positions(), (std::vector<std::int64_t>{100, 105}));
  restart(); // recovered from the fills, overfill included
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(105));
}

// After a restart the fake replays its fills and updates: nothing is counted twice.
TEST_F(EngineEventsTest, ResyncReplayIsIdempotent) {
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100);
  const auto state = [&] {
    return query("SELECT revision || ' ' || (SELECT count(*) FROM fills) FROM orders") + " " +
           kinds();
  };
  const std::string before = state();
  EXPECT_EQ(before, "2 1 order_intent order_working fill");
  restart();
  engine().tick(1'100); // the replay: the fill F1-1, the FILLED update, the position
  EXPECT_EQ(state(), before);
  EXPECT_EQ(sink().fills().size(), 1U);
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(100));
}
// Fills of order 1 that do not count: recorded without the order (invalid) or not at all
// (conflict, or no id or quantity), and reported as errors; a replay of a recorded invalid fill is
// reported once. A recorded one marks its bucket ambiguous EXTERNAL_FILL.
TEST_F(EngineEventsTest, InvalidAndConflictingFillsReported) {
  EXPECT_EQ(submit(crossing()), std::nullopt);
  engine().tick(1'100); // F1-1: 100
  const auto inject = [&](std::string fill_id, Side side, std::int64_t quantity, Product product) {
    tp::adapters::BrokerFill fill = fill_of_1();
    fill.bucket.product = product;
    fill.fill.broker_fill_id = std::move(fill_id);
    fill.fill.side = side;
    fill.fill.quantity = Quantity(quantity);
    spy().inject(fill);
  };
  inject("F1-9", Side::sell, 10, Product::intraday); // the other side
  inject("F1-8", Side::buy, 10, Product::delivery);  // another bucket
  inject("F1-1", Side::buy, 50, Product::intraday);  // known with 100
  inject("F1-9", Side::sell, 10, Product::intraday); // again
  inject("", Side::buy, 10, Product::intraday);      // no id
  inject("F1-7", Side::buy, 0, Product::intraday);   // no quantity
  engine().tick(2'000);
  EXPECT_EQ(sink().errors(),
            (std::vector<std::string>{"fill_invalid F1-9", "fill_invalid F1-8",
                                      "fill_conflict F1-1", "fill_invalid ", "fill_invalid F1-7"}));
  EXPECT_EQ(query("SELECT group_concat(broker_fill_id || ' ' || ifnull(engine_order_id, '-') || "
                  "' ' || quantity, ', ') FROM fills"),
            "F1-1 1 100, F1-9 - 10, F1-8 - 10");
  EXPECT_EQ(kinds(), "order_intent order_working fill fill_invalid bucket_ambiguous fill_invalid "
                     "bucket_ambiguous fill_conflict fill_invalid fill_invalid");
  // The order, then the buckets marked: each as reported.
  EXPECT_EQ(query("SELECT (SELECT status || ' ' || revision FROM orders) || ' / ' || (SELECT "
                  "group_concat(instrument || ' ' || product || ' ' || reason, ', ') FROM buckets "
                  "WHERE ambiguous = 1)"),
            "filled 2 / NSE:INFY intraday EXTERNAL_FILL, NSE:INFY delivery EXTERNAL_FILL");
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(100));
}

// A fill tagged for order 2 naming order 1's broker order id is invalid: neither order changes.
TEST_F(EngineEventsTest, FillNamingAnotherOrdersIdInvalid) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100); // WORKING, broker order id F1
  fake().faults().lose_next_ack = true;
  EXPECT_EQ(submit(buy_infy("k2")), std::nullopt);
  tp::adapters::BrokerFill fill = fill_of_1(); // tagged for order 2
  fill.tag = journal().tag(2);
  spy().inject(fill);
  engine().tick(1'200);
  EXPECT_EQ(sink().errors(), std::vector<std::string>{"fill_invalid F1-1"});
  EXPECT_EQ(query("SELECT group_concat(status || ifnull(broker_order_id, ''), ' ') FROM orders"),
            "workingF1 pending_submit");
  EXPECT_EQ(query("SELECT ifnull(engine_order_id, '-') FROM fills"), "-"); // without the order
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(0));
}

// A failed fill commit changes nothing: no row, no change in memory, no event. The order still
// goes UNKNOWN at its deadline, and the fill delivered again applies once.
TEST_F(EngineEventsTest, FailedFillCommitChangesNothing) {
  fake().faults().lose_next_ack = true; // stays PENDING_SUBMIT
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  const Order before = EngineTestAccess::order(engine(), 1);
  ASSERT_TRUE(fail("no_update", "BEFORE UPDATE ON orders"));
  spy().inject(fill_of_1());
  engine().tick(1'100);
  EXPECT_EQ(query("SELECT count(*) FROM fills"), "0");
  EXPECT_EQ(EngineTestAccess::order(engine(), 1), before);
  EXPECT_EQ(EngineTestAccess::platform_net(engine(), bucket("NSE:INFY")), Quantity(0));
  EXPECT_TRUE(sink().orders().empty() && sink().fills().empty() && sink().positions().empty());
  EXPECT_TRUE(replies().empty());
  ASSERT_TRUE(db().exec("DROP TRIGGER no_update"));
  engine().tick(1'000'100); // the dispatch deadline
  ASSERT_EQ(replies().size(), 1U);
  ASSERT_TRUE(replies()[0].has_value());
  EXPECT_EQ(replies()[0]->status, OrderStatus::unknown);
  spy().inject(fill_of_1());
  spy().inject(fill_of_1());
  engine().tick(1'000'200);
  EXPECT_EQ(query("SELECT count(*) || ' ' || sum(quantity) FROM fills"), "1 40");
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).status, OrderStatus::partially_filled);
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(40));
  EXPECT_EQ(sink().fills().size(), 1U);
  EXPECT_EQ(sink().positions(), std::vector<std::int64_t>{40});
}

// The journal has a fill the order lacks: the fill's transaction rolls back and it is a conflict.
TEST_F(EngineEventsTest, JournalDisagreeingWithOrderIsConflict) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100); // WORKING, broker order id F1
  const Order before = EngineTestAccess::order(engine(), 1);
  auto tx = journal().begin().value();
  ASSERT_EQ(journal().insert_fill({.broker = "fake",
                                   .engine_order_id = 1,
                                   .broker_order_id = "F1",
                                   .bucket = bucket("NSE:INFY"),
                                   .fill = fill_of_1().fill,
                                   .overfill = false}),
            FillInsert::inserted);
  ASSERT_TRUE(std::move(tx).commit());
  spy().inject(fill_of_1());
  engine().tick(1'200);
  EXPECT_EQ(sink().errors(), std::vector<std::string>{"fill_conflict F1-1"});
  EXPECT_EQ(kinds(), "order_intent order_working fill_conflict");
  EXPECT_EQ(query("SELECT count(*) FROM fills"), "1");
  EXPECT_EQ(EngineTestAccess::order(engine(), 1), before);
  EXPECT_EQ(sink().orders().size(), 1U); // WORKING only
  EXPECT_TRUE(sink().fills().empty());
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
