#pragma once

#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/adapters/fake/fake_faults.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace tp::adapters::fake {

// A deterministic in-memory broker (ADR-0004, IMPL-242). Time comes only from the injected Clock
// (read on each request, set_price and resync) and from poll's now_ns. Every request is answered
// ack_latency_ns after the fake's time (the latest Clock read or poll time it has seen) when it is
// received; answers due at the same time keep their scheduling order. So poll moves the fake's
// time: after poll(INT64_MAX) every later answer is due then. Drain only to the time needed.
// FaultPlan::delay_ns (fake_faults.hpp) delays answers further, never out of order per order.
//
// Outcomes are decided when something happens (a request is received, or set_price moves a price)
// and only their notifications are delayed, by ack_latency_ns from that moment. So a set_price
// between a submit and its ack does not change a fill already decided, and an order's fills are
// never due before its WORKING update. Fills are at most fill_chunk_lots lots each (0: the whole
// order at once): an order decided to fill queues every chunk then, chunk k due ack_latency_ns *
// (k - 1) after the first, and a later cancel withdraws the chunks due after its answer. The book
// holds each order's decision state and what poll has returned, for resync.
//
// The market (fake_market.cpp): a fake last price per instrument, moved by set_price and, if
// tick_interval_ns > 0, by a seeded tick walk. The walk starts at construction with every
// instrument priced (INFY 1500, TCS 3500, NIFTY 24000) and ticks every tick_interval_ns from the
// Clock's now then: each tick moves each priced instrument, in InstrumentId order, by -1, 0 or +1
// tick size (splitmix64(seed) mod 3; +1 where -1 would reach 0), queues a Tick due then
// (provider_ns the tick time) and acts as a set_price at that time. resync replays no Tick. poll
// produces every tick up to now_ns, but at most kMaxTickBurst at once: after a longer gap (a
// restart from a state file, a stalled loop) the walk skips ahead on its grid to the last
// kMaxTickBurst ticks due, and the ticks skipped move no price and draw nothing from the rng.
//
// Durable (IMPL-244, --fake-state): a FakeBroker made by open() is bound to a state file and saves
// its whole state there (state below, from resync's comment) atomically on every change, before
// the call that made it returns; poll saves when something was due. Options and the account are
// given again by open().
// FaultPlan edits through faults() are saved with the next change.
class FakeBroker final : public BrokerAdapter {
public:
  // Negative values count as 0.
  struct Options {
    std::int64_t ack_latency_ns = 0;
    std::int64_t fill_chunk_lots = 0;
    std::int64_t tick_interval_ns = 0; // the walk's interval; 0: no walk
    std::uint64_t seed = 0;            // the walk's splitmix64 state
  };
  static constexpr std::int64_t kMaxTickBurst = 1'000; // walk ticks per observed time, at most
  // account: the BucketKey::account of the fills. clock must outlive the broker. Keeps no file.
  FakeBroker(Clock &clock, std::string account, Options options) noexcept;
  // A broker bound to state_path: the state saved there if the file exists, else a new one as the
  // constructor makes it, saved at once. Error (do not start): the file cannot be read or saved,
  // is corrupt, or holds another schema version.
  [[nodiscard]] static std::expected<std::unique_ptr<FakeBroker>, std::string>
  open(Clock &clock, std::string account, Options options, std::string state_path);

