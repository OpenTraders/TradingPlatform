// Durable fake broker state (IMPL-244): a broker rebuilt from its file goes on as if never stopped.
#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/adapters/fake/fake_broker.hpp"
#include "tp/adapters/fake/fake_faults.hpp"
#include "tp/adapters/fake/fake_state.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/testing/temp_dir.hpp"

#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace tp::adapters;
using tp::adapters::fake::FakeBroker;
using tp::domain::Decimal;
using tp::domain::Quantity;
using tp::domain::Side;

// NOLINTBEGIN(bugprone-unchecked-optional-access): checked by the ASSERTs before
constexpr std::int64_t kInterval = 10'000;
constexpr FakeBroker::Options kWalk{
    .ack_latency_ns = 1'000, .fill_chunk_lots = 1, .tick_interval_ns = kInterval, .seed = 42};

tp::domain::InstrumentId id(std::string_view text) {
  return tp::domain::InstrumentId::parse(text).value();
}

// A MARKET buy of NIFTY (lot 75), one chunk per lot.
SubmitRequest market(std::uint64_t engine_id, std::int64_t quantity) {
  return {.engine_order_id = engine_id,
          .tag = "t" + std::to_string(engine_id),
          .params = {.instrument = id("NFO:NIFTY26NOVFUT"),
                     .product = tp::domain::Product::intraday,
                     .side = Side::buy,
                     .type = tp::domain::OrderType::market,
                     .purpose = tp::domain::Purpose::order,
                     .quantity = Quantity(quantity),
                     .price = std::nullopt,
                     .trigger = std::nullopt},
          .resolved = {.side = Side::buy, .quantity = Quantity(quantity)}};
}

const Decimal kPrice = Decimal::from_scaled(15'000'000);
tp::domain::BucketKey infy() {
  return {
      .account = "AB1234", .instrument = id("NSE:INFY"), .product = tp::domain::Product::intraday};
}

std::string contents(const std::string &path) { return fake::read_file(path).value().value(); }

template <class Event> std::vector<Event> only(const std::vector<BrokerEvent> &events) {
  std::vector<Event> found;
  for (const BrokerEvent &event : events) {
    if (const auto *one = std::get_if<Event>(&event)) {
      found.push_back(*one);
    }
  }
  return found;
}

// Fields as text, joined, so events compare one by one with every field.
template <class T> std::string str(const T &value) {
  if constexpr (std::is_convertible_v<T, std::string_view>) {
    return std::string(std::string_view(value));
  } else {
    using std::to_string; // and the domain enums' to_string
    return std::string(to_string(value));
  }
}
std::string str(Decimal value) { return std::to_string(value.scaled()); }
std::string str(const tp::domain::InstrumentId &value) { return std::string(value.value()); }
std::string str(Quantity value) { return std::to_string(value.units()); }
template <class T> std::string str(const std::optional<T> &value) {
  return value ? str(*value) : "-";
}
template <class... T> std::string join(const T &...field) { return ((str(field) + " ") + ...); }
std::string str(const tp::domain::BucketKey &b) { return join(b.account, b.instrument, b.product); }
std::string str(const OrderTerms &t) { return join(t.quantity, t.price, t.trigger); }
std::string render(const SubmitAccepted &e) { return join(e.engine_order_id, e.broker_order_id); }
std::string render(const SubmitRejected &e) { return join(e.engine_order_id, e.reason); }
std::string render(const ModifyResult &e) { return join(e.action_id, e.accepted, e.reason); }
std::string render(const CancelResult &e) { return join(e.action_id, e.accepted, e.reason); }
std::string render(const OrderUpdate &e) {
  return join(e.tag, e.update.broker_order_id, e.update.status, e.update.filled,
              e.update.reject_reason, str(e.terms), e.provider_ns);
}
std::string render(const BrokerFill &e) {
  return join(e.broker_order_id, e.tag, str(e.bucket), e.fill.broker_fill_id, e.fill.side,
              e.fill.quantity, e.fill.price, e.fill.provider_ns);
}
std::string render(const AccountPosition &e) { return join(str(e.bucket), e.net, e.provider_ns); }
std::string render(const Tick &e) { return join(e.instrument, e.last_price, e.provider_ns); }
// Each event as its kind (variant index) and fields.
std::vector<std::string> rendered(const std::vector<BrokerEvent> &events) {
  std::vector<std::string> out;
  out.reserve(events.size());
  for (const BrokerEvent &event : events) {
    out.push_back(
        join(event.index(), std::visit([](const auto &one) { return render(one); }, event)));
  }
  return out;
}

// Each tick's instrument and price, in order.
std::vector<std::string> prices(const std::vector<Tick> &ticks) {
  std::vector<std::string> out;
  out.reserve(ticks.size());
  for (const Tick &tick : ticks) {
    out.push_back(join(tick.instrument, tick.last_price));
  }
  return out;
}

class FakeStateTest : public tp::test::TempDirTest {
protected:
  ManualClock &clock() { return clock_; }
  [[nodiscard]] std::string path() const { return dir() + "/fake-state.json"; }
  std::unique_ptr<FakeBroker> open(const std::string &file, FakeBroker::Options options = kWalk) {
    auto broker = FakeBroker::open(clock_, "AB1234", options, file);
    EXPECT_TRUE(broker.has_value()) << broker.error();
    return broker.has_value() ? std::move(*broker) : nullptr;
  }

private:
  ManualClock clock_{100};
};

TEST_F(FakeStateTest, CrashBeforeRenameKeepsOldState) {
  ASSERT_TRUE(fake::write_file_atomically(path(), "old"));
  // A crash after part of the next state reached the temp file, before the rename.
  ASSERT_TRUE(fake::write_file_atomically(path() + ".tmp", "ne"));
  EXPECT_EQ(contents(path()), "old");
  ASSERT_TRUE(fake::write_file_atomically(path(), "new")); // replaces the leftover too
  EXPECT_EQ(contents(path()), "new");
  EXPECT_FALSE(std::filesystem::exists(path() + ".tmp"));
  EXPECT_EQ(fake::read_file(dir() + "/none").value(), std::nullopt);
  EXPECT_FALSE(fake::write_file_atomically(dir() + "/no/dir", "x").has_value());
}

TEST_F(FakeStateTest, WriteNeverFollowsATmpSymlinkAndMakesItPrivate) {
  const std::string victim = dir() + "/victim";
  ASSERT_TRUE(fake::write_file_atomically(victim, "keep"));
  std::filesystem::create_symlink(victim, path() + ".tmp");
  ASSERT_TRUE(fake::write_file_atomically(path(), "state"));
  EXPECT_EQ(contents(victim), "keep");
  EXPECT_EQ(contents(path()), "state");
  ASSERT_TRUE(fake::write_file_atomically(path() + ".tmp", "old")); // a leftover .tmp, mode 0644
  std::filesystem::permissions(path() + ".tmp", std::filesystem::perms(0644));
  ASSERT_TRUE(fake::write_file_atomically(path(), "next"));
  EXPECT_EQ(std::filesystem::status(path()).permissions(), std::filesystem::perms(0600));
}

TEST_F(FakeStateTest, WalkSkipsAheadAfterLongGap) {
  FakeBroker broker(clock(), "AB1234", kWalk);
  constexpr std::int64_t kWeek = 7LL * 24 * 3'600 * 1'000'000'000; // a restart a week later
  const auto ticks = only<Tick>(broker.poll(kWeek));
  ASSERT_EQ(ticks.size(), 3U * FakeBroker::kMaxTickBurst); // not the ~6e10 due
  const std::int64_t last = 100 + ((kWeek - 100) / kInterval * kInterval);
  EXPECT_EQ(ticks.back().provider_ns, last);
  EXPECT_EQ(ticks.front().provider_ns, last - ((FakeBroker::kMaxTickBurst - 1) * kInterval));
  EXPECT_EQ(broker.next_deadline(), last + kInterval);
  // The skipped ticks moved no price and drew nothing: the burst is the walk's first
  // kMaxTickBurst ticks, as a broker of the same seed takes them one by one.
  FakeBroker fresh(clock(), "AB1234", kWalk);
  std::vector<Tick> walked;
  for (std::int64_t k = 1; k <= FakeBroker::kMaxTickBurst; ++k) {
    const auto some = only<Tick>(fresh.poll(100 + (k * kInterval)));
    walked.insert(walked.end(), some.begin(), some.end());
  }
  EXPECT_EQ(prices(ticks), prices(walked));
}

TEST_F(FakeStateTest, SubmitCounterPersistedBeforeReturn) {
  auto broker = open(path());
  ASSERT_TRUE(broker);
  broker->submit(market(1, 75));
  broker->cancel({.action_id = 1, .broker_order_id = "F9"});
  // The broker lives on (no poll, nothing destroyed): a crash now would keep the counts.
  ManualClock later{500};
  auto reader = FakeBroker::open(later, "AB1234", kWalk, path());
  ASSERT_TRUE(reader.has_value());
  EXPECT_EQ((*reader)->fake_status().value().received_submits, 1U);
  EXPECT_EQ((*reader)->fake_status().value().received_cancels, 1U);
  EXPECT_EQ((*reader)->received_by_tag("t1"), 1U);
}

TEST_F(FakeStateTest, RefusesAnotherVersionOrCorruptState) {
  for (const auto &[json, error] : std::vector<std::pair<std::string, std::string>>{
           {R"({"version": 2, "later": 1})", "version 2, this build reads 1"},
           {R"({"version": 1, "later": 1})", "unreadable"},
           {R"({"version": 1, "tick_interval_ns": 10000, "prices": [{"instrument": "infy"}]})",
            "invalid instrument infy"},
           {R"({"version": 1, "tick_interval_ns": 10000, "positions": [{"bucket":
               {"instrument": "NSE:INFY", "product": "bogus"}}]})",
            "corrupt: invalid product"},
           {R"({"version": 1, "tick_interval_ns": 10000, "queue": [{"replay": true, "event":
               {"position": {"bucket": {"account": "AB1234", "instrument": "NSE:INFY",
               "product": "intraday"}}}}]})",
            "corrupt: queued position of no bucket"},
           {"{", "unreadable"}}) {
    ASSERT_TRUE(fake::write_file_atomically(path(), json));
    const auto broker = FakeBroker::open(clock(), "AB1234", kWalk, path());
    ASSERT_FALSE(broker.has_value());
    EXPECT_NE(broker.error().find(error), std::string::npos) << broker.error();
  }
}

