#pragma once

#include "order_fixture.hpp"
#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/adapters/fake/fake_broker.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_cap.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/event_sink.hpp"
#include "tp/engine/fault_hook.hpp"
#include "tp/engine/journal.hpp"
#include "tp/store/db.hpp"
#include "tp/testing/temp_dir.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <functional>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace tp::engine {

// Engine state the paths that set or read it do not exist yet for (square-off IMPL-236).
struct EngineTestAccess {
  static const std::optional<Operation> &running(const Engine &engine) { return engine.running_; }
  static const domain::Order &order(const Engine &engine, std::uint64_t engine_order_id) {
    return engine.orders_.at(engine_order_id);
  }
  static domain::Quantity platform_net(const Engine &engine, const domain::BucketKey &bucket) {
    const auto found = engine.buckets_.find(bucket);
    return found == engine.buckets_.end() ? domain::Quantity{} : found->second.platform_net;
  }
  static bool ambiguous(const Engine &engine, const domain::BucketKey &bucket) {
    const auto found = engine.buckets_.find(bucket);
    return found != engine.buckets_.end() && found->second.ambiguous;
  }
  static std::optional<domain::Quantity> broker_net(const Engine &engine,
                                                    const domain::BucketKey &bucket) {
    const auto found = engine.reported_.find(bucket); // the latest, fresh or not
    return found == engine.reported_.end() ? std::nullopt : found->second.net;
  }
  // The bucket must have been reported.
  static std::int64_t position_ns(const Engine &engine, const domain::BucketKey &bucket) {
    return engine.reported_.at(bucket).position_ns; // of the latest broker position
  }
  static bool settled(const Engine &engine, const domain::BucketKey &bucket) {
    return engine.settled(bucket);
  }
  static void set_last_tick(Engine &engine, const domain::InstrumentId &instrument,
                            const domain::Decimal &price, std::int64_t provider_ns) {
    engine.last_tick_.insert_or_assign(
        instrument, Engine::LastTick{.price = price, .provider_ns = provider_ns});
  }
};

} // namespace tp::engine

namespace tp::engine::test {

// NOLINTBEGIN(bugprone-unchecked-optional-access): literals, and members set in SetUp
inline domain::InstrumentId id(std::string_view text) {
  return domain::InstrumentId::parse(text).value();
}
inline domain::Decimal dec(std::string_view text) { return domain::Decimal::parse(text).value(); }
// Strategy s1: limit buy 100 NSE:INFY intraday at 1400, purpose order: it rests, as the fake's
// walk starts INFY at 1500 (a price of 1500 fills at once). Another quantity if given.
inline SubmitCommand buy_infy(std::string_view key = "k1", std::int64_t quantity = 100) {
  SubmitCommand buy{.scope = "s1",
                    .request_key = std::string{key},
                    .params = domain::test::order_in(domain::OrderStatus::pending_submit).params,
                    .deployment_id = "d1"};
  buy.params.price = dec("1400");
  buy.params.quantity = domain::Quantity(quantity);
  return buy;
}
inline std::optional<domain::RejectCode> code(const std::optional<Rejection> &refused) {
  return refused ? std::optional{refused->code} : std::nullopt;
}
template <typename T>
std::optional<domain::RejectCode> code(const std::expected<T, Rejection> &result) {
  return result ? std::nullopt : std::optional{result.error().code};
}
// The first column of sql's first row as text, "" when there is none.
inline std::string query(store::Db &db, const std::string &sql) {
  auto stmt = db.prepare(sql);
  return stmt && stmt->step().value_or(false) ? std::string{stmt->text(0)} : "";
}

// Keeps what it is told; the observer (if set) is called with the kind of each order, fill and
// position event as it comes.
class RecordingSink final : public EventSink {
public:
  void on_order(const domain::Order &order) override {
    orders_.push_back(order);
    observe("order");
  }
  void on_fill(const domain::Order & /*order*/, const domain::Fill &fill) override {
    fills_.push_back(fill);
    observe("fill");
  }
  void on_position(const domain::BucketKey & /*bucket*/, domain::Quantity net) override {
    positions_.push_back(net.units());
    observe("position");
  }
  void on_fill_error(const adapters::BrokerFill &fill, std::string_view kind) override {
    errors_.push_back(std::format("{} {}", kind, fill.fill.broker_fill_id));
  }
  void on_ambiguous(const AmbiguousBucket &bucket) override {
    ambiguous_.push_back(std::format("{} {}", bucket.bucket.instrument.value(), bucket.reason));
  }
  void on_tick(const adapters::Tick &tick) override { ticks_.push_back(tick); }
  void on_algo_stopped(const Deployment &deployment) override { stopped_.push_back(deployment); }
  [[nodiscard]] const std::vector<adapters::Tick> &ticks() const { return ticks_; }
  [[nodiscard]] const std::vector<domain::Order> &orders() const { return orders_; }
  [[nodiscard]] const std::vector<Deployment> &stopped() const { return stopped_; }
  [[nodiscard]] const std::vector<domain::Fill> &fills() const { return fills_; }
  [[nodiscard]] const std::vector<std::int64_t> &positions() const { return positions_; }
  [[nodiscard]] const std::vector<std::string> &errors() const { return errors_; } // kind, fill id
  // instrument, reason
  [[nodiscard]] const std::vector<std::string> &ambiguous() const { return ambiguous_; }
  void observe(std::function<void(std::string_view)> observer) { observer_ = std::move(observer); }

private:
  void observe(std::string_view kind) const {
    if (observer_) {
      observer_(kind);
    }
  }
  std::function<void(std::string_view)> observer_;
  std::vector<adapters::Tick> ticks_;
  std::vector<domain::Order> orders_;
  std::vector<domain::Fill> fills_;
  std::vector<std::int64_t> positions_;
  std::vector<std::string> errors_;
  std::vector<std::string> ambiguous_;
  std::vector<Deployment> stopped_;
};

// The fake broker; at each submit it notes whether that order's PENDING_SUBMIT intent was
// already committed (no open transaction, and the row there).
class SpyAdapter final : public adapters::BrokerAdapter {
public:
  SpyAdapter(adapters::BrokerAdapter &inner, store::Db &db) : inner_(&inner), db_(&db) {}
  [[nodiscard]] std::string_view broker() const noexcept override { return inner_->broker(); }
  void submit(const adapters::SubmitRequest &request) noexcept override {
    committed_.push_back(db_->autocommit() &&
                         query(*db_, "SELECT status FROM orders WHERE id = " +
                                         std::to_string(request.engine_order_id)) ==
                             "pending_submit");
    inner_->submit(request);
  }
  void modify(const adapters::ModifyRequest &request) noexcept override { inner_->modify(request); }
  void cancel(const adapters::CancelRequest &request) noexcept override { inner_->cancel(request); }
  [[nodiscard]] std::vector<adapters::BrokerEvent> poll(std::int64_t now_ns) noexcept override {
    std::vector<adapters::BrokerEvent> events = inner_->poll(now_ns);
    events.insert(events.end(), injected_.begin(), injected_.end());
    injected_.clear();
    for (adapters::BrokerEvent &event : events) { // as a broker that does not echo tags
      if (auto *update = std::get_if<adapters::OrderUpdate>(&event);
          update != nullptr && untagged_) {
        update->tag.reset();
      } else if (auto *fill = std::get_if<adapters::BrokerFill>(&event);
                 fill != nullptr && untagged_) {
        fill->tag.reset();
      }
    }
    return events;
  }
  void resync() noexcept override { inner_->resync(); }
  [[nodiscard]] std::optional<std::int64_t> next_deadline() const noexcept override {
    return inner_->next_deadline();
  }
  [[nodiscard]] std::optional<domain::InstrumentSpec>
  instrument_spec(const domain::InstrumentId &instrument) const noexcept override {
    return inner_->instrument_spec(instrument);
  }
  [[nodiscard]] std::optional<adapters::FakeStatus> fake_status() const noexcept override {
    return inner_->fake_status();
  }
  [[nodiscard]] const std::vector<bool> &committed() const { return committed_; }
  void untag() { untagged_ = true; } // from now on, events come without their tag
  // The next poll returns event after the broker's own.
  void inject(adapters::BrokerEvent event) { injected_.push_back(std::move(event)); }

private:
  std::vector<adapters::BrokerEvent> injected_;
  bool untagged_ = false;
  adapters::BrokerAdapter *inner_;
  store::Db *db_;
  std::vector<bool> committed_;
};

// An Engine over a fresh journal and the fake broker (account AB1234, latency 1 µs, the tick walk
// of seed 42 every 10 µs from 100 ns) behind a SpyAdapter, with a cap of 100 units and value
// 10000000 and a dispatch deadline of 1 ms by default. Deployment d1 is recorded ACTIVE.
class EngineTest : public tp::test::TempDirTest {
protected:
  void SetUp() override {
    TempDirTest::SetUp();
    if (HasFatalFailure()) {
      return;
    }
    open_journal();
    auto tx = journal_->begin().value();
    ASSERT_TRUE(journal_->set_deployment_state("d1", DeploymentState::active, "", 0));
    ASSERT_TRUE(std::move(tx).commit());
    start({.max_quantity = domain::Quantity(100), .max_value = dec("10000000")});
  }
  void open_journal() {
    db_.emplace(store::Db::open(dir() + "/engine.db").value());
    journal_.emplace(Journal::open(*db_).value());
    spy_.emplace(fake_, *db_);
  }
  // A (re)start over the same journal and fake, which recovers from them.
  void start(const domain::OrderCap &cap) {
    cap_ = cap;
    engine_.reset();
    engine_.emplace(
        Engine::open(
            {.account = "AB1234", .cap = cap, .dispatch_deadline_ns = 1'000'000, .fault = &fault_},
            *journal_, *spy_, clock_, sink_)
            .value());
  }
  // The refusal replied at once, or nullopt when the order was accepted and sent. Replies go to
  // replies(): the engine keeps an accepted order's reply until the broker answers.
  std::optional<Rejection> submit(const SubmitCommand &command) {
    const std::size_t before = replies_.size();
    engine_->submit(command, [this](const SubmitResult &result) { replies_.push_back(result); });
    if (replies_.size() == before) {
      return std::nullopt;
    }
    const SubmitResult &result = replies_.back();
    EXPECT_FALSE(result.has_value()) << "accepted orders wait for the broker";
    return result ? Rejection{} : result.error();
  }
  // Submits buy (order 1 if first): WORKING (broker order id F1) at clock 2000.
  void working(const SubmitCommand &buy = buy_infy()) {
    ASSERT_EQ(submit(buy), std::nullopt);
    engine().tick(1'100);
    ASSERT_TRUE(clock().set(2'000));
  }
  OrderResult cancel(std::string_view scope = "s1", std::uint64_t id = 1) {
    return engine().cancel(
        {.scope = std::string{scope}, .engine_order_id = id, .deployment_id = "d1"});
  }
  std::string query(const std::string &sql) { return test::query(*db_, sql); }
  std::string kinds() { return query("SELECT group_concat(kind, ' ') FROM events"); }
  std::string events() {
    return query("SELECT group_concat(kind || ' ' || detail, ', ') FROM events");
  }
  std::string buckets() { // the ambiguous ones as marked: instrument, reason, since_ns
    return query("SELECT group_concat(instrument || ' ' || reason || ' ' || since_ns, ', ') "
                 "FROM buckets WHERE ambiguous = 1");
  }
  // run must crash at point: callers check HasFatalFailure(), as a miss leaves the hook armed.
  template <typename Run> void crash(FaultPoint point, Run run) {
    fault().arm(point);
    ASSERT_THROW(run(), SimulatedCrash);
  }
  // buy_infy at 1500: fills at once (all 100, fill id F1-1), as the fake's price is 1500.
  static SubmitCommand crossing() {
    SubmitCommand buy = buy_infy();
    buy.params.price = dec("1500");
    return buy;
  }
  // A close sell of NSE:INFY intraday at price: of quantity, or the full position if none.
  static SubmitCommand close_sell(std::string_view key, std::optional<std::int64_t> quantity,
                                  domain::Decimal price = dec("1500")) {
    SubmitCommand sell = buy_infy(key);
    sell.params.side = domain::Side::sell;
    sell.params.purpose = domain::Purpose::close;
    sell.params.price = price;
    sell.params.quantity = quantity ? std::optional{domain::Quantity(*quantity)} : std::nullopt;
    return sell;
  }
  static domain::BucketKey bucket(std::string_view instrument) {
    return {
        .account = "AB1234", .instrument = id(instrument), .product = domain::Product::intraday};
  }
  // Records a FILLED limit order "seed-<n>" (broker order id S<n>) of quantity in the intraday
  // bucket, one fill "S<n>-<k>" per entry of fills, overfill flagged past quantity; no restart.
  void record_filled(std::string_view instrument, domain::Side side, std::int64_t quantity,
                     const std::vector<std::int64_t> &fills) {
    domain::Order order = domain::test::order_in(domain::OrderStatus::filled);
    const std::string seed = std::to_string(++seeds_);
    order.request_key = domain::RequestKey::parse("seed-" + seed).value();
    order.params.instrument = id(instrument);
    order.params.side = side;
    order.params.quantity = domain::Quantity(quantity);
    order.resolved = {.side = side, .quantity = domain::Quantity(quantity)};
    order.broker_order_id = "S" + seed;
    auto tx = journal_->begin().value();
    order.engine_order_id =
        std::get<std::uint64_t>(journal_->insert_order_intent("AB1234", order).value());
    ASSERT_TRUE(journal_->update_order(order));
    std::int64_t filled = 0;
    for (const std::int64_t fill : fills) {
      filled += fill;
      const FillRecord record{.broker = "fake",
                              .engine_order_id = order.engine_order_id,
                              .broker_order_id = order.broker_order_id,
                              .bucket = bucket(instrument),
                              .fill = {.broker_fill_id = std::format("S{}-{}", seed, filled),
                                       .side = side,
                                       .quantity = domain::Quantity(fill),
                                       .price = dec("1500"),
                                       .provider_ns = 1},
                              .overfill = filled > quantity};
      ASSERT_EQ(journal_->insert_fill(record), FillInsert::inserted);
    }
    ASSERT_TRUE(std::move(tx).commit());
  }
  // Fill id of order 1 (broker order id F1): buy quantity NSE:INFY intraday at price, with its tag.
  adapters::BrokerFill fill_of_1(std::string fill_id = "F1-1", std::int64_t quantity = 40,
                                 std::string_view price = "1400") {
    return {.broker_order_id = "F1",
            .tag = journal_->tag(1),
            .bucket = bucket("NSE:INFY"),
            .fill = {.broker_fill_id = std::move(fill_id),
                     .side = domain::Side::buy,
                     .quantity = domain::Quantity(quantity),
                     .price = dec(price),
                     .provider_ns = 1'000}};
  }
  // An update of order id reporting filled and terms, at provider_ns, by broker order id broker_id.
  void update_of(std::uint64_t id, domain::OrderStatus status, std::int64_t filled,
                 std::int64_t provider_ns, std::string broker_id, domain::OrderTerms terms = {}) {
    spy().inject(adapters::OrderUpdate{.tag = journal_->tag(id),
                                       .update = {.broker_order_id = std::move(broker_id),
                                                  .status = status,
                                                  .filled = domain::Quantity(filled)},
                                       .terms = terms,
                                       .provider_ns = provider_ns});
  }
  // An update of order 1 (broker order id F1 unless given) reporting filled, at provider 1500.
  void update_1(domain::OrderStatus status, std::int64_t filled, std::string broker_id = "F1") {
    update_of(1, status, filled, 1'500, std::move(broker_id));
  }
  // The broker's net of NSE:INFY at provider_ns.
  static adapters::AccountPosition position(std::int64_t net, std::int64_t provider_ns) {
    return {.bucket = bucket("NSE:INFY"), .net = domain::Quantity(net), .provider_ns = provider_ns};
  }
  void restart() { start(cap_); }
  // After a crash: drops the engine, spy, journal and Db as they are (destructors only roll back,
  // but closing the Db checkpoints the WAL: process-mode tests IMPL-239/255 cover a hot WAL), then
  // reopens the file and recovers, with the same fake and clock.
  void reopen() {
    engine_.reset();
    spy_.reset();
    journal_.reset();
    db_.reset();
    open_journal();
    restart();
  }
  // A platform position of net, recovered by a restart from a filled order.
  void set_net(std::string_view instrument, std::int64_t net) {
    const std::int64_t size = net > 0 ? net : -net;
    record_filled(instrument, net > 0 ? domain::Side::buy : domain::Side::sell, size, {size});
    restart();
  }
  [[nodiscard]] std::uint64_t received() const { return spy_->fake_status()->received_submits; }
  [[nodiscard]] std::uint64_t received_cancels() const {
    return spy_->fake_status()->received_cancels;
  }
  [[nodiscard]] std::uint64_t received_modifies() const {
    return spy_->fake_status()->received_modifies;
  }
  Engine &engine() { return *engine_; }
  adapters::fake::FakeBroker &fake() { return fake_; }
  adapters::ManualClock &clock() { return clock_; }
  RecordingSink &sink() { return sink_; }
  Journal &journal() { return *journal_; }
  SpyAdapter &spy() { return *spy_; }
  [[nodiscard]] const std::vector<SubmitResult> &replies() const { return replies_; }
  store::Db &db() { return *db_; }
  // A TEMP trigger, name, failing each statement `when` matches (as "BEFORE INSERT ON events")
  // with an injected store fault until DROP TRIGGER name.
  [[nodiscard]] store::Result<void> fail(std::string_view name, std::string_view when) {
    return db().exec(std::format(
        "CREATE TEMP TRIGGER {} {} BEGIN SELECT RAISE(ABORT, 'injected store fault'); END", name,
        when));
  }
  FaultHook &fault() { return fault_; }

private:
  adapters::ManualClock clock_{100};
  adapters::fake::FakeBroker fake_{
      clock_, "AB1234", {.ack_latency_ns = 1'000, .tick_interval_ns = 10'000, .seed = 42}};
  RecordingSink sink_;
  FaultHook fault_;
  domain::OrderCap cap_;
  int seeds_ = 0;
  std::vector<SubmitResult> replies_; // declared before engine_, which holds callbacks into it
  std::optional<store::Db> db_;
  std::optional<Journal> journal_;
  std::optional<SpyAdapter> spy_;
  std::optional<Engine> engine_;
};

// EngineTest of a modify of order 1 (strategy s1 of d1), sent at clock 2000 once working().
class ModifyTest : public EngineTest {
protected:
  ModifyReply modify(std::string_view key, std::optional<std::int64_t> quantity,
                     std::optional<std::string_view> price = std::nullopt,
                     std::string_view scope = "s1", std::uint64_t id = 1) {
    return engine().modify(
        {.scope = std::string{scope},
         .request_key = std::string{key},
         .engine_order_id = id,
         .quantity = quantity ? std::optional{domain::Quantity(*quantity)} : std::nullopt,
         .price = price ? std::optional{dec(*price)} : std::nullopt,
         .deployment_id = "d1"});
  }
  void modify_unanswered(std::int64_t quantity, std::string_view key = "m1") { // its answer lost
    fake().faults().lose_next_modify_ack = true;
    ASSERT_TRUE(modify(key, quantity));
  }
  void accept(std::uint64_t action_id = 1) { // the broker's answer: applied
    spy().inject(adapters::ModifyResult{.action_id = action_id, .accepted = true, .reason = {}});
  }
  std::string actions() { // kind, status, new quantity and price, reason
    return query("SELECT group_concat(kind || ' ' || status || ' ' || coalesce(quantity, '-') || "
                 "' ' || coalesce(price, '-') || ' ' || coalesce(reject_reason, '-'), ', ') "
                 "FROM order_actions");
  }
  std::string order() { // status, resolved quantity, current price, modify_pending of order 1
    return query("SELECT status || ' ' || resolved_quantity || ' ' || current_price || ' ' || "
                 "modify_pending FROM orders WHERE id = 1");
  }
};

// EngineTest whose settle ticks with every answer due by then; deployment d1 ACTIVE, the fake
// prices NSE:INFY at 1500.
class SquareOffTest : public EngineTest {
protected:
  void later(std::int64_t by) { // the clock only
    at_ += by;
    ASSERT_TRUE(clock().set(at_));
  }
  void settle(std::int64_t by = 2'000) { // every answer due by then (latency 1 µs) is applied
    later(by);
    engine().tick(at_);
  }
  void long_100() { // a buy of 100 that fills at once
    ASSERT_EQ(submit(crossing()), std::nullopt);
    settle();
  }
  void long_nifty_75() { // NFO:NIFTY26NOVFUT, key n1: fills at once
    SubmitCommand buy = crossing();
    buy.request_key = "n1";
    buy.params.instrument = id("NFO:NIFTY26NOVFUT");
    buy.params.quantity = domain::Quantity(75);
    buy.params.price = dec("25000");
    ASSERT_EQ(submit(buy), std::nullopt);
    settle();
  }
  void target_sell_20() { // order 2 after long_100, rests: above the market
    SubmitCommand sell = buy_infy("t1");
    sell.params.side = domain::Side::sell;
    sell.params.purpose = domain::Purpose::target;
    sell.params.quantity = domain::Quantity(20);
    sell.params.price = dec("1600");
    ASSERT_EQ(submit(sell), std::nullopt);
    settle();
  }
  std::string steps() { // each bucket's instrument, state and detail
    return query("SELECT group_concat(instrument || ' ' || state || ' ' || detail, ', ') "
                 "FROM operation_steps");
  }

private:
  std::int64_t at_ = 100;
};
// NOLINTEND(bugprone-unchecked-optional-access)

} // namespace tp::engine::test