  [[nodiscard]] std::string_view broker() const noexcept override { return "fake"; }
  // Every submit gets broker order id "F<n>" (n from 1 in receive order). Definitive rejections:
  // unknown instrument, terms that fail domain::validate with the resolved quantity, or a MARKET
  // order with no fake price set ("no fake price"); SubmitRejected then a REJECTED OrderUpdate.
  // Otherwise SubmitAccepted then a WORKING OrderUpdate. A MARKET order then fills at the fake
  // price, its first chunk due with the ack. A LIMIT order fills at its limit price once the fake
  // price crosses it (buy: price <= limit, sell: price >= limit, by the resolved side), at receive
  // or at a later set_price. Each chunk is a BrokerFill (fill id "F<n>-<k>", k from 1, provider_ns
  // its due time) then a PARTIALLY_FILLED OrderUpdate, or FILLED for the last, with the cumulative
  // filled. SL and SL-M orders stay WORKING (no trigger logic) until cancelled.
  void submit(const SubmitRequest &request) noexcept override;
  // Accepted while the order is open at the answer (as for cancel) and its terms (absent:
  // unchanged) pass domain::validate. A filling order keeps its fill price, so a price or trigger
  // change is refused ("order is filling"), as is a quantity below what its chunks due by the
  // answer fill ("quantity below filled"). If accepted, its chunks due after the answer are
  // withdrawn as for cancel; then ModifyResult and an OrderUpdate with the new terms: WORKING if
  // nothing is filled, FILLED if the new quantity is what is filled, else PARTIALLY_FILLED. A
  // filling order's rest is queued again as chunks from the answer on; a working order fills if
  // the fake price crosses it, decided at receive. Other reasons: "unknown order", "order is not
  // open", "invalid order terms".
  void modify(const ModifyRequest &request) noexcept override;
  // Accepted while the order is open at the answer: working, or filling with a chunk due after the
  // answer. Those chunks are withdrawn; CancelResult then a CANCELLED OrderUpdate whose filled is
  // what the kept chunks fill (due at or before it, so filled is never more than poll delivered).
  // Otherwise a CancelResult with reason "unknown order" or "order is not open".
  void cancel(const CancelRequest &request) noexcept override;
  // After every event of each due time, an AccountPosition per bucket that due time touches (by a
  // returned fill, ours or external, not a replay; a set_account_position; a resync position), in
  // BucketKey order: as at the end of that due time, the net set_account_position last set plus
  // every fill poll has returned for it since (buys add, sells subtract). So at most one per bucket
  // per due time. Each fill or set sets the bucket's provider_ns to 1 ns after its due time or
  // after the previous one, whichever is later, so it strictly increases. The account moves on
  // delivery only: a chunk withdrawn by cancel or modify is never returned and never counted.
  // FaultPlan::deliver_position_before_fill moves one position earlier (then a resync replay due
  // with it has no position after it). k changes of a bucket at T push its provider_ns to T+k.
  // An event a FaultPlan loses is recorded in the book as returned but left out (fake_faults.hpp).
  [[nodiscard]] std::vector<BrokerEvent> poll(std::int64_t now_ns) noexcept override;
  // Queues, due at the fake's time, each order's returned fills and then its latest returned
  // OrderUpdate, in broker order and with their original provider_ns (rejected orders included),
  // then the returned external fills, then (unless FaultPlan::resync_without_positions) an
  // AccountPosition per bucket poll has returned one for, which poll returns as that bucket's
  // position after the due time, as for a fill (the latest, counting every fill due then). Only
  // what poll already returned is replayed (a replayed fill moves no position); answers in flight,
  // chunks included, stay queued as they are (those already due come before the replay), so
  // durable fake state (IMPL-244 --fake-state) is that queue, in order, plus each order's decision
  // state.
  // The fake's time, the walk's rng state, next tick time and prices, the latest position per
  // bucket, the returned external fills, the external fill count and the FaultPlan are durable
  // state too.
  void resync() noexcept override;
  [[nodiscard]] std::optional<std::int64_t> next_deadline() const noexcept override;
  // NSE:INFY (tick 0.05, lot 1), NSE:TCS (tick 0.05, lot 1), NFO:NIFTY26NOVFUT (tick 0.1, lot 75),
  // NSE:M&M (tick 0.05, lot 1; no price until set_price: not in the tick walk).
  [[nodiscard]] std::optional<domain::InstrumentSpec>
  instrument_spec(const domain::InstrumentId &id) const noexcept override;
  [[nodiscard]] std::optional<FakeStatus> fake_status() const noexcept override { return status_; }
  [[nodiscard]] std::uint64_t received_by_tag(std::string_view tag) const noexcept;
  // The fake last price: MARKET orders of this instrument fill at it from the next submit on, and
  // the resting LIMIT orders it crosses (accepted, not yet filled) fill, in broker order. Used as
  // given: the caller sets a positive multiple of the tick. Sends no Tick.
  void set_price(const domain::InstrumentId &id, domain::Decimal price) noexcept;
  // A fill not of ours (no tag, broker order id "X<n>", fill id "X<n>-1", n from 1), as a trade
  // placed outside the platform: decided now, due ack_latency_ns after the fake's time (no
  // FaultPlan delay), provider_ns its due time. Counted in the account when returned, like ours,
  // and replayed by resync. Used as given (any account, a positive quantity).
  void external_fill(const domain::BucketKey &bucket, domain::Side side, domain::Quantity quantity,
                     domain::Decimal price) noexcept;
  // Sets the bucket's account net (pre-existing holdings, or a change made outside the platform)
  // when due, ack_latency_ns after the fake's time: the AccountPosition then is net plus what
  // fills due with it add after it. No event of its own; resync replays it as the latest.
  void set_account_position(const domain::BucketKey &bucket, domain::Quantity net) noexcept;
  // The faults to inject (none by default).
  [[nodiscard]] FaultPlan &faults() noexcept { return faults_; }

private:
  enum class Stage : std::uint8_t {
    working, // accepted, fill not decided
    filling, // fill decided and its chunks queued (none left once fully decided)
    closed,  // rejected or cancelled
  };
  // One broker order ("F<n>" is book_[n - 1]).
  struct Order {
    // Decision: the request with its current terms, the fills decided (queued or returned) and,
    // once filling, their price.
    SubmitRequest request;
    Stage stage = Stage::working;
    // NOLINTBEGIN(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
    domain::Quantity decided{};
    std::uint64_t fills = 0;
    domain::Decimal price{};
    std::int64_t answered = 0; // when its latest request (submit, modify or cancel) is answered
    // What poll has returned for it.
    std::optional<OrderUpdate> last_returned{};
    std::vector<BrokerFill> returned_fills{};
    // NOLINTEND(readability-redundant-member-init)
  };
  struct Queued {
    BrokerEvent event;
    // book_ index to record it in when returned; none for replays and what is not an order's.
    std::optional<std::size_t> order;
    // Recorded when due but never returned in place: lost by a FaultPlan, or an AccountPosition
    // (set_account_position, resync), whose bucket's position poll returns after the due time.
    bool lost = false;
    // A copy of an event poll returned before (resync's replays, the stale update): recorded
    // nowhere and moves no position. Otherwise a fill (ours or external) is live and counted in
    // the account, and an AccountPosition is a set_account_position.
    bool replay = false;
  };
  using Queue = std::multimap<std::int64_t, Queued>; // by due time, then by scheduling order
  Queue::iterator queue(std::int64_t due_ns, BrokerEvent event,
                        std::optional<std::size_t> order = {}, bool lost = false);
  // When a request received now is answered: ack_latency_ns after the fake's time, plus the
  // FaultPlan delay; for book_[order], no earlier than its last answer, and recorded as answered.
  std::int64_t answer_due(std::optional<std::size_t> order = {});
  [[nodiscard]] OrderUpdate update(std::size_t order, domain::OrderStatus status,
                                   std::int64_t due_ns) const;
  // The lot size of book_[order]'s instrument.
  [[nodiscard]] domain::Quantity lot(std::size_t order) const;
  // The book index of broker order id "F<n>", if there is one.
  [[nodiscard]] std::optional<std::size_t> order_index(std::string_view id) const noexcept;
  // Decides and queues a chunk of `size` units of a filling book_[order], due at due_ns.
  void queue_fill(std::size_t order, std::int64_t due_ns, domain::Quantity size);
  // Decides and queues every remaining chunk of a filling book_[order]: the first due at due_ns,
  // then one per ack_latency_ns.
  void fill_all(std::size_t order, std::int64_t due_ns);
  // What book_[order] has decided once its chunks due after due_ns are withdrawn; with apply, they
  // are withdrawn from the queue and the decision.
  domain::Quantity withdraw(std::size_t order, std::int64_t due_ns, bool apply);
  // Starts filling book_[order], due at due_ns, if it is a working MARKET or LIMIT order that
  // price fills (MARKET at price, LIMIT at its limit).
  void cross(std::size_t order, domain::Decimal price, std::int64_t due_ns);
  // The market (fake_market.cpp). With the walk on, prices every instrument and sets the next tick.
  void start_market();
  // Durable state (fake_state.cpp). save writes it to path_; persist saves if bound to a file and
  // aborts if it cannot (a durable fake that lost its state would make restart tests lie).
  [[nodiscard]] std::expected<void, std::string> save() const;
  [[nodiscard]] std::expected<void, std::string> load_state(const std::string &json);
  void persist() noexcept;
  struct Persist { // as a unique_ptr deleter: persists when a call that changes the state returns
    void operator()(FakeBroker *broker) const noexcept { broker->persist(); }
  };
  using Saving = std::unique_ptr<FakeBroker, Persist>;
  // Moves the fake's time to t if later and takes the walk's ticks due by then. Returns that time.
  std::int64_t observe(std::int64_t t);
  // Sets the fake price at decided_ns and fills the resting orders it crosses, as set_price.
  void move_price(const domain::InstrumentId &id, domain::Decimal price, std::int64_t decided_ns);
  // Records what poll returns at it in the book and the account; touched gets its bucket.
  void record(Queue::iterator it, std::set<domain::BucketKey> &touched);
  // Counts a returned fill in its bucket's position.
  void account(const BrokerFill &fill);
  // The bucket's position, its provider_ns moved past due_ns and its previous provider_ns.
  AccountPosition &position(const domain::BucketKey &bucket, std::int64_t due_ns);

  Clock *clock_;
  std::string account_;
  std::int64_t ack_latency_ns_;
  std::int64_t fill_chunk_lots_;
  std::int64_t tick_interval_ns_; // 0: no walk
  std::uint64_t rng_;
  std::int64_t now_;                      // the fake's time
  std::optional<std::int64_t> next_tick_; // none: no walk (or no more ticks)
  FakeStatus status_;
  FaultPlan faults_;
  std::map<std::string, std::uint64_t, std::less<>> by_tag_;
  std::map<domain::InstrumentId, domain::Decimal> prices_;
  std::vector<Order> book_;
  Queue queue_;
  std::map<domain::BucketKey, AccountPosition> positions_; // the latest returned, per bucket
  std::vector<BrokerFill> external_fills_;                 // returned, for resync
  std::uint64_t externals_ = 0;                            // external fills made
  std::string path_;                                       // the state file; empty: none
};

} // namespace tp::adapters::fake
