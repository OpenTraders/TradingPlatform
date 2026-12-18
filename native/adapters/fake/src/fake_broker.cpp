#include "tp/adapters/fake/fake_broker.hpp"

#include "tp/adapters/broker_adapter.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/adapters/fake/fake_faults.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace tp::adapters::fake {
namespace {

using domain::Decimal;
using domain::InstrumentId;
using domain::InstrumentSpec;
using domain::OrderStatus;
using domain::Quantity;

const std::vector<InstrumentSpec> &registry() {
  static const std::vector<InstrumentSpec> specs = [] {
    const auto spec = [](std::string_view id, std::int64_t tick_scaled, std::int64_t lot) {
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access): constant, valid ids
      return InstrumentSpec{.id = InstrumentId::parse(id).value(),
                            .tick_size = Decimal::from_scaled(tick_scaled),
                            .lot_size = Quantity(lot)};
    };
    return std::vector<InstrumentSpec>{spec("NSE:INFY", 500, 1), spec("NSE:TCS", 500, 1),
                                       spec("NFO:NIFTY26NOVFUT", 1000, 75),
                                       spec("NSE:M&M", 500, 1)};
  }();
  return specs;
}

std::string reject_reason(const domain::OrderParams &params,
                          const std::optional<InstrumentSpec> &spec, bool has_price) {
  if (!spec) {
    return "unknown instrument";
  }
  if (!domain::validate(params, *spec)) {
    return "invalid order terms";
  }
  if (params.type == domain::OrderType::market && !has_price) {
    return "no fake price";
  }
  return {};
}

// What an order fills at for fake price `price`: MARKET at it, LIMIT at its limit if crossed, SL
// and SL-M never.
std::optional<Decimal> fill_price(const SubmitRequest &request, Decimal price) {
  const domain::OrderType type = request.params.type;
  if (type != domain::OrderType::market && type != domain::OrderType::limit) {
    return std::nullopt;
  }
  const Decimal limit = request.params.price.value_or(price); // MARKET has no price
  const bool crossed = request.resolved.side == domain::Side::buy ? price <= limit : price >= limit;
  return crossed ? std::optional(limit) : std::nullopt;
}

std::string broker_order_id(std::size_t order) { return "F" + std::to_string(order + 1); }

// A CancelResult or ModifyResult: accepted if reason is empty.
template <class Result> Result result(std::uint64_t action_id, std::string_view reason) {
  return Result{.action_id = action_id, .accepted = reason.empty(), .reason = std::string(reason)};
}

} // namespace

FakeBroker::FakeBroker(Clock &clock, std::string account, Options options) noexcept
    : clock_(&clock), account_(std::move(account)),
      ack_latency_ns_(std::max<std::int64_t>(0, options.ack_latency_ns)),
      fill_chunk_lots_(std::max<std::int64_t>(0, options.fill_chunk_lots)),
      tick_interval_ns_(std::max<std::int64_t>(0, options.tick_interval_ns)), rng_(options.seed),
      now_(clock.now_ns()) {
  start_market();
}

void FakeBroker::submit(const SubmitRequest &request) noexcept {
  const Saving saving(this);
  ++status_.received_submits;
  ++by_tag_[request.tag];
  const std::int64_t due = answer_due();
  const std::size_t order = book_.size();
  Order &entry = book_.emplace_back(Order{.request = request, .answered = due});
  const Quantity quantity = request.resolved.quantity;
  entry.request.params.quantity = quantity; // as placed (an exit may omit it)
  const domain::OrderParams &params = entry.request.params;
  const auto spec = instrument_spec(params.instrument);
  const auto price = prices_.find(params.instrument); // fixed at receive
  const bool lost = std::exchange(faults_.lose_next_ack, false);
  std::string reason = std::exchange(faults_.reject_next, false)
                           ? "injected reject"
                           : reject_reason(params, spec, price != prices_.end());
  const bool rejected = !reason.empty();
  const auto ack =
      queue(due,
            rejected ? BrokerEvent{SubmitRejected{.engine_order_id = request.engine_order_id,
                                                  .reason = std::move(reason)}}
                     : BrokerEvent{SubmitAccepted{.engine_order_id = request.engine_order_id,
                                                  .broker_order_id = broker_order_id(order)}},
            std::nullopt, lost);
  queue(due, update(order, rejected ? OrderStatus::rejected : OrderStatus::working, due), order,
        lost);
  if (rejected) {
    entry.stage = Stage::closed;
    return;
  }
  if (price != prices_.end()) { // always for MARKET (reject_reason)
    cross(order, price->second, due);
  }
  if (std::exchange(faults_.deliver_fill_before_ack, false) && entry.fills > 0) {
    queue_.insert(ack, queue_.extract(std::next(ack, 2))); // the first chunk, after WORKING
  }
}