TEST_F(FakeStateTest, RefusesAnotherWalk) {
  using Options = FakeBroker::Options;
  for (const auto &[saved, given] :
       std::vector<std::pair<Options, Options>>{{kWalk, {}}, {{}, kWalk}}) {
    std::filesystem::remove(path());
    ASSERT_TRUE(open(path(), saved));
    const auto broker = FakeBroker::open(clock(), "AB1234", given, path());
    ASSERT_FALSE(broker.has_value());
    EXPECT_NE(broker.error().find("tick_interval_ns"), std::string::npos) << broker.error();
  }
}

TEST_F(FakeStateTest, ResyncAfterLoadReplaysPositionsWithOriginalProviderNs) {
  auto broker = open(path(), {.ack_latency_ns = 1'000});
  ASSERT_TRUE(broker);
  broker->external_fill(infy(), Side::buy, Quantity(5), kPrice);
  ASSERT_EQ(only<AccountPosition>(broker->poll(1'100)).at(0).provider_ns, 1'101);
  broker.reset();
  ASSERT_TRUE(clock().set(9'000).has_value());
  broker = open(path(), {.ack_latency_ns = 1'000});
  ASSERT_TRUE(broker);
  broker->resync();
  const auto events = broker->poll(9'000);
  // Not assumed last (FaultPlan::deliver_position_before_fill can move it).
  const auto positions = only<AccountPosition>(events);
  ASSERT_EQ(positions.size(), 1U);
  EXPECT_EQ(positions[0].net, Quantity(5));
  EXPECT_EQ(positions[0].provider_ns, 1'101);
  const auto fills = only<BrokerFill>(events);
  ASSERT_EQ(fills.size(), 1U);
  EXPECT_EQ(fills[0].fill.provider_ns, 1'100);
}

// Orders (one filling in chunks, one in flight), an external fill and an account position, walk
// ticks, half polled.
void trade(FakeBroker &broker) {
  broker.set_price(id("NFO:NIFTY26NOVFUT"), Decimal::from_scaled(240'000'000));
  broker.submit(market(1, 225)); // chunks due 1100, 2100, 3100
  broker.faults().lose_next_ack = true;
  broker.submit(market(2, 75));
  broker.external_fill(infy(), Side::buy, Quantity(5), kPrice);
  broker.set_account_position(infy(), Quantity(10));
  broker.faults().reject_next = true; // armed, saved with the next change
  ASSERT_FALSE(broker.poll(2'100).empty());
}

TEST_F(FakeStateTest, StateSurvivesRebuildFromFile) {
  const std::string twin_path = dir() + "/twin.json";
  auto twin = open(twin_path); // never stopped
  auto broker = open(path());
  ASSERT_TRUE(twin && broker);
  trade(*twin);
  trade(*broker);
  broker.reset(); // the process stops
  broker = open(path());
  ASSERT_TRUE(broker);
  EXPECT_EQ(contents(path()), contents(twin_path)); // the whole state, as saved
  EXPECT_EQ(broker->fake_status().value().received_submits, 2U);
  EXPECT_EQ(broker->received_by_tag("t2"), 1U);
  EXPECT_TRUE(broker->faults().reject_next);
  EXPECT_EQ(broker->next_deadline(), 3'100); // the last chunk, in flight
  ASSERT_TRUE(clock().set(25'000).has_value());
  broker->resync();
  twin->resync();
  const auto events = broker->poll(25'000);
  EXPECT_EQ(rendered(events), rendered(twin->poll(25'000)));
  EXPECT_EQ(only<BrokerFill>(events).size(), 1U + 2U + 1U + 1U); // F1-3, then replays of 2, 1, 1
  EXPECT_EQ(only<Tick>(events).size(), 3U * 2U);                 // at 10'100 and 20'100
  EXPECT_EQ(contents(path()), contents(twin_path));              // rng, prices, book, account
}
// What is in flight when the process stops, one restart each.
void move(FakeBroker &broker, ManualClock & /*clock*/) { // a price and a cancel, then walk ticks
  broker.set_price(id("NSE:INFY"), Decimal::from_scaled(14'000'000));
  broker.cancel({.action_id = 1, .broker_order_id = "F9"});
  ASSERT_EQ(broker.poll(10'100).size(), 1U + 3U); // the cancel's answer, a tick each
}
void answers(FakeBroker &broker, ManualClock & /*clock*/) { // every answer kind, unanswered
  SubmitRequest resting = market(1, 75);                    // a LIMIT buy far below the price
  resting.params.type = tp::domain::OrderType::limit;
  resting.params.price = kPrice;
  broker.submit(resting);
  ASSERT_EQ(broker.poll(1'100).size(), 2U); // accepted, working
  broker.modify({.action_id = 1, .broker_order_id = "F1", .terms = {.price = kPrice}});
  broker.cancel({.action_id = 2, .broker_order_id = "F1"});
  broker.cancel({.action_id = 3, .broker_order_id = "F9"}); // unknown order
  resting.params.instrument = id("NSE:WIPRO");              // rejected
  broker.submit(resting);
  broker.set_account_position(infy(), Quantity(10)); // not yet due either
}
void resynced(FakeBroker &broker, ManualClock & /*clock*/) { // lost and replayed events queued
  broker.submit(market(1, 150));                             // FILLED due at 2100
  broker.external_fill(infy(), Side::buy, Quantity(5), kPrice);
  broker.faults().stale_update_after_terminal = true; // pending too
  ASSERT_FALSE(broker.poll(1'100).empty());
  broker.resync();
}
void ticks_due(FakeBroker &broker, ManualClock &clock) {
  ASSERT_TRUE(clock.set(20'100).has_value());
  broker.set_price(id("NSE:INFY"), kPrice); // queues the ticks at 10'100 and 20'100
}

TEST_F(FakeStateTest, RestartGoesOnEventByEvent) {
  using Before = void (*)(FakeBroker &, ManualClock &);
  for (const auto &[name, before] : std::vector<std::pair<std::string, Before>>{
           {"market", move}, {"answers", answers}, {"resync", resynced}, {"ticks", ticks_due}}) {
    SCOPED_TRACE(name);
    const std::string file = dir() + "/" + name + ".json";
    ManualClock twin_clock{100};
    ManualClock clock{100};
    auto twin = FakeBroker::open(twin_clock, "AB1234", kWalk, file + ".twin"); // never stopped
    auto broker = FakeBroker::open(clock, "AB1234", kWalk, file);
    ASSERT_TRUE(twin.has_value() && broker.has_value());
    before(**twin, twin_clock);
    before(**broker, clock);
    broker->reset(); // the process stops
    broker = FakeBroker::open(clock, "AB1234", kWalk, file);
    ASSERT_TRUE(broker.has_value());
    EXPECT_EQ(rendered((*broker)->poll(30'000)), rendered((*twin)->poll(30'000)));
    EXPECT_EQ(contents(file), contents(file + ".twin"));
  }
}

TEST_F(FakeStateTest, EveryFaultSurvivesRestart) {
  const auto text = [](const fake::FaultPlan &p) {
    return join(p.lose_next_ack, p.reject_next, p.lose_next_cancel_ack, p.lose_next_modify_ack,
                p.duplicate_next_events, p.delay_ns, p.deliver_fill_before_ack,
                p.stale_update_after_terminal, p.deliver_position_before_fill, p.fill_during_cancel,
                p.overfill_next, p.resync_without_positions);
  };
  fake::FaultPlan armed{.duplicate_next_events = 3, .delay_ns = 7, .overfill_next = 5};
  for (bool *flag : {&armed.lose_next_ack, &armed.reject_next, &armed.lose_next_cancel_ack,
                     &armed.lose_next_modify_ack, &armed.deliver_fill_before_ack,
                     &armed.stale_update_after_terminal, &armed.deliver_position_before_fill,
                     &armed.fill_during_cancel, &armed.resync_without_positions}) {
    *flag = true;
  }
  auto broker = open(path());
  ASSERT_TRUE(broker);
  broker->faults() = armed;
  broker->set_price(id("NSE:INFY"), kPrice); // a change: saves the faults with it
  broker.reset();
  broker = open(path());
  ASSERT_TRUE(broker);
  EXPECT_EQ(text(broker->faults()), text(armed));
}
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace
