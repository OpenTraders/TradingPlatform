#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/adapters/fake/fake_broker.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace {

using namespace tp::adapters;
using tp::adapters::fake::FakeBroker;
using tp::domain::Decimal;
using tp::domain::InstrumentId;
using tp::domain::OrderStatus;
using tp::domain::OrderType;
using tp::domain::Quantity;

constexpr std::int64_t kLatency = 1'000;

InstrumentId id(std::string_view text) {
  return InstrumentId::parse(text).value(); // NOLINT(bugprone-unchecked-optional-access)
}

SubmitRequest request(std::uint64_t engine_id, std::string_view instrument, OrderType type,
                      std::int64_t quantity, std::optional<Decimal> price = std::nullopt,
                      tp::domain::Side side = tp::domain::Side::buy) {
  return {.engine_order_id = engine_id,
          .tag = "tpabc123" + std::to_string(engine_id),
          .params = {.instrument = id(instrument),
                     .product = tp::domain::Product::intraday,
                     .side = side,
                     .type = type,
                     .purpose = tp::domain::Purpose::order,
                     .quantity = Quantity(quantity),
                     .price = price,
                     .trigger = std::nullopt},
          .resolved = {.side = side, .quantity = Quantity(quantity)}};
}

struct Fixture : ::testing::Test {
  ManualClock clock{100};
  FakeBroker broker{clock, "AB1234", {.ack_latency_ns = kLatency, .fill_chunk_lots = 1'000}};
  const Decimal p1500 = Decimal::from_scaled(15'000'000);
};

FakeBroker with_chunks(Clock &clock, std::int64_t lots) {
  return {clock, "AB1234", {.ack_latency_ns = kLatency, .fill_chunk_lots = lots}};
}

// Each a NIFTY MARKET buy at fake price 1500, F1 first.
void buy_nifty(FakeBroker &to, const std::vector<std::int64_t> &quantities) {
  to.set_price(id("NFO:NIFTY26NOVFUT"), Decimal::from_scaled(15'000'000));
  for (std::uint64_t i = 0; i < quantities.size(); ++i) {
    to.submit(request(i + 1, "NFO:NIFTY26NOVFUT", OrderType::market, quantities[i]));
  }
}

TEST_F(Fixture, AnswersAfterAckLatency) {
  EXPECT_EQ(broker.next_deadline(), std::nullopt);
  broker.submit(request(1, "NSE:INFY", OrderType::limit, 10, p1500));
  EXPECT_EQ(broker.next_deadline(), 100 + kLatency);
  EXPECT_TRUE(broker.poll(100 + kLatency - 1).empty());
  const auto events = broker.poll(100 + kLatency);
  ASSERT_EQ(events.size(), 2U);
  const auto &accepted = std::get<SubmitAccepted>(events[0]);
  EXPECT_EQ(std::tie(accepted.engine_order_id, accepted.broker_order_id), std::tuple(1U, "F1"));
  const auto &open = std::get<OrderUpdate>(events[1]);
  EXPECT_EQ(open.tag, "tpabc1231");
  EXPECT_EQ(open.update.broker_order_id, "F1");
  EXPECT_EQ(open.update.status, OrderStatus::working); // a limit order stays open
  EXPECT_EQ(open.terms.quantity, Quantity(10));
  EXPECT_EQ(open.terms.price, p1500);
  EXPECT_EQ(open.terms.trigger, std::nullopt);
  EXPECT_EQ(open.provider_ns, 100 + kLatency);
  EXPECT_EQ(broker.next_deadline(), std::nullopt);
  EXPECT_TRUE(broker.poll(1'000'000).empty());
}

TEST_F(Fixture, RejectsDefinitively) {
  broker.submit(request(1, "NSE:WIPRO", OrderType::limit, 10, p1500));
  broker.submit(request(2, "NSE:INFY", OrderType::limit, 10, Decimal::from_scaled(15'000'100)));
  broker.submit(request(3, "NFO:NIFTY26NOVFUT", OrderType::limit, 50, p1500));
  broker.submit(request(4, "NFO:NIFTY26NOVFUT", OrderType::limit, -75, p1500));
  auto stop = request(5, "NSE:INFY", OrderType::sl, 10, p1500);
  stop.params.trigger = Decimal::from_scaled(14'000'100);
  broker.submit(stop);
  broker.submit(request(6, "NSE:TCS", OrderType::market, 10));
  const auto events = broker.poll(100 + kLatency);
  ASSERT_EQ(events.size(), 12U);
  const std::string bad = "invalid order terms";
  const std::vector<std::string> reasons = {"unknown instrument", bad, bad, bad, bad,
                                            "no fake price"};
  for (std::uint64_t i = 0; i < reasons.size(); ++i) {
    EXPECT_EQ(std::get<SubmitRejected>(events[2 * i]).reason, reasons[i]);
    EXPECT_EQ(std::get<SubmitRejected>(events[2 * i]).engine_order_id, i + 1);
    const auto &order = std::get<OrderUpdate>(events[(2 * i) + 1]);
    const std::string n = std::to_string(i + 1);
    EXPECT_EQ(std::tie(order.update.status, order.update.broker_order_id, order.tag),
              std::tuple(OrderStatus::rejected, "F" + n, "tpabc123" + n));
  }
}

TEST_F(Fixture, MarketOrderFillsAtFakePrice) {
  broker.set_price(id("NFO:NIFTY26NOVFUT"), p1500);
  auto sell = request(7, "NFO:NIFTY26NOVFUT", OrderType::market, 150);
  sell.resolved.side = tp::domain::Side::sell;
  broker.submit(sell);
  broker.set_price(id("NFO:NIFTY26NOVFUT"), Decimal::from_scaled(16'000'000)); // after receive
  const auto events = broker.poll(100 + kLatency);
  ASSERT_EQ(events.size(), 5U); // and the account position after them
  EXPECT_TRUE(std::holds_alternative<SubmitAccepted>(events[0]));
  EXPECT_EQ(std::get<OrderUpdate>(events[1]).update.status, OrderStatus::working);
  const auto &fill = std::get<BrokerFill>(events[2]);
  EXPECT_EQ(std::tie(fill.broker_order_id, fill.tag), std::tuple("F1", "tpabc1237"));
  EXPECT_EQ(fill.bucket, (tp::domain::BucketKey{.account = "AB1234",
                                                .instrument = id("NFO:NIFTY26NOVFUT"),
                                                .product = tp::domain::Product::intraday}));
  EXPECT_EQ(std::tie(fill.fill.broker_fill_id, fill.fill.side, fill.fill.quantity),
            std::tuple("F1-1", tp::domain::Side::sell, Quantity(150)));
  EXPECT_EQ(std::tie(fill.fill.price, fill.fill.provider_ns),
            std::tuple(p1500, 100 + kLatency)); // the price at receive
  const auto &filled = std::get<OrderUpdate>(events[3]);
  EXPECT_EQ(std::tie(filled.update.broker_order_id, filled.update.status, filled.update.filled),
            std::tuple("F1", OrderStatus::filled, Quantity(150)));
  EXPECT_EQ(std::tie(filled.tag, filled.terms.quantity, filled.provider_ns),
            std::tuple("tpabc1237", Quantity(150), 100 + kLatency));
}

TEST_F(Fixture, CountsEveryRequest) {
  broker.submit(request(1, "NSE:INFY", OrderType::limit, 10, p1500));
  broker.submit(request(1, "NSE:WIPRO", OrderType::limit, 10, p1500));
  broker.modify({.action_id = 1, .broker_order_id = "F1", .terms = {}});
  broker.cancel({.action_id = 2, .broker_order_id = "F1"});
  broker.cancel({.action_id = 3, .broker_order_id = "F9"});
  const FakeStatus status = broker.fake_status().value_or(FakeStatus{});
  EXPECT_EQ(status.received_submits, 2U);
  EXPECT_EQ(status.received_modifies, 1U);
  EXPECT_EQ(status.received_cancels, 2U);
  EXPECT_EQ(broker.received_by_tag("tpabc1231"), 2U);
  EXPECT_EQ(broker.received_by_tag("tpabc1232"), 0U);
  EXPECT_EQ(broker.broker(), "fake");
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access): a known instrument
  EXPECT_EQ(broker.instrument_spec(id("NFO:NIFTY26NOVFUT")).value().lot_size, Quantity(75));
  EXPECT_EQ(broker.instrument_spec(id("NSE:WIPRO")), std::nullopt);
}

TEST_F(Fixture, ResyncReplaysLatestUpdatesAndFills) {
  broker.set_price(id("NSE:INFY"), p1500);
  broker.submit(request(1, "NSE:INFY", OrderType::market, 10));
  broker.submit(request(2, "NSE:WIPRO", OrderType::limit, 10, p1500));
  ASSERT_TRUE(clock.advance(kLatency));
  ASSERT_EQ(broker.poll(clock.now_ns()).size(), 7U);
  ASSERT_TRUE(clock.advance(5));
  const Decimal below = Decimal::from_scaled(14'000'000);             // not crossed: stays WORKING
  broker.submit(request(3, "NSE:INFY", OrderType::limit, 10, below)); // in flight
  const std::int64_t f3_due = clock.now_ns() + kLatency;
  broker.resync();
  EXPECT_EQ(broker.next_deadline(), clock.now_ns()); // due at once
  const auto replay = broker.poll(clock.now_ns());
  ASSERT_EQ(replay.size(), 4U); // F1's fill, F1 FILLED, F2 REJECTED, the INFY position
  const auto &fill = std::get<BrokerFill>(replay[0]);
  EXPECT_EQ(std::tie(fill.fill.broker_fill_id, fill.tag, fill.fill.provider_ns),
            std::tuple("F1-1", "tpabc1231", 100 + kLatency));
  const auto &f1 = std::get<OrderUpdate>(replay[1]);
  EXPECT_EQ(std::tie(f1.update.broker_order_id, f1.update.status, f1.provider_ns),
            std::tuple("F1", OrderStatus::filled, 100 + kLatency));
  const auto &f2 = std::get<OrderUpdate>(replay[2]);
  EXPECT_EQ(std::tie(f2.update.broker_order_id, f2.update.status),
            std::tuple("F2", OrderStatus::rejected));
  const auto later = broker.poll(f3_due); // the in-flight answer, once
  ASSERT_EQ(later.size(), 2U);
  EXPECT_EQ(std::get<OrderUpdate>(later[1]).update.broker_order_id, "F3");
  EXPECT_TRUE(broker.poll(std::numeric_limits<std::int64_t>::max()).empty());
  broker.resync();
  const auto again = broker.poll(std::numeric_limits<std::int64_t>::max()); // the fake's time
  ASSERT_EQ(again.size(), 5U); // F1 fill + update, F2, F3 WORKING, position: not re-recorded
  EXPECT_EQ(std::get<OrderUpdate>(again[3]).provider_ns, f3_due);
}

TEST_F(Fixture, ResyncKeepsAnswersAlreadyDueFirst) {
  broker.set_price(id("NSE:INFY"), p1500);
  broker.submit(request(1, "NSE:INFY", OrderType::market, 10));
  ASSERT_TRUE(clock.advance(kLatency + 5)); // due, not yet polled: not in the book
  broker.resync();
  const auto events = broker.poll(clock.now_ns());
  ASSERT_EQ(events.size(), 5U); // the answers and position once, nothing replayed
  EXPECT_TRUE(std::holds_alternative<SubmitAccepted>(events[0]));
  EXPECT_EQ(std::get<OrderUpdate>(events[3]).update.status, OrderStatus::filled);
}

// What a determinism check compares (the event structs have no operator==).
std::string text(const BrokerEvent &event) {
  std::string out = std::to_string(event.index());
  if (const auto *accepted = std::get_if<SubmitAccepted>(&event)) {
    out += accepted->broker_order_id;
  } else if (const auto *rejected = std::get_if<SubmitRejected>(&event)) {
    out += rejected->reason;
  } else if (const auto *update = std::get_if<OrderUpdate>(&event)) {
    out += update->update.broker_order_id + std::string(to_string(update->update.status)) +
           std::to_string(update->update.filled.units()) + std::to_string(update->provider_ns);
  } else if (const auto *fill = std::get_if<BrokerFill>(&event)) {
    out += fill->fill.broker_fill_id + std::string(to_string(fill->fill.side)) +
           std::to_string(fill->fill.quantity.units()) + fill->fill.price.to_string() +
           std::to_string(fill->fill.provider_ns) + fill->bucket.account +
           std::string(fill->bucket.instrument.value()) +
           std::string(to_string(fill->bucket.product));
  }
  return out;
}

std::vector<std::string> run() {
  ManualClock clock(5);
  FakeBroker broker(clock, "AB1234", {.ack_latency_ns = kLatency, .fill_chunk_lots = -1}); // 0
  broker.set_price(id("NSE:TCS"), Decimal::from_scaled(40'000'000));
  std::vector<std::string> all;
  for (std::uint64_t i = 1; i <= 6; ++i) {
    broker.submit(request(i, i % 2 == 0 ? "NSE:TCS" : "NSE:INFY", OrderType::market, 5));
    EXPECT_TRUE(clock.advance(kLatency / 3));
    for (const auto &event : broker.poll(clock.now_ns())) {
      all.push_back(text(event));
    }
  }
  broker.modify({.action_id = 1, .broker_order_id = "F1", .terms = {}}); // filled: rejected
  broker.cancel({.action_id = 2, .broker_order_id = "F6"});
  broker.resync();
  for (const auto &event : broker.poll(clock.now_ns() + kLatency)) {
    all.push_back(text(event));
  }
  return all;
}

TEST(FakeBroker, IsDeterministic) {
  const auto first = run();
  // F1-F3 answered (8, a position), 4 replayed and a position, F4-F6 (10, 2 positions), 2 results
  EXPECT_EQ(first.size(), 28U);
  EXPECT_EQ(first, run());
}

std::string brief(const BrokerEvent &event) {
  if (const auto *update = std::get_if<OrderUpdate>(&event)) {
    return update->update.broker_order_id + " " + std::string(to_string(update->update.status)) +
           " " + std::to_string(update->update.filled.units()) + " @" +
           std::to_string(update->provider_ns);
  }
  if (const auto *fill = std::get_if<BrokerFill>(&event)) {
    return fill->fill.broker_fill_id + " " + std::string(to_string(fill->fill.side)) + " " +
           std::to_string(fill->fill.quantity.units()) + " x" + fill->fill.price.to_string() +
           " @" + std::to_string(fill->fill.provider_ns);
  }
  if (const auto *result = std::get_if<CancelResult>(&event)) {
    return "cancel " + (result->accepted ? "ok" : result->reason);
  }
  if (const auto *result = std::get_if<ModifyResult>(&event)) {
    return "modify " + (result->accepted ? "ok" : result->reason);
  }
  return std::holds_alternative<SubmitAccepted>(event) ? "accepted" : "other";
}

std::vector<std::string> briefs(const std::vector<BrokerEvent> &events) {
  const auto order_events = [](const BrokerEvent &event) { // positions: the FakeAccount tests
    return !std::holds_alternative<AccountPosition>(event);
  };
  return events | std::views::filter(order_events) | std::views::transform(brief) |
         std::ranges::to<std::vector<std::string>>();
}

SubmitRequest limit(std::uint64_t engine_id, tp::domain::Side side, std::int64_t quantity,
                    Decimal price, std::string_view instrument = "NSE:INFY") {
  return request(engine_id, instrument, OrderType::limit, quantity, price, side);
}

constexpr auto kBuy = tp::domain::Side::buy;
constexpr auto kSell = tp::domain::Side::sell;
const Decimal p1501 = Decimal::from_scaled(15'010'000);
const Decimal p1502 = Decimal::from_scaled(15'020'000);

TEST_F(Fixture, LimitFillsAtItsPriceWhenCrossedAtReceive) {
  broker.set_price(id("NSE:INFY"), p1501);
  broker.submit(limit(1, kBuy, 10, p1500));  // not crossed
  broker.submit(limit(2, kSell, 10, p1500)); // crossed: fills at its limit, with the ack
  broker.submit(limit(3, kBuy, 10, p1501));  // exactly at the limit
  broker.submit(limit(4, kSell, 10, p1502)); // not crossed
  EXPECT_EQ(
      briefs(broker.poll(100 + kLatency)),
      (std::vector<std::string>{"accepted", "F1 working 0 @1100", "accepted", "F2 working 0 @1100",
                                "F2-1 sell 10 x1500 @1100", "F2 filled 10 @1100", "accepted",
                                "F3 working 0 @1100", "F3-1 buy 10 x1501 @1100",
                                "F3 filled 10 @1100", "accepted", "F4 working 0 @1100"}));
  ASSERT_TRUE(clock.advance(5 * kLatency));
  broker.set_price(id("NSE:INFY"), Decimal::from_scaled(15'015'000)); // F1 and F4 never crossed
  EXPECT_EQ(broker.next_deadline(), std::nullopt);
}

TEST_F(Fixture, SetPriceFillsTheLimitsItCrosses) {
  broker.set_price(id("NSE:INFY"), p1501);
  broker.submit(limit(1, kBuy, 10, p1500));
  broker.submit(limit(2, kSell, 10, p1502));
  broker.submit(limit(3, kBuy, 10, p1500, "NSE:TCS"));                 // no price yet
  broker.submit(limit(4, kBuy, 10, Decimal::from_scaled(15'000'100))); // off tick: rejected
  ASSERT_TRUE(clock.advance(400));
  broker.set_price(id("NSE:INFY"), p1500);           // reaches F1's limit before its ack
  EXPECT_EQ(broker.poll(100 + kLatency).size(), 8U); // acks, WORKING and F4's rejection only
  EXPECT_EQ(briefs(broker.poll(500 + kLatency)),
            (std::vector<std::string>{"F1-1 buy 10 x1500 @1500", "F1 filled 10 @1500"}));
  ASSERT_TRUE(clock.set(2'000));
  broker.set_price(id("NSE:INFY"), p1502); // F2 exactly at its limit; F1 is no longer resting
  broker.set_price(id("NSE:TCS"), Decimal::from_scaled(14'990'000));
  EXPECT_EQ(briefs(broker.poll(2'000 + kLatency)),
            (std::vector<std::string>{"F2-1 sell 10 x1502 @3000", "F2 filled 10 @3000",
                                      "F3-1 buy 10 x1500 @3000", "F3 filled 10 @3000"}));
  broker.set_price(id("NSE:INFY"), Decimal::from_scaled(14'000'000)); // crosses rejected F4
  EXPECT_EQ(broker.next_deadline(), std::nullopt);
}

TEST_F(Fixture, FillsInChunksOneAckLatencyApart) {
  FakeBroker chunked = with_chunks(clock, 2); // 150
  buy_nifty(chunked, {375});
  EXPECT_EQ(briefs(chunked.poll(100 + kLatency)),
            (std::vector<std::string>{"accepted", "F1 working 0 @1100", "F1-1 buy 150 x1500 @1100",
                                      "F1 partially_filled 150 @1100"}));
  EXPECT_EQ(chunked.next_deadline(), 100 + (2 * kLatency));
  EXPECT_EQ(briefs(chunked.poll(100 + (3 * kLatency))),
            (std::vector<std::string>{"F1-2 buy 150 x1500 @2100", "F1 partially_filled 300 @2100",
                                      "F1-3 buy 75 x1500 @3100", "F1 filled 375 @3100"}));
}

TEST_F(Fixture, ResyncReplaysPartialFills) {
  FakeBroker chunked = with_chunks(clock, 3);
  chunked.set_price(id("NSE:INFY"), p1501);
  chunked.submit(limit(1, kBuy, 7, p1500));
  chunked.set_price(id("NSE:INFY"), p1500); // crossed at once: due with the ack, after WORKING
  ASSERT_TRUE(clock.advance(kLatency));
  EXPECT_EQ(briefs(chunked.poll(clock.now_ns())),
            (std::vector<std::string>{"accepted", "F1 working 0 @1100", "F1-1 buy 3 x1500 @1100",
                                      "F1 partially_filled 3 @1100"}));
  chunked.resync();
  EXPECT_EQ(briefs(chunked.poll(clock.now_ns())),
            (std::vector<std::string>{"F1-1 buy 3 x1500 @1100", "F1 partially_filled 3 @1100"}));
  ASSERT_TRUE(clock.set(100 + (3 * kLatency)));
  EXPECT_EQ(briefs(chunked.poll(clock.now_ns())).size(), 4U); // 3 more, then the last 1
  chunked.resync();
  EXPECT_EQ(briefs(chunked.poll(clock.now_ns())),
            (std::vector<std::string>{"F1-1 buy 3 x1500 @1100", "F1-2 buy 3 x1500 @2100",
                                      "F1-3 buy 1 x1500 @3100", "F1 filled 7 @3100"}));
}

using Strings = std::vector<std::string>;

TEST_F(Fixture, CancelsAWorkingOrder) {
  broker.submit(limit(1, kBuy, 10, p1500));
  ASSERT_TRUE(clock.advance(5));
  broker.cancel({.action_id = 7, .broker_order_id = "F1"});
  const auto events = broker.poll(105 + kLatency);
  EXPECT_EQ(briefs(events),
            (Strings{"accepted", "F1 working 0 @1100", "cancel ok", "F1 cancelled 0 @1105"}));
  EXPECT_EQ(std::get<CancelResult>(events[2]).action_id, 7U);
  broker.set_price(id("NSE:INFY"), p1500); // a cancelled LIMIT never fills
  broker.cancel({.action_id = 8, .broker_order_id = "F1"});
  broker.modify({.action_id = 9, .broker_order_id = "F1", .terms = {.price = p1500}});
  EXPECT_EQ(briefs(broker.poll(105 + (2 * kLatency))), // decided at the poll's 1105
            (Strings{"cancel order is not open", "modify order is not open"}));
  broker.resync();
  EXPECT_EQ(briefs(broker.poll(105 + (2 * kLatency))), (Strings{"F1 cancelled 0 @1105"}));
}

TEST_F(Fixture, CancelStopsPartialFillsDueAfterItsAnswer) {
  FakeBroker chunked = with_chunks(clock, 2);
  buy_nifty(chunked, {375});
  EXPECT_EQ(briefs(chunked.poll(100 + kLatency)).size(), 4U); // F1-1; F1-2 due 2100, F1-3 3100
  ASSERT_TRUE(clock.set(1'500));
  chunked.cancel({.action_id = 1, .broker_order_id = "F1"});
  EXPECT_EQ(briefs(chunked.poll(100 + (5 * kLatency))),
            (Strings{"F1-2 buy 150 x1500 @2100", "F1 partially_filled 300 @2100", "cancel ok",
                     "F1 cancelled 300 @2500"}));
  EXPECT_EQ(chunked.next_deadline(), std::nullopt);
}

// Never more filled than delivered before CANCELLED.
TEST_F(Fixture, CancelBehindAPollAheadWithdrawsTheChunksAfterIt) {
  FakeBroker chunked = with_chunks(clock, 2);
  buy_nifty(chunked, {375});
  EXPECT_EQ(briefs(chunked.poll(100 + kLatency)).size(), 4U); // F1-1; the Clock stays at 100
  // Decided at the poll's 1100, answered at 2100: F1-3 is due later.
  chunked.cancel({.action_id = 1, .broker_order_id = "F1"});
  EXPECT_EQ(briefs(chunked.poll(100 + (5 * kLatency))),
            (Strings{"F1-2 buy 150 x1500 @2100", "F1 partially_filled 300 @2100", "cancel ok",
                     "F1 cancelled 300 @2100"}));
  chunked.resync();
  EXPECT_EQ(
      briefs(chunked.poll(100 + (5 * kLatency))),
      (Strings{"F1-1 buy 150 x1500 @1100", "F1-2 buy 150 x1500 @2100", "F1 cancelled 300 @2100"}));
}

TEST_F(Fixture, CancelRejectsUnknownAndFilledOrders) {
  broker.set_price(id("NSE:INFY"), p1500);
  broker.submit(request(1, "NSE:INFY", OrderType::market, 10)); // decided: filled
  for (const std::string_view order :
       {"F1", "F2", "F0", "F01", "X1", "F", "F1x", "F-1", "F+1", "", "F99999999999999999999999"}) {
    broker.cancel({.action_id = 1, .broker_order_id = std::string(order)});
  }
  const auto events = briefs(broker.poll(100 + kLatency));
  ASSERT_EQ(events.size(), 15U);
  EXPECT_EQ(events[4], "cancel order is not open");
  EXPECT_EQ(Strings(events.begin() + 5, events.end()), Strings(10, "cancel unknown order"));
}

TEST_F(Fixture, ModifyAppliesTheNewTerms) {
  broker.submit(limit(1, kBuy, 10, p1500));
  const Decimal p1499 = Decimal::from_scaled(14'990'000);
  broker.modify({.action_id = 4,
                 .broker_order_id = "F1",
                 .terms = {.quantity = Quantity(20), .price = p1499}});
  const auto events = broker.poll(100 + kLatency);
  ASSERT_EQ(briefs(events),
            (Strings{"accepted", "F1 working 0 @1100", "modify ok", "F1 working 0 @1100"}));
  const auto &terms = std::get<OrderUpdate>(events[3]).terms;
  EXPECT_EQ(std::tie(terms.quantity, terms.price, terms.trigger),
            std::tuple(Quantity(20), p1499, std::nullopt));
  broker.resync();                                 // replays the WORKING update with the new terms
  const auto replay = broker.poll(100 + kLatency); // the fake's time
  ASSERT_EQ(briefs(replay), (Strings{"F1 working 0 @1100"}));
  EXPECT_EQ(std::get<OrderUpdate>(replay[0]).terms.price, p1499);
  broker.set_price(id("NSE:INFY"), p1499);
  EXPECT_EQ(briefs(broker.poll(100 + (2 * kLatency))), // decided at 1100
            (Strings{"F1-1 buy 20 x1499 @2100", "F1 filled 20 @2100"}));
}

TEST_F(Fixture, ModifyAcrossThePriceFills) {
  broker.set_price(id("NSE:INFY"), p1501);
  broker.submit(limit(1, kBuy, 10, p1500));
  broker.submit(limit(2, kBuy, 10, p1500));
  EXPECT_EQ(broker.poll(100 + kLatency).size(), 4U);
  ASSERT_TRUE(clock.set(1'200));
  broker.modify({.action_id = 1, .broker_order_id = "F1", .terms = {.price = p1501}});
  broker.modify({.action_id = 2,
                 .broker_order_id = "F2",
                 .terms = {.price = Decimal::from_scaled(15'000'100)}}); // off tick
  broker.modify({.action_id = 3, .broker_order_id = "F1", .terms = {}}); // filled by the answer
  broker.modify({.action_id = 4, .broker_order_id = "F3", .terms = {}});
  EXPECT_EQ(
      briefs(broker.poll(1'200 + kLatency)),
      (Strings{"modify ok", "F1 working 0 @2200", "F1-1 buy 10 x1501 @2200", "F1 filled 10 @2200",
               "modify invalid order terms", "modify order is not open", "modify unknown order"}));
}

TEST_F(Fixture, ModifyRaisesTheQuantityWhileFilling) {
  FakeBroker chunked = with_chunks(clock, 2);
  buy_nifty(chunked, {375});
  EXPECT_EQ(briefs(chunked.poll(100 + kLatency)).size(), 4U); // F1-1; F1-2 due 2100, F1-3 3100
  ASSERT_TRUE(clock.set(1'500));
  chunked.modify({.action_id = 1, .broker_order_id = "F1", .terms = {.quantity = Quantity(525)}});
  EXPECT_EQ(
      briefs(chunked.poll(100 + (9 * kLatency))),
      (Strings{"F1-2 buy 150 x1500 @2100", "F1 partially_filled 300 @2100", "modify ok",
               "F1 partially_filled 300 @2500", "F1-3 buy 150 x1500 @2500",
               "F1 partially_filled 450 @2500", "F1-4 buy 75 x1500 @3500", "F1 filled 525 @3500"}));
}

TEST_F(Fixture, ModifyLowersTheQuantityWhileFilling) {
  FakeBroker chunked = with_chunks(clock, 1);
  buy_nifty(chunked, {375});
  EXPECT_EQ(briefs(chunked.poll(100 + kLatency)).size(), 4U); // F1-1; 75 more each 1000ns to 5100
  ASSERT_TRUE(clock.set(1'500));
  chunked.modify({.action_id = 1, .broker_order_id = "F1", .terms = {.quantity = Quantity(225)}});
  EXPECT_EQ(
      briefs(chunked.poll(100 + (9 * kLatency))),
      (Strings{"F1-2 buy 75 x1500 @2100", "F1 partially_filled 150 @2100", "modify ok",
               "F1 partially_filled 150 @2500", "F1-3 buy 75 x1500 @2500", "F1 filled 225 @2500"}));
}

TEST_F(Fixture, ModifyToTheFilledQuantityCloses) {
  FakeBroker chunked = with_chunks(clock, 2);
  buy_nifty(chunked, {375, 375});
  // 150 each; 150 more at 2100, 75 at 3100.
  EXPECT_EQ(briefs(chunked.poll(100 + kLatency)).size(), 8U);
  ASSERT_TRUE(clock.set(1'500));
  const auto quantity = [](std::int64_t units) { return OrderTerms{.quantity = Quantity(units)}; };
  chunked.modify({.action_id = 1, .broker_order_id = "F1", .terms = quantity(150)});
  chunked.modify({.action_id = 2, .broker_order_id = "F2", .terms = quantity(300)});
  chunked.cancel({.action_id = 3, .broker_order_id = "F2"});
  EXPECT_EQ(briefs(chunked.poll(100 + (9 * kLatency))),
            (Strings{"F1-2 buy 150 x1500 @2100", "F1 partially_filled 300 @2100",
                     "F2-2 buy 150 x1500 @2100", "F2 partially_filled 300 @2100",
                     "modify quantity below filled", "modify ok", "F2 filled 300 @2500",
                     "cancel order is not open", "F1-3 buy 75 x1500 @3100",
                     "F1 filled 375 @3100"})); // F1 unchanged
}

TEST_F(Fixture, ModifyRefusesAPriceChangeWhileFilling) {
  FakeBroker chunked = with_chunks(clock, 3);
  chunked.set_price(id("NSE:INFY"), p1500);
  chunked.submit(limit(1, kBuy, 7, p1500));
  chunked.modify({.action_id = 1, .broker_order_id = "F1", .terms = {.price = p1501}});
  EXPECT_EQ(
      briefs(chunked.poll(100 + (3 * kLatency))),
      (Strings{"accepted", "F1 working 0 @1100", "F1-1 buy 3 x1500 @1100",
               "F1 partially_filled 3 @1100", "modify order is filling", "F1-2 buy 3 x1500 @2100",
               "F1 partially_filled 6 @2100", "F1-3 buy 1 x1500 @3100", "F1 filled 7 @3100"}));
}

TEST_F(Fixture, LatePollReturnsEveryDueChunkInOrder) {
  FakeBroker chunked = with_chunks(clock, 1);
  buy_nifty(chunked, {150, 150});
  ASSERT_TRUE(clock.set(1'100));
  chunked.cancel({.action_id = 1, .broker_order_id = "F9"}); // due 2100, queued after the chunks
  EXPECT_EQ(briefs(chunked.poll(100 + (9 * kLatency))),
            (Strings{"accepted", "F1 working 0 @1100", "F1-1 buy 75 x1500 @1100",
                     "F1 partially_filled 75 @1100", "accepted", "F2 working 0 @1100",
                     "F2-1 buy 75 x1500 @1100", "F2 partially_filled 75 @1100",
                     "F1-2 buy 75 x1500 @2100", "F1 filled 150 @2100", "F2-2 buy 75 x1500 @2100",
                     "F2 filled 150 @2100", "cancel unknown order"}));
}

// The market (IMPL-243).
constexpr std::int64_t kStart = 100;
constexpr std::int64_t kInterval = 10'000;
constexpr std::int64_t kTicks = 200; // per instrument

FakeBroker walking(Clock &clock, std::uint64_t seed) {
  return {
      clock, "AB1234", {.ack_latency_ns = kLatency, .tick_interval_ns = kInterval, .seed = seed}};
}

using TickRow = std::tuple<InstrumentId, Decimal, std::int64_t>;

std::vector<TickRow> ticks(const std::vector<BrokerEvent> &events) {
  std::vector<TickRow> rows;
  for (const BrokerEvent &event : events) {
    if (const auto *tick = std::get_if<Tick>(&event)) {
      rows.emplace_back(tick->instrument, tick->last_price, tick->provider_ns);
    }
  }
  return rows;
}

// The walk in one poll or, stepped, in two with a request (a cancel of an unknown id) between.
std::vector<TickRow> walk(std::uint64_t seed, bool stepped = false) {
  ManualClock clock{kStart};
  FakeBroker broker = walking(clock, seed);
  std::vector<TickRow> rows;
  if (stepped) {
    rows = ticks(broker.poll(kStart + (kInterval * kTicks / 4) + 3));
    EXPECT_TRUE(clock.set(kStart + (kInterval * kTicks / 2)).has_value());
    broker.cancel({.action_id = 1, .broker_order_id = "F9"}); // takes the ticks due by the Clock
  }
  const std::vector<TickRow> rest = ticks(broker.poll(kStart + (kTicks * kInterval)));
  rows.insert(rows.end(), rest.begin(), rest.end());
  return rows;
}

TEST(FakeMarket, SameSeedSameTicks) {
  const std::vector<TickRow> first = walk(42);
  ASSERT_EQ(first.size(), 3U * kTicks); // every instrument at every tick
  EXPECT_EQ(walk(42, true), first);     // the same however advanced
  EXPECT_NE(walk(43), first);
  // splitmix64 from 42, mod 3, less 1: 0, 0, -1 ticks, in InstrumentId order (pins the scheme).
  constexpr std::int64_t at = kStart + kInterval;
  const std::vector<TickRow> golden{
      {id("NFO:NIFTY26NOVFUT"), Decimal::from_scaled(240'000'000), at},
      {id("NSE:INFY"), Decimal::from_scaled(15'000'000), at},
      {id("NSE:TCS"), Decimal::from_scaled(34'999'500), at}};
  EXPECT_EQ(std::vector(first.begin(), first.begin() + 3), golden);
}

TEST(FakeMarket, TicksEveryIntervalFromStart) {
  ManualClock clock{kStart};
  FakeBroker broker = walking(clock, 7);
  EXPECT_EQ(broker.next_deadline(), kStart + kInterval);
  EXPECT_TRUE(broker.poll(kStart + kInterval - 1).empty());
  EXPECT_EQ(broker.poll(kStart + kInterval).size(), 3U);
  EXPECT_EQ(broker.next_deadline(), kStart + (2 * kInterval));
  const auto off = FakeBroker(clock, "AB1234", {}); // no walk by default
  EXPECT_EQ(off.next_deadline(), std::nullopt);
}

TEST(FakeMarket, TicksAlignedToTickSize) {
  ManualClock clock{kStart};
  FakeBroker broker = walking(clock, 9);
  std::optional<Decimal> infy;
  std::int64_t moves = 0;
  for (const auto &[instrument, price, at] : ticks(broker.poll(kStart + (kTicks * kInterval)))) {
    const Decimal tick = broker.instrument_spec(instrument).value().tick_size; // NOLINT
    EXPECT_TRUE(price.is_multiple_of(tick) && price.scaled() > 0 && (at - kStart) % kInterval == 0);
    if (instrument == id("NSE:INFY")) {
      const std::int64_t step = price.scaled() - infy.value_or(price).scaled();
      EXPECT_LE(step * step, tick.scaled() * tick.scaled()); // at most one tick per tick
      moves += step == 0 ? 0 : 1;
      infy = price;
    }
  }
  EXPECT_GT(moves, 0);
}

TEST(FakeMarket, WalkStepsUpWhereDownWouldReachZero) {
  ManualClock clock{kStart};
  FakeBroker broker = walking(clock, 3);                       // INFY steps -1, -1, 0, -1
  broker.set_price(id("NSE:INFY"), Decimal::from_scaled(500)); // one tick
  std::vector<std::int64_t> infy;
  for (const auto &[instrument, price, at] : ticks(broker.poll(kStart + (4 * kInterval)))) {
    if (instrument == id("NSE:INFY")) {
      infy.push_back(price.scaled());
    }
  }
  EXPECT_TRUE(std::ranges::all_of(infy, [](std::int64_t scaled) { return scaled > 0; }));
  EXPECT_EQ(infy, (std::vector<std::int64_t>{1'000, 500, 500, 1'000})); // +1 at one tick
}

// The first walk tick at which INFY is at or below price, from a twin walk with no orders.
std::int64_t first_at_or_below(std::uint64_t seed, Decimal price) {
  for (const auto &[instrument, last, at] : walk(seed)) {
    if (instrument == id("NSE:INFY") && last <= price) {
      return at;
    }
  }
  return -1;
}

TEST(FakeMarket, WalkTickCrossesRestingLimit) {
  const Decimal below = Decimal::from_scaled(14'999'500); // 1499.95, a tick below the start
  const std::int64_t crossed = first_at_or_below(5, below);
  ASSERT_GT(crossed, kStart);
  ManualClock clock{kStart};
  FakeBroker broker = walking(clock, 5);
  broker.submit(limit(1, kBuy, 10, below));
  ASSERT_EQ(broker.poll(kStart + kLatency).size(), 2U);   // accepted, WORKING
  ASSERT_TRUE(clock.set(kStart + kInterval).has_value()); // the first tick is due
  broker.resync();
  const auto replay = broker.poll(clock.now_ns()); // the ticks first, then the replayed WORKING
  EXPECT_TRUE(replay.size() == 4U && std::holds_alternative<Tick>(replay[0]) &&
              std::holds_alternative<OrderUpdate>(replay[3]));
  bool filled_early = false;
  for (const BrokerEvent &event : broker.poll(crossed + kLatency - 1)) {
    filled_early = filled_early || std::holds_alternative<BrokerFill>(event);
  }
  EXPECT_FALSE(filled_early);
  const auto events = broker.poll(crossed + kLatency);
  ASSERT_FALSE(events.empty());
  const auto &fill = std::get<BrokerFill>(events.front()); // decided at the tick, due an ack later
  EXPECT_EQ(std::tie(fill.fill.price, fill.fill.quantity, fill.fill.provider_ns),
            std::tuple(below, Quantity(10), crossed + kLatency));
}

// Each AccountPosition as (net, provider_ns).
using PositionRow = std::tuple<std::int64_t, std::int64_t>;

std::vector<PositionRow> positions(const std::vector<BrokerEvent> &events) {
  std::vector<PositionRow> rows;
  for (const BrokerEvent &event : events) {
    if (const auto *position = std::get_if<AccountPosition>(&event)) {
      rows.emplace_back(position->net.units(), position->provider_ns);
    }
  }
  return rows;
}

using FakeAccount = Fixture;
constexpr std::int64_t kAck = kStart + kLatency;

TEST_F(FakeAccount, PositionAfterFill) {
  broker.set_price(id("NSE:INFY"), p1500);
  broker.submit(request(1, "NSE:INFY", OrderType::market, 10));
  broker.submit(request(2, "NSE:INFY", OrderType::market, 4, std::nullopt, kSell));
  broker.set_price(id("NSE:TCS"), Decimal::from_scaled(40'000'000));
  broker.submit(limit(3, kSell, 5, Decimal::from_scaled(40'000'000), "NSE:TCS")); // crosses
  const auto events = broker.poll(kAck); // one per bucket per due time: INFY (2 fills), then TCS
  EXPECT_EQ(positions(events), (std::vector<PositionRow>{{6, kAck + 2}, {-5, kAck + 1}}));
  EXPECT_TRUE(std::holds_alternative<AccountPosition>(events.back())); // after all of its events
}

TEST_F(FakeAccount, PositionProviderNsAfterFill) {
  FakeBroker chunked = with_chunks(clock, 1);
  buy_nifty(chunked, {150}); // two lots, one per chunk
  EXPECT_EQ(positions(chunked.poll(kAck + kLatency)),
            (std::vector<PositionRow>{{75, kAck + 1}, {150, kAck + kLatency + 1}}));
}

TEST_F(FakeAccount, PositionProviderNsStrictlyIncreases) {
  FakeBroker instant{clock, "AB1234", {}}; // no ack latency: both fills due at 100
  buy_nifty(instant, {75});
  const auto first = positions(instant.poll(100));
  instant.submit(request(2, "NFO:NIFTY26NOVFUT", OrderType::market, 75));
  const auto second = positions(instant.poll(100));
  EXPECT_EQ(first, (std::vector<PositionRow>{{75, 101}}));
  EXPECT_EQ(second, (std::vector<PositionRow>{{150, 102}}));
}

TEST_F(FakeAccount, WithdrawnChunkNeverCounted) {
  FakeBroker chunked = with_chunks(clock, 1);
  buy_nifty(chunked, {225}); // chunks due at 1, 2 and 3 acks
  ASSERT_TRUE(clock.set(kAck).has_value());
  chunked.cancel({.action_id = 9, .broker_order_id = "F1"}); // answered at 2 acks: the third goes
  EXPECT_EQ(positions(chunked.poll(kAck + (5 * kLatency))),
            (std::vector<PositionRow>{{75, kAck + 1}, {150, kAck + kLatency + 1}}));
  chunked.resync(); // replays the latest position, and replayed fills move nothing
  EXPECT_EQ(positions(chunked.poll(kAck + (5 * kLatency))), // the fake's time
            (std::vector<PositionRow>{{150, kAck + kLatency + 1}}));
}

TEST_F(FakeAccount, ModifiedDownChunkNeverCounted) {
  FakeBroker chunked = with_chunks(clock, 1);
  chunked.set_price(id("NFO:NIFTY26NOVFUT"), p1500);
  chunked.submit(request(1, "NFO:NIFTY26NOVFUT", OrderType::market, 225, std::nullopt, kSell));
  ASSERT_TRUE(clock.set(kAck).has_value());
  // Answered at 2 acks, down to what the first two chunks fill: the third goes.
  chunked.modify({.action_id = 9, .broker_order_id = "F1", .terms = {.quantity = Quantity(150)}});
  EXPECT_EQ(positions(chunked.poll(kAck + (5 * kLatency))),
            (std::vector<PositionRow>{{-75, kAck + 1}, {-150, kAck + kLatency + 1}}));
}

TEST_F(FakeAccount, ReplayedPositionIsTheLatest) {
  FakeBroker chunked = with_chunks(clock, 1);
  buy_nifty(chunked, {150}); // chunks due at 1 and 2 acks
  ASSERT_EQ(positions(chunked.poll(kAck)), (std::vector<PositionRow>{{75, kAck + 1}}));
  ASSERT_TRUE(clock.set(kAck + (2 * kLatency)).has_value());
  chunked.resync(); // the second chunk, due before the replay, is returned first
  const PositionRow latest{150, kAck + kLatency + 1};
  EXPECT_EQ(positions(chunked.poll(clock.now_ns())), (std::vector<PositionRow>{latest, latest}));
}

TEST_F(FakeAccount, ResyncReplaysOrdersFillsAndLatestPositions) {
  FakeBroker chunked = with_chunks(clock, 1);
  buy_nifty(chunked, {150}); // F1: chunks due at 1 and 2 acks
  chunked.set_price(id("NSE:INFY"), p1500);
  chunked.submit(request(2, "NSE:INFY", OrderType::market, 1, std::nullopt, kSell));
  chunked.submit(limit(3, kBuy, 10, Decimal::from_scaled(14'000'000))); // stays WORKING
  chunked.submit(request(4, "NSE:WIPRO", OrderType::market, 1));        // rejected
  ASSERT_EQ(positions(chunked.poll(kAck + kLatency)).size(), 3U);
  chunked.resync(); // in broker order, with the original provider_ns
  const auto replay = chunked.poll(kAck + kLatency);
  EXPECT_EQ(briefs(replay),
            (Strings{"F1-1 buy 75 x1500 @1100", "F1-2 buy 75 x1500 @2100", "F1 filled 150 @2100",
                     "F2-1 sell 1 x1500 @1100", "F2 filled 1 @1100", "F3 working 0 @1100",
                     "F4 rejected 0 @1100"}));
  EXPECT_EQ(positions(replay), // the latest per bucket, in BucketKey order (NFO before NSE)
            (std::vector<PositionRow>{{150, kAck + kLatency + 1}, {-1, kAck + 1}}));
}

using FakeFaults = Fixture;

TEST_F(FakeFaults, LostAckOrderLivesOn) {
  broker.faults().lose_next_ack = true;
  buy_nifty(broker, {75, 75}); // one-shot: F2 is answered
  const auto events = broker.poll(kAck);
  EXPECT_EQ(briefs(events),
            (Strings{"F1-1 buy 75 x1500 @1100", "F1 filled 75 @1100", "accepted",
                     "F2 working 0 @1100", "F2-1 buy 75 x1500 @1100", "F2 filled 75 @1100"}));
  EXPECT_EQ(positions(events), (std::vector<PositionRow>{{150, kAck + 2}})); // fills are never lost
}

TEST_F(FakeFaults, LostAckResolvedByResync) {
  broker.faults().lose_next_ack = true;
  broker.submit(limit(1, kBuy, 10, p1500));
  EXPECT_TRUE(broker.poll(kAck).empty());
  EXPECT_EQ(broker.next_deadline(), std::nullopt);
  broker.resync(); // the broker's evidence: the order exists, so the engine does not resend
  const auto replay = broker.poll(kAck);
  ASSERT_EQ(briefs(replay), (Strings{"F1 working 0 @1100"}));
  EXPECT_EQ(std::get<OrderUpdate>(replay[0]).tag, "tpabc1231");
  EXPECT_EQ(broker.fake_status().value_or(FakeStatus{}).received_submits, 1U);
}

TEST_F(FakeFaults, RejectNextIsDefinitive) {
  broker.faults().reject_next = true;
  broker.submit(limit(1, kBuy, 10, p1500));
  broker.submit(limit(2, kBuy, 10, p1500)); // one-shot: accepted
  const auto events = broker.poll(kAck);
  ASSERT_EQ(events.size(), 4U);
  EXPECT_EQ(std::get<SubmitRejected>(events[0]).reason, "injected reject");
  EXPECT_EQ(brief(events[1]), "F1 rejected 0 @1100");
  EXPECT_EQ(briefs({events[2], events[3]}), (Strings{"accepted", "F2 working 0 @1100"}));
  broker.set_price(id("NSE:INFY"), p1500); // the rejected F1 never fills
  EXPECT_EQ(briefs(broker.poll(kAck + kLatency)),
            (Strings{"F2-1 buy 10 x1500 @2100", "F2 filled 10 @2100"}));
}

TEST_F(FakeFaults, LostCancelAckStillCancels) {
  broker.submit(limit(1, kBuy, 10, p1500));
  ASSERT_EQ(broker.poll(kAck).size(), 2U);
  broker.faults().lose_next_cancel_ack = true;
  broker.cancel({.action_id = 7, .broker_order_id = "F1"});
  broker.cancel({.action_id = 8, .broker_order_id = "F1"}); // one-shot, and the first applied
  EXPECT_EQ(briefs(broker.poll(kAck + kLatency)), (Strings{"cancel order is not open"}));
  broker.set_price(id("NSE:INFY"), p1500); // cancelled: never fills
  EXPECT_EQ(broker.next_deadline(), std::nullopt);
  broker.resync();
  EXPECT_EQ(briefs(broker.poll(kAck + kLatency)), (Strings{"F1 cancelled 0 @2100"}));
}

TEST_F(FakeFaults, LostModifyAckStillModifies) {
  broker.submit(limit(1, kBuy, 10, p1500));
  ASSERT_EQ(broker.poll(kAck).size(), 2U);
  broker.faults().lose_next_modify_ack = true;
  const Decimal p1499 = Decimal::from_scaled(14'990'000);
  broker.modify({.action_id = 4,
                 .broker_order_id = "F1",
                 .terms = {.quantity = Quantity(20), .price = p1499}});
  EXPECT_TRUE(broker.poll(kAck + kLatency).empty());
  broker.resync();
  const auto replay = broker.poll(kAck + kLatency);
  ASSERT_EQ(briefs(replay), (Strings{"F1 working 0 @2100"}));
  EXPECT_EQ(std::get<OrderUpdate>(replay[0]).terms.price, p1499);
  broker.set_price(id("NSE:INFY"), p1499); // the new terms fill
  EXPECT_EQ(briefs(broker.poll(kAck + (2 * kLatency))),
            (Strings{"F1-1 buy 20 x1499 @3100", "F1 filled 20 @3100"}));
}

TEST_F(FakeFaults, DuplicatesTheNextEvents) {
  broker.faults().duplicate_next_events = 3;
  buy_nifty(broker, {75});
  const auto events = broker.poll(kAck);
  EXPECT_EQ(briefs(events),
            (Strings{"accepted", "accepted", "F1 working 0 @1100", "F1 working 0 @1100",
                     "F1-1 buy 75 x1500 @1100", "F1-1 buy 75 x1500 @1100", "F1 filled 75 @1100"}));
  EXPECT_EQ(positions(events), (std::vector<PositionRow>{{75, kAck + 1}})); // counted once
  broker.resync();
  EXPECT_EQ(briefs(broker.poll(kAck)), (Strings{"F1-1 buy 75 x1500 @1100", "F1 filled 75 @1100"}));
}

TEST_F(FakeFaults, DelayedAnswersComeLater) {
  broker.faults().delay_ns = 500;
  buy_nifty(broker, {75}); // answered at 1600, its fill too
  broker.faults().delay_ns = 0;
  broker.submit(limit(2, kBuy, 10, p1500)); // answered at 1100: overtakes F1
  EXPECT_EQ(briefs(broker.poll(kAck)), (Strings{"accepted", "F2 working 0 @1100"}));
  EXPECT_EQ(
      briefs(broker.poll(kAck + 500)),
      (Strings{"accepted", "F1 working 0 @1600", "F1-1 buy 75 x1500 @1600", "F1 filled 75 @1600"}));
}

TEST_F(FakeFaults, FillWaitsForTheDelayedAnswer) {
  broker.faults().delay_ns = 500;
  broker.submit(limit(1, kBuy, 10, p1500)); // answered at 1600
  broker.set_price(id("NSE:INFY"), p1500);  // a fill due at 1100, held to 1600
  const Strings filled = {"F1-1 buy 10 x1500 @1600", "F1 filled 10 @1600"};
  EXPECT_EQ(briefs(broker.poll(kAck + 500)),
            (Strings{"accepted", "F1 working 0 @1600", filled[0], filled[1]}));
  broker.resync();
  EXPECT_EQ(briefs(broker.poll(kAck + 500)), filled);
}

TEST_F(FakeFaults, DelayKeepsRequestOrderPerOrder) {
  broker.submit(limit(1, kBuy, 10, p1500));
  broker.faults().delay_ns = 500;
  broker.modify({.action_id = 1, .broker_order_id = "F1", .terms = {.quantity = Quantity(20)}});
  broker.faults().delay_ns = 0;
  broker.cancel({.action_id = 2, .broker_order_id = "F1"}); // held to the modify's 1600
  EXPECT_EQ(briefs(broker.poll(kAck + 500)),
            (Strings{"accepted", "F1 working 0 @1100", "modify ok", "F1 working 0 @1600",
                     "cancel ok", "F1 cancelled 0 @1600"}));
}

TEST_F(FakeFaults, FillBeforeAck) {
  broker.faults().deliver_fill_before_ack = true;
  buy_nifty(broker, {75, 75}); // one-shot: F2 in order
  EXPECT_EQ(
      briefs(broker.poll(kAck)),
      (Strings{"F1-1 buy 75 x1500 @1100", "accepted", "F1 working 0 @1100", "F1 filled 75 @1100",
               "accepted", "F2 working 0 @1100", "F2-1 buy 75 x1500 @1100", "F2 filled 75 @1100"}));
}

TEST_F(FakeFaults, StaleUpdateAfterTerminal) {
  broker.submit(limit(1, kBuy, 10, p1500));
  broker.cancel({.action_id = 1, .broker_order_id = "F1"});
  broker.faults().stale_update_after_terminal = true;
  EXPECT_EQ(briefs(broker.poll(kAck)), (Strings{"accepted", "F1 working 0 @1100", "cancel ok",
                                                "F1 cancelled 0 @1100", "F1 working 0 @1100"}));
  broker.resync(); // the book keeps the terminal update
  EXPECT_EQ(briefs(broker.poll(kAck)), (Strings{"F1 cancelled 0 @1100"}));
}

using FakeAccountFaults = Fixture;

tp::domain::BucketKey bucket(std::string_view instrument) {
  return {
      .account = "AB1234", .instrument = id(instrument), .product = tp::domain::Product::intraday};
}

TEST_F(FakeAccountFaults, ExternalFillMovesTheAccount) {
  broker.set_price(id("NSE:INFY"), p1500);
  broker.submit(request(1, "NSE:INFY", OrderType::market, 10));
  broker.external_fill(bucket("NSE:INFY"), kSell, Quantity(3), p1501);
  const auto events = broker.poll(kAck);
  const Strings answered = {"accepted", "F1 working 0 @1100", "F1-1 buy 10 x1500 @1100",
                            "F1 filled 10 @1100", "X1-1 sell 3 x1501 @1100"};
  EXPECT_EQ(briefs(events), answered);
  const auto &external = std::get<BrokerFill>(events[4]);
  EXPECT_EQ(std::tie(external.broker_order_id, external.tag),
            std::tuple(std::optional<std::string>("X1"), std::nullopt));
  EXPECT_EQ(positions(events), (std::vector<PositionRow>{{7, kAck + 2}}));
  broker.resync(); // replayed after our orders; a replay moves nothing
  const auto replay = broker.poll(kAck);
  EXPECT_EQ(briefs(replay), (Strings{answered[2], answered[3], answered[4]}));
  EXPECT_EQ(positions(replay), (std::vector<PositionRow>{{7, kAck + 2}}));
}

TEST_F(FakeAccountFaults, SetAccountPositionIsPreExisting) {
  broker.set_account_position(bucket("NFO:NIFTY26NOVFUT"), Quantity(150));
  const auto held = broker.poll(kAck);
  EXPECT_EQ(held.size(), 1U); // only the position
  EXPECT_EQ(positions(held), (std::vector<PositionRow>{{150, kAck + 1}}));
  buy_nifty(broker, {75}); // due an ack after the poll
  broker.set_account_position(bucket("NFO:NIFTY26NOVFUT"), Quantity(-75)); // due with it, after
  EXPECT_EQ(positions(broker.poll(kAck + kLatency)),
            (std::vector<PositionRow>{{-75, kAck + kLatency + 2}})); // one per due time
  broker.resync();
  EXPECT_EQ(positions(broker.poll(kAck + kLatency)),
            (std::vector<PositionRow>{{-75, kAck + kLatency + 2}}));
}

TEST_F(FakeAccountFaults, PositionBeforeFill) {
  broker.faults().deliver_position_before_fill = true;
  buy_nifty(broker, {75, 75}); // both fills due at one time: the early position counts both
  const auto events = broker.poll(kAck);
  ASSERT_EQ(events.size(), 9U);
  EXPECT_EQ(positions(events), (std::vector<PositionRow>{{150, kAck + 2}})); // none after
  EXPECT_TRUE(std::holds_alternative<AccountPosition>(events[2]));
  EXPECT_EQ(briefs(events), (Strings{"accepted", "F1 working 0 @1100", "F1-1 buy 75 x1500 @1100",
                                     "F1 filled 75 @1100", "accepted", "F2 working 0 @1100",
                                     "F2-1 buy 75 x1500 @1100", "F2 filled 75 @1100"}));
  buy_nifty(broker, {75}); // one-shot: after the due time again, still strictly newer
  EXPECT_EQ(positions(broker.poll(kAck + kLatency)),
            (std::vector<PositionRow>{{225, kAck + kLatency + 1}}));
}

TEST_F(FakeAccountFaults, FillAfterSetAddsToIt) {
  broker.set_account_position(bucket("NFO:NIFTY26NOVFUT"), Quantity(150)); // pre-existing
  buy_nifty(broker, {75}); // due with the set, after it
  EXPECT_EQ(positions(broker.poll(kAck)), (std::vector<PositionRow>{{225, kAck + 2}}));
}

TEST_F(FakeAccountFaults, ResyncPositionCountsFillDueWithIt) {
  FakeBroker instant{clock, "AB1234", {}}; // no ack latency: everything due at 100
  buy_nifty(instant, {75});
  ASSERT_EQ(positions(instant.poll(100)), (std::vector<PositionRow>{{75, 101}}));
  instant.resync();
  instant.submit(request(2, "NFO:NIFTY26NOVFUT", OrderType::market, 75)); // due with the replay
  EXPECT_EQ(positions(instant.poll(100)), (std::vector<PositionRow>{{150, 102}})); // one, after it
}

TEST_F(FakeAccountFaults, FillDuringCancel) {
  broker.submit(limit(1, kBuy, 10, p1500));
  broker.submit(limit(2, kBuy, 1, p1500));
  ASSERT_EQ(broker.poll(kAck).size(), 4U);
  broker.faults().fill_during_cancel = true;
  broker.cancel({.action_id = 1, .broker_order_id = "F1"});
  broker.faults().fill_during_cancel = true;
  broker.cancel({.action_id = 2, .broker_order_id = "F2"}); // all of it fills: not cancelled
  const auto events = broker.poll(kAck + kLatency);
  EXPECT_EQ(briefs(events), (Strings{"F1-1 buy 1 x1500 @2100", "F1 partially_filled 1 @2100",
                                     "cancel ok", "F1 cancelled 1 @2100", "F2-1 buy 1 x1500 @2100",
                                     "F2 filled 1 @2100", "cancel order is not open"}));
  EXPECT_EQ(positions(events), (std::vector<PositionRow>{{2, kAck + kLatency + 2}}));
  broker.set_price(id("NSE:INFY"), p1500); // F1 is closed
  EXPECT_EQ(broker.next_deadline(), std::nullopt);
}

TEST_F(FakeAccountFaults, OverfillNext) {
  broker.faults().overfill_next = 5;
  broker.set_price(id("NSE:INFY"), p1500);
  broker.submit(request(1, "NSE:INFY", OrderType::market, 10));
  broker.submit(request(2, "NSE:INFY", OrderType::market, 1)); // once
  const auto events = broker.poll(kAck);
  EXPECT_EQ(briefs(events), (Strings{"accepted", "F1 working 0 @1100", "F1-1 buy 10 x1500 @1100",
                                     "F1 filled 10 @1100", "F1-2 buy 5 x1500 @1100",
                                     "F1 filled 15 @1100", "accepted", "F2 working 0 @1100",
                                     "F2-1 buy 1 x1500 @1100", "F2 filled 1 @1100"}));
  EXPECT_EQ(positions(events), (std::vector<PositionRow>{{16, kAck + 3}}));
  broker.cancel({.action_id = 1, .broker_order_id = "F1"});
  broker.modify({.action_id = 2, .broker_order_id = "F1", .terms = {.quantity = Quantity(20)}});
  EXPECT_EQ(briefs(broker.poll(kAck + kLatency)),
            (Strings{"cancel order is not open", "modify order is not open"}));
}

TEST_F(FakeAccountFaults, OverfillWithdrawnByCancel) {
  FakeBroker chunked = with_chunks(clock, 1);
  chunked.faults().overfill_next = 75;
  buy_nifty(chunked, {225}); // chunks due at 1, 2 and 3 acks, the overfill with the third
  ASSERT_TRUE(clock.set(kAck).has_value());
  chunked.cancel({.action_id = 9, .broker_order_id = "F1"}); // answered at 2 acks: both go
  EXPECT_EQ(chunked.faults().overfill_next, 0);              // used
  const auto events = chunked.poll(kAck + (5 * kLatency));
  EXPECT_EQ(briefs(events).back(), "F1 cancelled 150 @" + std::to_string(kAck + kLatency));
  EXPECT_EQ(positions(events),
            (std::vector<PositionRow>{{75, kAck + 1}, {150, kAck + kLatency + 1}}));
}

TEST_F(FakeAccountFaults, ResyncWithoutPositions) {
  buy_nifty(broker, {75});
  ASSERT_EQ(positions(broker.poll(kAck)).size(), 1U);
  broker.faults().resync_without_positions = true;
  broker.resync();
  const auto replay = broker.poll(kAck);
  EXPECT_EQ(briefs(replay), (Strings{"F1-1 buy 75 x1500 @1100", "F1 filled 75 @1100"}));
  EXPECT_TRUE(positions(replay).empty());
  broker.resync(); // one-shot
  EXPECT_EQ(positions(broker.poll(kAck)), (std::vector<PositionRow>{{75, kAck + 1}}));
}

} // namespace