std::int64_t FakeBroker::answer_due(std::optional<std::size_t> order) {
  const std::int64_t answer = deadline_after(observe(clock_->now_ns()), ack_latency_ns_);
  const std::int64_t due = deadline_after(answer, std::max<std::int64_t>(0, faults_.delay_ns));
  if (!order) {
    return due;
  }
  Order &entry = book_[*order];
  return entry.answered = std::max(due, entry.answered); // in request order per order
}

OrderUpdate FakeBroker::update(std::size_t order, OrderStatus status, std::int64_t due_ns) const {
  const Order &entry = book_[order];
  return OrderUpdate{.tag = entry.request.tag,
                     .update = {.broker_order_id = broker_order_id(order),
                                .status = status,
                                .filled = entry.decided},
                     .terms = {.quantity = entry.request.resolved.quantity,
                               .price = entry.request.params.price,
                               .trigger = entry.request.params.trigger},
                     .provider_ns = due_ns};
}

Quantity FakeBroker::lot(std::size_t order) const {
  // NOLINTNEXTLINE(bugprone-unchecked-optional-access): an accepted order's instrument
  return instrument_spec(book_[order].request.params.instrument)->lot_size;
}

void FakeBroker::queue_fill(std::size_t order, std::int64_t due_ns, Quantity size) {
  Order &entry = book_[order];
  const Quantity quantity = entry.request.resolved.quantity;
  entry.decided = Quantity(entry.decided.units() + size.units());
  ++entry.fills;
  const std::string id = broker_order_id(order);
  const domain::OrderParams &params = entry.request.params;
  queue(due_ns,
        BrokerFill{.broker_order_id = id,
                   .tag = entry.request.tag,
                   .bucket = {.account = account_,
                              .instrument = params.instrument,
                              .product = params.product},
                   .fill = {.broker_fill_id = id + "-" + std::to_string(entry.fills),
                            .side = entry.request.resolved.side,
                            .quantity = size,
                            .price = entry.price,
                            .provider_ns = due_ns}},
        order);
  const bool done = entry.decided >= quantity; // overfill_next: more
  queue(due_ns, update(order, done ? OrderStatus::filled : OrderStatus::partially_filled, due_ns),
        order);
}

void FakeBroker::fill_all(std::size_t order, std::int64_t due_ns) {
  const Order &entry = book_[order];
  const Quantity quantity = entry.request.resolved.quantity;
  const std::int64_t lot_units = lot(order).units();
  std::optional<std::int64_t> last;
  for (; entry.decided < quantity; due_ns = deadline_after(due_ns, ack_latency_ns_)) {
    const std::int64_t left = quantity.units() - entry.decided.units();
    const bool whole = fill_chunk_lots_ == 0 || fill_chunk_lots_ > left / lot_units;
    queue_fill(order, due_ns, Quantity(whole ? left : fill_chunk_lots_ * lot_units));
    last = due_ns;
  }
  if (last.has_value() && faults_.overfill_next > 0) {
    queue_fill(order, *last, Quantity(std::exchange(faults_.overfill_next, 0)));
  }
}

void FakeBroker::cross(std::size_t order, Decimal price, std::int64_t due_ns) {
  Order &entry = book_[order];
  if (const auto at = fill_price(entry.request, price);
      entry.stage == Stage::working && at.has_value()) {
    entry.stage = Stage::filling;
    entry.price = *at;
    fill_all(order, std::max(due_ns, entry.answered)); // after the order's latest answer
  }
}

