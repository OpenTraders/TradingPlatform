#include "tp/domain/square_off.hpp"

#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tp::domain {
namespace {

using enum SquareOffState;
using Kind = SquareOffStepKind;

// Indexed by the enums.
constexpr std::array<std::string_view, 6> kStates{
    "CLOSED", "NOTHING_TO_DO", "SKIPPED_AMBIGUOUS", "INCOMPLETE_UNKNOWN", "INCOMPLETE_RESIDUAL",
    "FAILED"};
constexpr std::array<std::string_view, 7> kDetails{"",
                                                   "UNKNOWN_ORDER",
                                                   "CANCEL_UNCONFIRMED",
                                                   "CANCEL_NOT_SENT",
                                                   "CLOSE_NOT_FINAL",
                                                   "CLOSE_FILLS_MISSING",
                                                   "ORDER_FILLS_MISSING"};
constexpr std::array<std::string_view, 5> kFailures{"", "CLOSE_REFUSED", "CLOSE_REJECTED",
                                                    "CLOSE_EXPIRED", "CLOSE_CANCELLED"};

template <typename E, std::size_t N>
std::string_view name(const std::array<std::string_view, N> &names, E value) {
  return names.at(std::to_underlying(value));
}

// The bucket's orders, the close found apart.
struct Tally {
  const Order *close = nullptr;         // by close_order, or by close_key until it is set
  std::vector<std::uint64_t> to_cancel; // non-final and cancellable now, no cancel sent yet
  int sent = 0;     // non-final with a cancel sent (this operation) or pending (before it)
  int not_sent = 0; // PENDING_SUBMIT or modify PENDING: not cancellable yet
  int unknown = 0;
  int cancelled = 0;
  int fills_missing = 0; // not the close: FILLED short of its quantity, or below the broker's
                         // cumulative filled; counted as unknown
};

// The highest cumulative filled the broker reported for `o`, at least its filled.
Quantity broker_cum_filled(const SquareOffBucket &bucket, const Order &o) {
  Quantity highest = o.filled;
  for (const BrokerFilled &r : bucket.broker_filled) {
    if (r.engine_order_id == o.engine_order_id) {
      highest = std::max(highest, r.filled);
    }
  }
  return highest;
}

// A final order missing fills: FILLED short of its quantity (an overfill is not missing), or
// below `broker` (the broker's cumulative filled), whatever its final status.
bool missing_fills(const Order &o, Quantity broker) {
  return is_terminal(o.status) &&
         ((o.status == OrderStatus::filled && o.filled < o.resolved.quantity) || broker > o.filled);
}

Tally tally(const SquareOffBucket &bucket, const SquareOffProgress &progress) {
  Tally t;
  for (const Order &o : bucket.orders) {
    const std::uint64_t id = o.engine_order_id;
    const bool by_key = is_square_off_close(o, bucket.close_key);
    // Once close_order is set, another order with the close's key is an open order like any other.
    if (id == progress.close_order || (by_key && !progress.close_order)) {
      t.close = &o;
    } else if (missing_fills(o, broker_cum_filled(bucket, o))) {
      ++t.fills_missing; // a CANCELLED one too: not counted cancelled
    } else if (o.status == OrderStatus::cancelled) {
      ++t.cancelled;
    } else if (o.status == OrderStatus::unknown) {
      ++t.unknown;
    } else if (is_terminal(o.status)) {
      // filled, rejected or expired: nothing to do
    } else if (std::ranges::contains(progress.cancel_sent, id) || o.cancel_pending) {
      ++t.sent;
    } else if (o.status == OrderStatus::pending_submit ||
               (o.modify_pending && !std::ranges::contains(bucket.modify_unknown, id))) {
      ++t.not_sent;
    } else {
      t.to_cancel.push_back(id);
    }
  }
  return t;
}

SquareOffStep done(SquareOffState state, const SquareOffBucket &bucket, const Tally &t,
                   IncompleteDetail detail = IncompleteDetail::none,
                   SquareOffFailure failure = SquareOffFailure::none,
                   std::optional<RejectCode> refused = std::nullopt) {
  return {.kind = Kind::done,
          .outcome = BucketOutcome{.state = state,
                                   .detail = detail,
                                   .failure = failure,
                                   .refused = refused,
                                   .net = bucket.platform_net,
                                   .cancelled = t.cancelled,
                                   .not_final = t.sent + t.not_sent,
                                   .unknown = t.unknown + t.fills_missing}};
}

// Why platform orders other than the close are still open or missing fills, if they are. Fills
// missing come first, then UNKNOWN: it blocks the close for the whole release.
std::optional<IncompleteDetail> open_detail(const Tally &t) {
  if (t.fills_missing > 0) {
    return IncompleteDetail::order_fills_missing;
  }
  if (t.unknown > 0) {
    return IncompleteDetail::unknown_order;
  }
  if (t.sent > 0) {
    return IncompleteDetail::cancel_unconfirmed;
  }
  if (t.not_sent > 0) {
    return IncompleteDetail::cancel_not_sent;
  }
  return std::nullopt;
}

SquareOffFailure unfilled_failure(OrderStatus status) {
  switch (status) {
  case OrderStatus::rejected:
    return SquareOffFailure::close_rejected;
  case OrderStatus::expired:
    return SquareOffFailure::close_expired;
  case OrderStatus::cancelled:
    return SquareOffFailure::close_cancelled;
  default: // FILLED, and any status not reached here: no failure, so a residual
    return SquareOffFailure::none;
  }
}

// After the close was sent: cancel any cancellable order that appeared, wait for the close and
// every other open platform order to be final, and for any order's missing fills, bounded by the
// close deadline, then report.
SquareOffStep after_close(const SquareOffBucket &bucket, const SquareOffProgress &progress,
                          Tally t) {
  if (!t.to_cancel.empty()) { // never the close; cancel_sent stops a repeat
    return {.kind = Kind::cancel, .cancel = std::move(t.to_cancel)};
  }
  // A close missing from the input is treated as UNKNOWN: never claim it closed.
  const OrderStatus status = t.close == nullptr ? OrderStatus::unknown : t.close->status;
  const Quantity filled = t.close == nullptr ? Quantity{} : t.close->filled;
  const bool close_open = status != OrderStatus::unknown && !is_terminal(status); // PENDING_SUBMIT
  const bool at_zero = bucket.platform_net == Quantity{};
  // close_broker_filled or a broker_filled entry for the close: the higher counts.
  const bool fills_missing =
      t.close != nullptr &&
      missing_fills(*t.close, std::max(bucket.close_broker_filled.value_or(filled),
                                       broker_cum_filled(bucket, *t.close)));
  // Fills can land after a final status: a close not settled waits (UNKNOWN: if awaited).
  const bool settled = status == OrderStatus::filled && !fills_missing && at_zero;
  const bool waiting =
      ((status != OrderStatus::unknown || progress.await_unknown_close) && !settled) ||
      t.sent + t.not_sent + t.fills_missing > 0;
  if (waiting && !progress.close_deadline_passed) {
    return {.kind = Kind::wait_close};
  }
  if (status == OrderStatus::unknown || fills_missing) { // never engine flat
    ++t.unknown;
  } else if (close_open) {
    ++t.not_sent;
  }
  if (bucket.ambiguous) { // Q5: ambiguity found after the close is reported, never CLOSED
    return done(skipped_ambiguous, bucket, t);
  }
  if (close_open) {
    return done(incomplete_unknown, bucket, t, IncompleteDetail::close_not_final);
  }
  if (fills_missing) {
    return done(incomplete_unknown, bucket, t, IncompleteDetail::close_fills_missing);
  }
  if (const auto detail = open_detail(t)) { // complete is never true with an order open
    return done(incomplete_unknown, bucket, t, *detail);
  }
  // A close that filled nothing changed nothing: net 0 means another order took it there.
  if (at_zero) {
    return done(filled != Quantity{} ? closed : nothing_to_do, bucket, t);
  }
  const SquareOffFailure failure = unfilled_failure(status);
  if (filled != Quantity{} || failure == SquareOffFailure::none) {
    return done(incomplete_residual, bucket, t);
  }
  return done(failed, bucket, t, IncompleteDetail::none, failure);
}

} // namespace

SquareOffAction plan_square_off(const SquareOffBucket &bucket) {
  const Tally t = tally(bucket, {});
  if (bucket.ambiguous || t.unknown > 0) {
    return SquareOffAction::cancel_only;
  }
  if (!t.to_cancel.empty() || t.sent + t.not_sent > 0) {
    return SquareOffAction::cancel_then_close;
  }
  return bucket.platform_net == Quantity{} ? SquareOffAction::nothing_to_do
                                           : SquareOffAction::close;
}

SquareOffStep next_square_off_step(const SquareOffBucket &bucket,
                                   const SquareOffProgress &progress) {
  Tally t = tally(bucket, progress);
  if (progress.close_order || t.close != nullptr) {
    return after_close(bucket, progress, std::move(t));
  }
  // Cancelling is always safe, so every bucket, ambiguous or with UNKNOWN orders, cancels first.
  if (!t.to_cancel.empty()) {
    return {.kind = Kind::cancel, .cancel = std::move(t.to_cancel)};
  }
  // An order missing fills is waited on too, so the close is sized with them (cancel deadline).
  if (t.sent + t.not_sent + t.fills_missing > 0 && !progress.cancel_deadline_passed) {
    return {.kind = Kind::wait_cancels};
  }
  if (bucket.ambiguous) { // Q5: never a close; the counts say what is left
    return done(skipped_ambiguous, bucket, t);
  }
  if (const auto detail = open_detail(t)) {
    return done(incomplete_unknown, bucket, t, *detail);
  }
  const Quantity net = bucket.platform_net;
  if (net == Quantity{}) {
    return done(nothing_to_do, bucket, t);
  }
  if (progress.close_refused) {
    return done(failed, bucket, t, IncompleteDetail::none, SquareOffFailure::close_refused,
                progress.close_refused);
  }
  const bool long_pos = net > Quantity{};
  const auto size = long_pos ? std::expected<Quantity, QuantityError>(net)
                             : Quantity{}.sub(net); // |INT64_MIN| does not fit
  if (!size) {
    return done(failed, bucket, t, IncompleteDetail::none, SquareOffFailure::close_refused,
                RejectCode::internal);
  }
  return {.kind = Kind::close,
          .close = Resolved{.side = long_pos ? Side::sell : Side::buy, .quantity = *size}};
}

SquareOffReport summarize_square_off(std::span<const BucketOutcome> buckets) noexcept {
  SquareOffReport report{.complete = true, .engine_flat = true};
  for (const BucketOutcome &b : buckets) {
    report.complete = report.complete && (b.state == closed || b.state == nothing_to_do);
    report.engine_flat =
        report.engine_flat && b.net == Quantity{} && b.not_final == 0 && b.unknown == 0;
  }
  return report;
}

std::string_view square_off_state_name(SquareOffState state) { return name(kStates, state); }

std::optional<SquareOffState> parse_square_off_state(std::string_view name) {
  const auto *const found = std::ranges::find(kStates, name);
  if (found == kStates.end()) {
    return std::nullopt;
  }
  return static_cast<SquareOffState>(found - kStates.begin());
}

bool is_square_off_close(const Order &o, std::string_view key) {
  return !key.empty() && o.scope == "operator" && o.request_key.value() == key;
}

std::string describe_square_off(const BucketOutcome &outcome) {
  std::string text = std::format("{} platform orders cancelled", outcome.cancelled);
  if (outcome.not_final > 0) {
    text += std::format(", {} not final", outcome.not_final);
  }
  if (outcome.unknown > 0) {
    text += std::format(", {} unknown", outcome.unknown);
  }
  if (outcome.state == incomplete_residual || outcome.state == failed) {
    text += std::format(", platform net {}", outcome.net.units());
  }
  for (const std::string_view reason :
       {name(kDetails, outcome.detail), name(kFailures, outcome.failure)}) {
    text += reason.empty() ? "" : std::format(", {}", reason);
  }
  if (outcome.refused) {
    text += std::format(" (reject code {})", std::to_underlying(*outcome.refused));
  }
  return text;
}

BucketOutcome recorded_outcome(SquareOffState state, std::string_view detail,
                               Quantity platform_net) {
  const bool flat = state == closed || state == nothing_to_do;
  return {.state = state,
          .net = flat ? Quantity{} : platform_net,
          .not_final = detail.contains(" not final") ? 1 : 0,
          .unknown = detail.contains(" unknown") ? 1 : 0};
}

} // namespace tp::domain
