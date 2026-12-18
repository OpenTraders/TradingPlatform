#include "engine_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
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
using tp::adapters::Tick;
using tp::engine::test::buy_infy;
using tp::engine::test::code;
using tp::engine::test::dec;
using tp::engine::test::id;
using EngineSubmitTest = tp::engine::test::EngineTest;

// A sell without quantity (full-position exit) of purpose close.
SubmitCommand full_close(std::string_view instrument, Decimal price) {
  SubmitCommand close = buy_infy("close-1");
  close.params.instrument = id(instrument);
  close.params.side = Side::sell;
  close.params.purpose = Purpose::close;
  close.params.quantity = std::nullopt;
  close.params.price = price;
  return close;
}

// A market buy of qty NSE:TCS, key k1.
SubmitCommand market_buy_tcs(std::int64_t qty) {
  SubmitCommand buy = buy_infy("k1");
  buy.params.instrument = id("NSE:TCS");
  buy.params.type = OrderType::market;
  buy.params.quantity = Quantity(qty);
  buy.params.price = std::nullopt;
  return buy;
}

TEST_F(EngineSubmitTest, TickReportsTicksOnly) {
  fake().cancel({.action_id = 1, .broker_order_id = "F9"}); // its CancelResult is due at 1100
  engine().tick(10'099);
  EXPECT_TRUE(sink().ticks().empty());
  ASSERT_TRUE(clock().set(10'100).has_value());
  engine().tick(clock().now_ns()); // the walk's first tick, in InstrumentId order
  engine().tick(clock().now_ns()); // nothing new
  std::vector<std::string> ticks;
  for (const Tick &tick : sink().ticks()) {
    ticks.push_back(std::format("{} {} {}", tick.instrument.value(), tick.last_price.to_string(),
                                tick.provider_ns));
  }
  EXPECT_EQ(ticks, (std::vector<std::string>{"NFO:NIFTY26NOVFUT 24000 10100", "NSE:INFY 1500 10100",
                                             "NSE:TCS 3499.95 10100"}));
}

TEST_F(EngineSubmitTest, RejectedChecksWriteNothing) {
  std::vector<std::pair<SubmitCommand, RejectCode>> cases(6, {buy_infy("k1"), {}});
  cases[0] = {buy_infy("order 1"), RejectCode::invalid_argument};
  cases[1].second = RejectCode::invalid_argument;
  cases[1].first.params.instrument = id("NSE:ACME");
  cases[2].second = RejectCode::invalid_argument;
  cases[2].first.params.price = dec("1500.03"); // not a multiple of the 0.05 tick
  cases[3].second = RejectCode::no_platform_position;
  cases[3].first.params.purpose = Purpose::close;
  cases[4].second = RejectCode::cap_quantity;
  cases[4].first.params.quantity = Quantity(101);
  cases[5].second = RejectCode::no_reference_price; // a market order, no tick yet
  cases[5].first.params.type = OrderType::market;
  cases[5].first.params.price = std::nullopt;
  for (const auto &[command, expected] : cases) {
    EXPECT_EQ(code(submit(command)), expected) << command.request_key;
  }
  EXPECT_EQ(query("SELECT count(*) FROM orders") + query("SELECT count(*) FROM events"), "00");
  EXPECT_EQ(received(), 0U);
}

TEST_F(EngineSubmitTest, AlgoStoppedAfterKeyBeforeFields) {
  ASSERT_TRUE(engine().stop_algo());
  SubmitCommand off_tick = buy_infy("k1");
  off_tick.params.price = dec("1500.03");
  EXPECT_EQ(code(submit(buy_infy("k1"))), RejectCode::algo_stopped);
  EXPECT_EQ(code(submit(buy_infy("order 1"))), RejectCode::invalid_argument); // key format first
  EXPECT_EQ(code(submit(off_tick)), RejectCode::algo_stopped);                // before the fields
  EXPECT_EQ(query("SELECT count(*) FROM orders"), "0");
  EXPECT_EQ(received(), 0U);
}

TEST_F(EngineSubmitTest, AlgoStoppedAcceptsOperatorOrders) {
  ASSERT_TRUE(engine().stop_algo());
  SubmitCommand square_off = buy_infy("k1");
  square_off.scope = kOperatorScope; // e.g. the square-off's closes (IMPL-236)
  EXPECT_EQ(submit(square_off), std::nullopt);
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineSubmitTest, IntentCommittedBeforeAdapterCall) {
  EXPECT_EQ(submit(buy_infy("k1")), std::nullopt);
  EXPECT_EQ(spy().committed(), std::vector<bool>{true});
  EXPECT_EQ(query("SELECT status || ' ' || tag || ' ' || resolved_quantity FROM orders"),
            "pending_submit " + journal().tag(1) + " 100");
  EXPECT_EQ(query("SELECT kind || ' ' || detail || ' ' || at_ns FROM events"),
            "order_intent " + journal().tag(1) + " 100");
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineSubmitTest, DuplicateKeyIsKeyConflict) {
  SubmitCommand over = buy_infy("k1");
  over.params.quantity = Quantity(101);
  EXPECT_EQ(code(submit(over)), RejectCode::cap_quantity); // a refused key is not used up
  EXPECT_EQ(submit(buy_infy("k1")), std::nullopt);
  EXPECT_EQ(code(submit(over)), RejectCode::key_conflict); // taken now: before the cap check
  SubmitCommand other = buy_infy("k1");
  other.scope = "s2"; // keys are per strategy
  EXPECT_EQ(submit(other), std::nullopt);
  EXPECT_EQ(query("SELECT count(*) FROM orders") + query("SELECT count(*) FROM events"), "22");
  EXPECT_EQ(received(), 2U);
}

TEST_F(EngineSubmitTest, MarketCapUsesLastTick) {
  start({.max_quantity = Quantity(100), .max_value = dec("6999.9")});
  SubmitCommand buy = market_buy_tcs(2);
  EXPECT_EQ(code(submit(buy)), RejectCode::no_reference_price);
  ASSERT_TRUE(clock().set(10'100).has_value());
  engine().tick(clock().now_ns());      // the walk's first tick: TCS 3500 -> 3499.95
  EXPECT_EQ(submit(buy), std::nullopt); // 2 x 3499.95 = 6999.9, at the limit
  buy.request_key = "k2";
  buy.params.quantity = Quantity(3);
  EXPECT_EQ(code(submit(buy)), RejectCode::cap_value);
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineSubmitTest, OlderTickKeepsLastPrice) {
  start({.max_quantity = Quantity(100), .max_value = dec("7000")});
  EngineTestAccess::set_last_tick(engine(), id("NSE:TCS"), dec("3600"), 20'000);
  ASSERT_TRUE(clock().set(10'100).has_value());
  engine().tick(clock().now_ns()); // TCS 3499.95 from 10100: older, so 3600 stays
  EXPECT_EQ(code(submit(market_buy_tcs(2))), RejectCode::cap_value); // 2 x 3600 > 7000, not 3499.95
  EXPECT_EQ(sink().ticks().size(), 3U);                              // still reported
}

TEST_F(EngineSubmitTest, FullCloseResolvesQty) {
  set_net("NSE:INFY", 100);
  EXPECT_EQ(submit(full_close("NSE:INFY", dec("1500"))), std::nullopt);
  EXPECT_EQ(query("SELECT side || ' ' || coalesce(quantity, 'omitted') || ' ' || "
                  "resolved_quantity FROM orders WHERE id = 2"),
            "sell omitted 100");
  EXPECT_EQ(received(), 1U);
}

TEST_F(EngineSubmitTest, FullCloseNotLotMultipleRejected) {
  set_net("NFO:NIFTY26NOVFUT", 50); // e.g. after a lot-size change: lot is 75
  const Rejection expected{.code = RejectCode::invalid_argument,
                           .message = "resolved quantity 50 is not a multiple of lot size 75"};
  EXPECT_EQ(submit(full_close("NFO:NIFTY26NOVFUT", dec("24000"))), expected);
  start({.max_quantity = Quantity(40), .max_value = dec("10000000")});        // 50 is over it too
  EXPECT_EQ(submit(full_close("NFO:NIFTY26NOVFUT", dec("24000"))), expected); // lots before cap
  EXPECT_EQ(query("SELECT count(*) FROM orders"), "1"); // the filled order only
  EXPECT_EQ(received(), 0U);
}

TEST_F(EngineSubmitTest, PurposeFailureWinsOverCap) {
  set_net("NSE:INFY", 100);
  SubmitCommand close = full_close("NSE:INFY", dec("1500"));
  close.params.quantity = Quantity(200); // over the position and over the cap of 100
  EXPECT_EQ(code(submit(close)), RejectCode::purpose_would_flip);
  start({.max_quantity = Quantity(50), .max_value = dec("10000000")});
  EXPECT_EQ(code(submit(full_close("NSE:INFY", dec("1500")))), RejectCode::cap_quantity);
  EXPECT_EQ(received(), 0U);
}

TEST_F(EngineSubmitTest, RecoveryRecomputesNetsFromFills) {
  record_filled("NSE:INFY", Side::buy, 100, {60, 60}); // overfilled: 120
  record_filled("NSE:INFY", Side::sell, 20, {20});
  auto tx = journal().begin().value();
  ASSERT_EQ(journal().insert_fill({.broker = "fake",
                                   .engine_order_id = std::nullopt, // external: not the platform's
                                   .broker_order_id = "X1",
                                   .bucket = bucket("NSE:INFY"),
                                   .fill = {.broker_fill_id = "X1-1",
                                            .side = Side::sell,
                                            .quantity = Quantity(30),
                                            .price = dec("1500"),
                                            .provider_ns = 2}}),
            FillInsert::inserted);
  ASSERT_TRUE(std::move(tx).commit());
  start({.max_quantity = Quantity(200), .max_value = dec("10000000")});
  EXPECT_EQ(submit(full_close("NSE:INFY", dec("1500"))), std::nullopt);
  EXPECT_EQ(query("SELECT resolved_quantity FROM orders WHERE id = 3"), "100");
}

TEST_F(EngineSubmitTest, BrokerNetUnknownAfterRestart) {
  record_filled("NSE:INFY", Side::buy, 100, {100});
  auto tx = journal().begin().value();
  ASSERT_TRUE(journal().set_bucket_ambiguous(bucket("NSE:INFY"), "EXTERNAL_FILL", 5));
  ASSERT_TRUE(std::move(tx).commit());
  restart();
  SubmitCommand sell_50 = full_close("NSE:INFY", dec("1500"));
  sell_50.params.quantity = Quantity(50);
  EXPECT_EQ(code(submit(sell_50)), RejectCode::broker_position_unknown);
  EXPECT_EQ(code(submit(full_close("NSE:INFY", dec("1500")))), RejectCode::ambiguous_bucket);
}

} // namespace