FakeBroker::Queue::iterator FakeBroker::queue(std::int64_t due_ns, BrokerEvent event,
                                              std::optional<std::size_t> order, bool lost) {
  return queue_.emplace(due_ns, Queued{.event = std::move(event), .order = order, .lost = lost});
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a book index and a due time
Quantity FakeBroker::withdraw(std::size_t order, std::int64_t due_ns, bool apply) {
  Order &entry = book_[order];
  std::int64_t kept = entry.decided.units();
  std::uint64_t fills = 0;
  for (auto it = queue_.upper_bound(due_ns); it != queue_.end();) { // due strictly after due_ns
    if (it->second.order != order) {
      ++it;
      continue;
    }
    if (const auto *fill = std::get_if<BrokerFill>(&it->second.event)) {
      kept -= fill->fill.quantity.units();
      ++fills;
    }
    it = apply ? queue_.erase(it) : std::next(it);
  }
  if (apply) {
    entry.decided = Quantity(kept);
    entry.fills -= fills;
  }
  return Quantity(kept);
}

std::optional<std::size_t> FakeBroker::order_index(std::string_view id) const noexcept {
  if (!id.starts_with('F')) {
    return std::nullopt;
  }
  id.remove_prefix(1);
  std::size_t n = 0;
  const char *begin = id.data();
  const char *end = begin + id.size();
  const auto [last, error] = std::from_chars(begin, end, n);
  if (id.starts_with('0') || error != std::errc{} || last != end || n > book_.size()) {
    return std::nullopt;
  }
  return n - 1;
}

void FakeBroker::modify(const ModifyRequest &request) noexcept {
  const Saving saving(this);
  ++status_.received_modifies;
  const auto order = order_index(request.broker_order_id);
  const std::int64_t due = answer_due(order);
  const bool lost = std::exchange(faults_.lose_next_modify_ack, false);
  const auto answer = [&](std::string_view reason) {
    queue(due, result<ModifyResult>(request.action_id, reason), std::nullopt, lost);
  };
  if (!order) {
    answer("unknown order");
    return;
  }
  Order &entry = book_[*order];
  const Quantity kept = withdraw(*order, due, false);
  if (entry.stage == Stage::closed || kept >= entry.request.resolved.quantity) {
    answer("order is not open");
    return;
  }
  const OrderTerms &terms = request.terms;
  const Quantity quantity = terms.quantity.value_or(entry.request.resolved.quantity);
  domain::OrderParams params = entry.request.params;
  params.quantity = terms.quantity.has_value() ? terms.quantity : params.quantity;
  params.price = terms.price.has_value() ? terms.price : params.price;
  params.trigger = terms.trigger.has_value() ? terms.trigger : params.trigger;
  std::string reason = reject_reason(params, instrument_spec(params.instrument), true);
  const bool repriced =
      params.price != entry.request.params.price || params.trigger != entry.request.params.trigger;
  if (reason.empty() && entry.stage == Stage::filling && repriced) {
    reason = "order is filling"; // its fill price is decided
  } else if (reason.empty() && quantity < kept) {
    reason = "quantity below filled";
  }
  if (!reason.empty()) {
    answer(reason);
    return;
  }
  withdraw(*order, due, true);
  entry.request.params = std::move(params);
  entry.request.resolved.quantity = quantity;
  answer({});
  OrderStatus status = kept >= quantity ? OrderStatus::filled : OrderStatus::partially_filled;
  status = kept.units() == 0 ? OrderStatus::working : status;
  queue(due, update(*order, status, due), order, lost);
  if (entry.stage == Stage::filling) {
    fill_all(*order, due); // the rest at the same price, after the update
  } else if (const auto price = prices_.find(entry.request.params.instrument);
             price != prices_.end()) {
    cross(*order, price->second, due); // decided at receive, like set_price
  }
}

void FakeBroker::cancel(const CancelRequest &request) noexcept {
  const Saving saving(this);
  ++status_.received_cancels;
  const auto order = order_index(request.broker_order_id);
  const std::int64_t due = answer_due(order);
  const bool lost = std::exchange(faults_.lose_next_cancel_ack, false);
  const auto answer = [&](std::string_view reason) {
    queue(due, result<CancelResult>(request.action_id, reason), std::nullopt, lost);
  };
  if (!order) {
    answer("unknown order");
    return;
  }
  Order &entry = book_[*order];
  const bool fill = std::exchange(faults_.fill_during_cancel, false);
  if (const std::optional<Decimal> price = entry.request.params.price; // LIMIT or SL
      price.has_value() && fill && entry.stage == Stage::working) {
    entry.price = *price;
    entry.stage = Stage::filling;
    queue_fill(*order, due, lot(*order));
  }
  // Closed, or every chunk lands by the answer: filled by then.
  if (entry.stage == Stage::closed ||
      withdraw(*order, due, false) >= entry.request.resolved.quantity) {
    answer("order is not open");
    return;
  }
  withdraw(*order, due, true); // the chunks kept are due by the answer and queued before it
  entry.stage = Stage::closed;
  answer({});
  queue(due, update(*order, OrderStatus::cancelled, due), order, lost);
}

std::vector<BrokerEvent> FakeBroker::poll(std::int64_t now_ns) noexcept {
  observe(now_ns);
  const auto end = queue_.upper_bound(now_ns);                 // the first answer not yet due
  const Saving saving(queue_.begin() == end ? nullptr : this); // saves if something is due
  // so the fake's time is saved lazily: harmless, as observe takes the max with the clock
  std::vector<BrokerEvent> events;
  std::set<domain::BucketKey> touched; // by what the current due time returns
  const auto emit = [&](BrokerEvent event) {
    if (faults_.duplicate_next_events > 0) {
      --faults_.duplicate_next_events;
      events.push_back(event);
    }
    events.push_back(std::move(event));
  };
  const auto positions = [&] {
    for (const domain::BucketKey &bucket : touched) { // in BucketKey order
      emit(positions_.find(bucket)->second);          // record() made it
    }
    touched.clear();
  };
  for (auto first = queue_.begin(); first != end;) { // one due time at a time
    const auto last = queue_.upper_bound(first->first);
    auto early = last; // the fill its position comes before (deliver_position_before_fill)
    for (auto it = first; it != last; ++it) { // all first: each position is end-of-due-time
      record(it, touched); // may queue the stale update right after it, before last
      if (const Queued &queued = it->second;
          !queued.replay && std::holds_alternative<BrokerFill>(queued.event) &&
          std::exchange(faults_.deliver_position_before_fill, false)) {
        early = it;
      }
    }
    for (auto it = first; it != last; ++it) {
      if (const auto *fill = std::get_if<BrokerFill>(&it->second.event);
          it == early && fill != nullptr) {
        emit(positions_.find(fill->bucket)->second);
        touched.erase(fill->bucket); // sent here instead
      }
      if (!it->second.lost) { // a lost event is recorded above, as returned, for resync
        emit(std::move(it->second.event));
      }
    }
    positions(); // after every event of this due time
    first = last;
  }
  queue_.erase(queue_.begin(), end);
  return events;
}

void FakeBroker::record(Queue::iterator it, std::set<domain::BucketKey> &touched) {
  Queued &queued = it->second;
  if (const auto *set = std::get_if<AccountPosition>(&queued.event)) {
    if (!queued.replay) { // set_account_position; a replay is resync's, returned as the latest
      position(set->bucket, it->first).net = set->net;
    }
    touched.insert(set->bucket);
    return;
  }
  const auto *fill = std::get_if<BrokerFill>(&queued.event);
  if (queued.order) { // the book holds what poll has returned
    Order &entry = book_[*queued.order];
    if (const auto *update = std::get_if<OrderUpdate>(&queued.event)) {
      if (const auto &last = entry.last_returned;
          domain::is_terminal(update->update.status) && last.has_value() && !queued.lost &&
          std::exchange(faults_.stale_update_after_terminal, false)) {
        // Right after this one (not recorded as returned).
        queue_.emplace_hint(std::next(it), it->first,
                            Queued{.event = *last, .order = {}, .replay = true});
      }
      entry.last_returned = *update;
    } else if (fill != nullptr) {
      entry.returned_fills.push_back(*fill);
    }
  }
  if (fill == nullptr || queued.replay) {
    return; // a replayed fill moves nothing
  }
  if (!queued.order) {
    external_fills_.push_back(*fill); // for resync
  }
  account(*fill);
  touched.insert(fill->bucket);
}

void FakeBroker::resync() noexcept {
  const Saving saving(this);
  const std::int64_t now = observe(clock_->now_ns()); // a tick due by now comes before the replay
  const auto replay = [&](BrokerEvent event) {
    return queue_.emplace(now, Queued{.event = std::move(event), .order = {}, .replay = true});
  };
  for (const Order &entry : book_) {
    for (const BrokerFill &fill : entry.returned_fills) {
      replay(fill);
    }
    if (const std::optional<OrderUpdate> &update = entry.last_returned; update.has_value()) {
      replay(*update);
    }
  }
  for (const BrokerFill &fill : external_fills_) {
    replay(fill);
  }
  if (std::exchange(faults_.resync_without_positions, false)) {
    return;
  }
  for (const auto &[bucket, position] : positions_) {
    replay(position)->second.lost = true; // poll returns the latest after the due time
  }
}

void FakeBroker::account(const BrokerFill &fill) {
  AccountPosition &moved = position(fill.bucket, fill.fill.provider_ns);
  // Fills are used as given: one that would overflow the net leaves it as it is.
  moved.net = domain::add_fill(moved.net, fill.fill.side, fill.fill.quantity).value_or(moved.net);
}

AccountPosition &FakeBroker::position(const domain::BucketKey &bucket, std::int64_t due_ns) {
  auto found = positions_.find(bucket);
  if (found == positions_.end()) { // AccountPosition has no default (InstrumentId)
    found = positions_.emplace(bucket, AccountPosition{.bucket = bucket, .net = Quantity(0)}).first;
  }
  AccountPosition &position = found->second;
  // Several fills of a bucket due at T push it past T; fine while ack_latency_ns exceeds them.
  position.provider_ns = std::max(deadline_after(due_ns, 1),
                                  deadline_after(position.provider_ns, 1)); // strictly increasing
  return position;
}

void FakeBroker::external_fill(const domain::BucketKey &bucket, domain::Side side,
                               Quantity quantity, Decimal price) noexcept {
  const Saving saving(this);
  const std::int64_t due = deadline_after(observe(clock_->now_ns()), ack_latency_ns_);
  const std::string id = "X" + std::to_string(++externals_);
  queue_.emplace(due, Queued{.event = BrokerFill{.broker_order_id = id,
                                                 .tag = std::nullopt,
                                                 .bucket = bucket,
                                                 .fill = {.broker_fill_id = id + "-1",
                                                          .side = side,
                                                          .quantity = quantity,
                                                          .price = price,
                                                          .provider_ns = due}},
                             .order = {}}); // live, no order: external
}

void FakeBroker::set_account_position(const domain::BucketKey &bucket, Quantity net) noexcept {
  const Saving saving(this);
  const std::int64_t due = deadline_after(observe(clock_->now_ns()), ack_latency_ns_);
  queue_.emplace(due, Queued{.event = AccountPosition{.bucket = bucket, .net = net},
                             .order = {},
                             .lost = true}); // returned as the bucket's position after the due time
}

std::optional<std::int64_t> FakeBroker::next_deadline() const noexcept {
  if (next_tick_ && (queue_.empty() || next_tick_ < queue_.begin()->first)) {
    return next_tick_;
  }
  return queue_.empty() ? std::nullopt : std::optional(queue_.begin()->first);
}

std::optional<domain::InstrumentSpec>
FakeBroker::instrument_spec(const domain::InstrumentId &id) const noexcept {
  const auto &specs = registry();
  const auto it = std::ranges::find(specs, id, &InstrumentSpec::id);
  return it == specs.end() ? std::nullopt : std::optional(*it);
}

std::uint64_t FakeBroker::received_by_tag(std::string_view tag) const noexcept {
  const auto it = by_tag_.find(tag);
  return it == by_tag_.end() ? 0 : it->second;
}

} // namespace tp::adapters::fake
