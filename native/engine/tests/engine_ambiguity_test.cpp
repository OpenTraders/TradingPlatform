#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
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
#include <utility>
#include <vector>

namespace {

using namespace tp::domain;
using namespace tp::engine;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;

class EngineAmbiguityTest : public tp::engine::test::EngineTest {
protected:
  std::string fills() {
    return query("SELECT group_concat(broker_fill_id || ' ' || ifnull(engine_order_id, '-') || ' ' "
                 "|| quantity, ', ') FROM fills");
  }
  Quantity net(std::string_view instrument) {
    return EngineTestAccess::platform_net(engine(), bucket(instrument));
  }
  // Order 1 (crossing) filled 100 by F1-1 at 1100, and by F1-2 of overfill too unless it is 0.
  void filled_1(std::int64_t overfill = 0) {
    fake().faults().overfill_next = overfill;
    EXPECT_EQ(submit(crossing()), std::nullopt);
    engine().tick(1'100);
  }
  // Order 1 filled 100, then its overfill F1-2 of 5 crashes at point; then a restart.
  void crash_at_overfill(FaultPoint point) {
    filled_1();
    spy().inject(fill_of_1("F1-2", 5));
    crash(point, [&] { engine().tick(1'200); });
    reopen();
  }
  // fill_of_1 without our tag, naming broker_order_id (none if empty).
  tp::adapters::BrokerFill bare(std::string fill_id, std::int64_t quantity,
                                std::optional<std::string> broker_order_id = {}) {
    tp::adapters::BrokerFill fill = fill_of_1(std::move(fill_id), quantity);
    fill.tag.reset();
    fill.broker_order_id = std::move(broker_order_id);
    return fill;
  }
  // An external buy 7 in NSE:TCS (X1-1, at 1100) crashes at point; then a restart.
  void crash_at_external(FaultPoint point) {
    fake().external_fill(bucket("NSE:TCS"), Side::buy, Quantity(7), dec("1500"));
    crash(point, [&] { engine().tick(1'100); });
    reopen();
  }
};

// NOLINTBEGIN(bugprone-unchecked-optional-access): each reply is checked first
// A fill outside the platform is recorded without an order and marks its bucket EXTERNAL_FILL:
// first in NSE:TCS, with no platform order there, then in NSE:INFY, where order 1 rests. The
// platform positions and the order do not change.
TEST_F(EngineAmbiguityTest, ExternalFillMarksAmbiguous) {
  fake().external_fill(bucket("NSE:TCS"), Side::buy, Quantity(7), dec("1500")); // X1-1, at 1100
  engine().tick(1'100);
  EXPECT_EQ(events(),
            "fill_external - X1-1 buy 7 NSE:TCS intraday, bucket_ambiguous NSE:TCS intraday "
            "EXTERNAL_FILL");
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:TCS EXTERNAL_FILL"});
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:TCS")));
  EXPECT_FALSE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  EXPECT_EQ(submit(buy_infy()), std::nullopt);                                    // rests at 1400
  fake().external_fill(bucket("NSE:INFY"), Side::sell, Quantity(3), dec("1500")); // X2-1
  engine().tick(3'000);
  EXPECT_EQ(fills(), "X1-1 - 7, X2-1 - 3");
  EXPECT_EQ(buckets(), "NSE:TCS EXTERNAL_FILL 100, NSE:INFY EXTERNAL_FILL 100");
  EXPECT_EQ(sink().ambiguous(),
            (std::vector<std::string>{"NSE:TCS EXTERNAL_FILL", "NSE:INFY EXTERNAL_FILL"}));
  EXPECT_EQ(query("SELECT status || ' ' || revision FROM orders"), "working 1");
  EXPECT_EQ(net("NSE:TCS"), Quantity(0));
  EXPECT_EQ(net("NSE:INFY"), Quantity(0));
  EXPECT_TRUE(sink().errors().empty() && sink().fills().empty() && sink().positions().empty());
}

// An overfill is counted and marks its bucket OVERFILL in the same transaction. A further
// overfill (F1-3) is counted too but does not mark it again.
TEST_F(EngineAmbiguityTest, OverfillMarksAmbiguous) {
  filled_1(5);
  EXPECT_EQ(kinds(), "order_intent order_working fill fill_overfill bucket_ambiguous");
  EXPECT_EQ(buckets(), "NSE:INFY OVERFILL 100");
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:INFY OVERFILL"});
  spy().inject(fill_of_1("F1-3", 5));
  engine().tick(1'200);
  EXPECT_EQ(net("NSE:INFY"), Quantity(110));
  EXPECT_EQ(kinds(),
            "order_intent order_working fill fill_overfill bucket_ambiguous fill_overfill");
  EXPECT_EQ(sink().ambiguous().size(), 1U);
}

// Fills delivered again, and the fake's replay after a restart (resync), mark nothing again.
TEST_F(EngineAmbiguityTest, MarkedOnceUnderRedeliveryAndResync) {
  fake().external_fill(bucket("NSE:TCS"), Side::sell, Quantity(3), dec("1500")); // X1-1
  filled_1(5);
  const auto state = [&] { return buckets() + " / " + fills() + " / " + kinds(); };
  const std::string before = state();
  tp::adapters::BrokerFill external = bare("X1-1", 3, "X1");
  external.bucket = bucket("NSE:TCS");
  external.fill.side = Side::sell;
  spy().inject(external);
  spy().inject(fill_of_1("F1-2", 5));
  engine().tick(1'200);
  EXPECT_EQ(state(), before);
  restart();
  engine().tick(1'100); // the replay: orders, fills, positions
  EXPECT_EQ(state(), before);
  EXPECT_EQ(sink().ambiguous().size(), 2U);
  EXPECT_TRUE(sink().errors().empty());
}

// The mark is durable: after a crash and restart the bucket is still ambiguous, so a full close
// is rejected AMBIGUOUS_BUCKET; the replay marks nothing again.
TEST_F(EngineAmbiguityTest, SurvivesRestart) {
  filled_1(5);
  reopen();
  engine().tick(1'100);
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  EXPECT_EQ(net("NSE:INFY"), Quantity(105));
  EXPECT_EQ(code(submit(close_sell("close-1", std::nullopt))), RejectCode::ambiguous_bucket);
  EXPECT_EQ(sink().ambiguous().size(), 1U);
}

// A crash before the overfill's commit leaves no mark; the fill delivered again (twice) marks the
// bucket once.
TEST_F(EngineAmbiguityTest, CrashBeforeOverfillCommitMarksOnceOnRedelivery) {
  crash_at_overfill(FaultPoint::before_fill_commit);
  EXPECT_EQ(buckets(), "");
  EXPECT_FALSE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  spy().inject(fill_of_1("F1-2", 5));
  spy().inject(fill_of_1("F1-2", 5));
  engine().tick(1'300);
  EXPECT_EQ(buckets(), "NSE:INFY OVERFILL 100");
  EXPECT_EQ(net("NSE:INFY"), Quantity(105));
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:INFY OVERFILL"});
}

// A crash after the overfill's commit keeps the fill and the mark; the restart recovers the mark
// without on_ambiguous, and the fill delivered again marks nothing.
TEST_F(EngineAmbiguityTest, CrashAfterOverfillCommitKeepsMarkSilently) {
  crash_at_overfill(FaultPoint::after_fill_commit);
  EXPECT_EQ(buckets(), "NSE:INFY OVERFILL 100");
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  EXPECT_EQ(net("NSE:INFY"), Quantity(105));
  spy().inject(fill_of_1("F1-2", 5));
  engine().tick(1'300);
  EXPECT_EQ(buckets(), "NSE:INFY OVERFILL 100");
  EXPECT_TRUE(sink().ambiguous().empty());
}

// A bucket the journal has marked but memory has not (written behind the engine's back) is
// adopted in memory on the next mark, without on_ambiguous and keeping the journal's reason.
TEST_F(EngineAmbiguityTest, JournalMarkAdoptedSilently) {
  auto tx = journal().begin();
  ASSERT_TRUE(tx.has_value());
  ASSERT_EQ(journal().set_bucket_ambiguous(bucket("NSE:INFY"), "EXTERNAL_FILL", 50), true);
  ASSERT_TRUE(std::move(*tx).commit());
  filled_1(5);
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  EXPECT_EQ(buckets(), "NSE:INFY EXTERNAL_FILL 50");
  EXPECT_EQ(kinds(), "order_intent order_working fill fill_overfill");
  EXPECT_TRUE(sink().ambiguous().empty());
}

// The manual's example: platform long 100, then a manual sell 40 in Kite. The platform position
// stays 100, and a full close is rejected AMBIGUOUS_BUCKET.
TEST_F(EngineAmbiguityTest, ExternalFillBlocksFullClose) {
  set_net("NSE:INFY", 100);
  fake().external_fill(bucket("NSE:INFY"), Side::sell, Quantity(40), dec("1500"));
  engine().tick(1'100);
  EXPECT_EQ(net("NSE:INFY"), Quantity(100));
  EXPECT_EQ(code(submit(close_sell("close-1", std::nullopt))), RejectCode::ambiguous_bucket);
}

// A fill first seen without our order identity marks the bucket EXTERNAL_FILL; delivered again
// with order 1's tag, the stored fill is attached to the order and counted, and the mark stays.
TEST_F(EngineAmbiguityTest, AttachmentKeepsExternalMark) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  engine().tick(1'100); // WORKING, broker order id F1
  spy().inject(bare("F1-1", 40));
  engine().tick(1'200);
  EXPECT_EQ(fills(), "F1-1 - 40");
  EXPECT_EQ(net("NSE:INFY"), Quantity(0));
  spy().inject(fill_of_1("F1-1", 40));
  engine().tick(1'300);
  EXPECT_EQ(query("SELECT group_concat(broker_fill_id || ' ' || engine_order_id || ' ' || "
                  "broker_order_id, ', ') FROM fills"),
            "F1-1 1 F1");
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(40));
  EXPECT_EQ(net("NSE:INFY"), Quantity(40));
  EXPECT_EQ(kinds(), "order_intent order_working fill_external bucket_ambiguous fill");
  EXPECT_EQ(buckets(), "NSE:INFY EXTERNAL_FILL 100");
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:INFY EXTERNAL_FILL"});
  EXPECT_TRUE(sink().errors().empty());
}

// A fill of another account, external or tagged for order 1, is only audited: not recorded, no
// mark and no sink event.
TEST_F(EngineAmbiguityTest, ForeignAccountFillOnlyAudited) {
  EXPECT_EQ(submit(buy_infy()), std::nullopt);
  BucketKey foreign = bucket("NSE:INFY");
  foreign.account = "ZZ9999";
  fake().external_fill(foreign, Side::buy, Quantity(7), dec("1500")); // X1-1, at 1100
  tp::adapters::BrokerFill tagged = fill_of_1("F1-1", 40);
  tagged.bucket = foreign;
  spy().inject(tagged);
  engine().tick(1'100);
  EXPECT_EQ(query("SELECT group_concat(detail, ', ') FROM events WHERE kind = "
                  "'fill_foreign_account'"),
            "ZZ9999 X1-1 buy 7 NSE:INFY intraday, ZZ9999 F1-1 buy 40 NSE:INFY intraday");
  EXPECT_EQ(buckets(), "");
  EXPECT_EQ(fills(), "");
  EXPECT_EQ(EngineTestAccess::order(engine(), 1).filled, Quantity(0));
  EXPECT_TRUE(sink().ambiguous().empty() && sink().errors().empty() && sink().fills().empty());
}

// An external fill without an id or with quantity 0 is only audited: no mark, no error.
TEST_F(EngineAmbiguityTest, UnstorableExternalFillOnlyAudited) {
  tp::adapters::BrokerFill fill = bare("", 5, "X9");
  spy().inject(fill);
  fill.fill.broker_fill_id = "X9-1";
  fill.fill.quantity = Quantity(0);
  spy().inject(fill);
  engine().tick(1'100);
  EXPECT_EQ(kinds(), "fill_external fill_external");
  EXPECT_EQ(buckets() + fills(), "");
  EXPECT_TRUE(sink().ambiguous().empty() && sink().errors().empty());
}

// A fill without our identity that conflicts with order 1's recorded F1-1 is a fill_conflict and
// an error, and marks nothing.
TEST_F(EngineAmbiguityTest, ConflictingExternalFillReportedNotMarked) {
  filled_1(); // F1-1: 100
  spy().inject(bare("F1-1", 50));
  engine().tick(1'200);
  EXPECT_EQ(kinds(), "order_intent order_working fill fill_conflict");
  EXPECT_EQ(sink().errors(), std::vector<std::string>{"fill_conflict F1-1"});
  EXPECT_EQ(buckets(), "");
  EXPECT_TRUE(sink().ambiguous().empty());
}

// After a restart, a bucket with only an external fill is ambiguous with platform position 0.
TEST_F(EngineAmbiguityTest, ExternalOnlyBucketNetZeroAfterRestart) {
  fake().external_fill(bucket("NSE:TCS"), Side::buy, Quantity(7), dec("1500"));
  engine().tick(1'100);
  restart();
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:TCS")));
  EXPECT_EQ(net("NSE:TCS"), Quantity(0));
}

// A failed external fill transaction (an injected store fault on the mark) changes nothing: no
// fill, no mark in the journal or memory, no on_ambiguous. Delivered again, it marks once.
TEST_F(EngineAmbiguityTest, FailedExternalFillCommitChangesNothing) {
  ASSERT_TRUE(fail("no_mark", "BEFORE INSERT ON buckets"));
  const tp::adapters::BrokerFill external = bare("X1-1", 3, "X1");
  spy().inject(external);
  engine().tick(1'100);
  EXPECT_EQ(buckets() + fills() + kinds(), "");
  EXPECT_FALSE(EngineTestAccess::ambiguous(engine(), bucket("NSE:INFY")));
  EXPECT_TRUE(sink().ambiguous().empty() && sink().errors().empty());
  ASSERT_TRUE(db().exec("DROP TRIGGER no_mark"));
  spy().inject(external);
  engine().tick(1'200);
  EXPECT_EQ(fills(), "X1-1 - 3");
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:INFY EXTERNAL_FILL"});
}

// A crash before an external fill's commit keeps nothing; the resync replay records and marks it
// once.
TEST_F(EngineAmbiguityTest, CrashBeforeExternalFillCommitMarksOnReplay) {
  crash_at_external(FaultPoint::before_fill_commit);
  EXPECT_EQ(buckets() + fills(), "");
  engine().tick(1'200); // the replay
  EXPECT_EQ(fills(), "X1-1 - 7");
  EXPECT_EQ(sink().ambiguous(), std::vector<std::string>{"NSE:TCS EXTERNAL_FILL"});
}

// A crash after an external fill's commit keeps the fill and the mark, recovered without
// on_ambiguous; the resync replay adds nothing.
TEST_F(EngineAmbiguityTest, CrashAfterExternalFillCommitKeepsMarkSilently) {
  crash_at_external(FaultPoint::after_fill_commit);
  EXPECT_TRUE(EngineTestAccess::ambiguous(engine(), bucket("NSE:TCS")));
  engine().tick(1'200); // the replay
  EXPECT_EQ(fills(), "X1-1 - 7");
  EXPECT_EQ(buckets(), "NSE:TCS EXTERNAL_FILL 100");
  EXPECT_TRUE(sink().ambiguous().empty());
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
