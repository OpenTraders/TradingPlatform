#pragma once

#include "tp/domain/order.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tp::domain {

// The pure rules of Square off (ADR-0004 Controls). The engine (IMPL-236, IMPL-252) owns the
// clock, journal and broker, and carries out each step. Manual: docs/user-manual/controls.md.
//
// Engine contract:
// - The close has the request key close_key, scope operator. close_order is
//   set in the same loop step that records the close and is persisted with that step.
// - cancel_sent holds every id this operation sent a cancel for, persisted with the step;
//   close_refused is persisted with the step too.
// - The cancel phase has one deadline, started at its first cancel or wait_cancels step and never
//   restarted by going back and forth between them. The close deadline starts when it is sent and
//   also bounds the wait for fills after a final close (Order::filled can lag a final status).
//   A phase re-entered after a restart gets a fresh deadline (ADR-0004).
// - close_broker_filled is the highest cumulative filled the broker has reported for the close
//   (never decreases); a value below the close's filled is ignored.
// - broker_filled is the same for platform orders: at most one entry per order expected (if
//   several, the highest counts); an entry for an id not in orders is ignored.
// - A final platform order missing fills (FILLED with filled below its quantity, or filled below
//   its broker_filled) is selected at the start like a non-final one, and its bucket included even
//   at platform net 0; the set is fixed at the start, plus orders added (SquareOffBucket::orders).

// The broker's cumulative filled for a platform order (engine contract above).
struct BrokerFilled {
  std::uint64_t engine_order_id = 0;
  Quantity filled;
};

// A bucket where the platform has a position, non-final orders, or an order missing fills;
// manual-only buckets never appear.
struct SquareOffBucket {
  Quantity platform_net;  // signed, late fills included
  bool ambiguous = false; // read on every call: before the close it stops it; after, never CLOSED
  // The platform's orders that were non-final (PENDING_SUBMIT and UNKNOWN included) or missing
  // fills when the operation began, plus orders added during it, plus the close; all in their
  // current state.
  std::span<const Order> orders;
  // Ids whose modify outcome is UNKNOWN: it does not block the cancel (ADR-0006 B).
  // NOLINTNEXTLINE(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::span<const std::uint64_t> modify_unknown{};
  // NOLINTNEXTLINE(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::string_view close_key{}; // the close's key (scope operator): never an order to cancel
  // Absent until the broker reports one. Above the close's filled: its fills are missing.
  std::optional<Quantity> close_broker_filled = std::nullopt;
  // Above a final order's filled: its fills are missing (CANCELLED, REJECTED, EXPIRED too). Below
  // it: ignored. An entry for the close counts like close_broker_filled.
  // NOLINTNEXTLINE(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::span<const BrokerFilled> broker_filled{};
};

enum class SquareOffAction : std::uint8_t {
  cancel_only,       // ambiguous (Q5) or an UNKNOWN platform order at the start
  cancel_then_close, // cancel non-final orders, then close the net left after late fills
  close,             // no non-final orders, net != 0
  nothing_to_do,
};

struct SquareOffProgress {
  bool cancel_deadline_passed = false;
  bool close_deadline_passed = false;
  // An UNKNOWN close is waited on like an open one until close_deadline_passed.
  bool await_unknown_close = false;
  // NOLINTNEXTLINE(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::span<const std::uint64_t> cancel_sent{};            // never returned in a cancel step again
  std::optional<std::uint64_t> close_order = std::nullopt; // engine order id of the close
  std::optional<RejectCode> close_refused = std::nullopt;  // the submit path refused the close
};

enum class SquareOffState : std::uint8_t {
  closed,              // the close filled some and is final, platform net is 0, no order open
  nothing_to_do,       // platform net 0, no close or one final unfilled (not FILLED); orders final,
                       // none missing fills
  skipped_ambiguous,   // Q5: own orders cancelled, no close
  incomplete_unknown,  // an order or the close not final in time or UNKNOWN, or fills missing
  incomplete_residual, // the close filled some, none missing, net != 0 at its deadline; never fixed
  failed,              // refused, or final with nothing filled by the close deadline
};

// Why a bucket is incomplete_unknown. When several apply, the first in this order. Before the
// close: order_fills_missing, unknown_order (it blocks the close for the whole release),
// cancel_unconfirmed, cancel_not_sent. After the close: close_not_final, close_fills_missing, then
// those four.
enum class IncompleteDetail : std::uint8_t {
  none,
  unknown_order,      // an UNKNOWN platform order (or the close is UNKNOWN or missing)
  cancel_unconfirmed, // an order sent a cancel was not final by the deadline
  cancel_not_sent, // an order not cancellable yet (PENDING_SUBMIT, modify PENDING) at the deadline
  close_not_final, // the close was not final by its deadline
  close_fills_missing, // at its deadline: FILLED short, or close_broker_filled or a broker_filled
                       // entry for the close above filled
  order_fills_missing, // at the deadline, a final platform order (not the close) missing fills
};

// Why a bucket is failed. Not a RejectCode: that mirrors the proto.
enum class SquareOffFailure : std::uint8_t {
  none,
  close_refused,   // the engine refused to send the close; BucketOutcome::refused says why
  close_rejected,  // the close was REJECTED with nothing filled
  close_expired,   // the close EXPIRED with nothing filled
  close_cancelled, // the broker or exchange CANCELLED the close with nothing filled
};

struct BucketOutcome {
  SquareOffState state;
  IncompleteDetail detail = IncompleteDetail::none;  // incomplete_unknown only
  SquareOffFailure failure = SquareOffFailure::none; // failed only
  std::optional<RejectCode> refused = std::nullopt;  // close_refused only
  Quantity net = Quantity(0); // platform net at the end; the residual for incomplete_residual
  int cancelled = 0;          // orders now cancelled ("N platform orders cancelled")
  int not_final = 0;          // orders, the close included, still non-final but not UNKNOWN
  int unknown = 0;            // UNKNOWN orders, the close included, or orders missing fills
  friend bool operator==(const BucketOutcome &, const BucketOutcome &) = default;
};

// The bucket's action at the start of the operation, for the report and journal. It is not
// sticky: an UNKNOWN order that resolves during the cancels lets the bucket close. An order
// missing fills does not change it: the steps wait for the fills.
[[nodiscard]] SquareOffAction plan_square_off(const SquareOffBucket &bucket);

enum class SquareOffStepKind : std::uint8_t {
  cancel,       // send a cancel for each order in SquareOffStep::cancel
  wait_cancels, // wait for cancels to be final, for an order to become cancellable, or for an
                // order's missing fills
  close,        // send the MARKET close in SquareOffStep::close
  wait_close,   // close sent; wait for it (and any other open platform order) to be final, or for
                // missing fills
  done,         // SquareOffStep::outcome is the bucket's result
};

struct SquareOffStep {
  SquareOffStepKind kind;
  // NOLINTNEXTLINE(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::vector<std::uint64_t> cancel{};                 // cancel: engine order ids
  std::optional<Resolved> close = std::nullopt;        // close: not capped (ADR-0005)
  std::optional<BucketOutcome> outcome = std::nullopt; // done
};

// The next step for the bucket; done is final for this operation. Every cancellable order is
// cancelled, even after a deadline, and one that appears after the close too. The close size is
// |platform net| when it is sent, so late fills during the cancels are included. A platform order
// missing fills (final) is waited on like an open one: no close is sent while one exists,
// and after the close it blocks CLOSED; at the phase's deadline it is ORDER_FILLS_MISSING. A final
// close with net != 0, with another platform order still open, or in a bucket that turned
// ambiguous, is never CLOSED. An UNKNOWN or missing close is not waited on, but another open
// platform order is. Only a FILLED close with no fills missing at net 0 is decided at once; any
// other final close waits for fills until the close deadline. Then fills missing is
// CLOSE_FILLS_MISSING; else net 0 is CLOSED if the close filled some, else NOTHING_TO_DO; net != 0
// is FAILED if it filled nothing and is not FILLED, else a residual.
[[nodiscard]] SquareOffStep next_square_off_step(const SquareOffBucket &bucket,
                                                 const SquareOffProgress &progress);

// There is no account-flat field: manual trades are never looked at.
struct SquareOffReport {
  bool complete;    // every bucket closed or nothing_to_do (true for no buckets)
  bool engine_flat; // every bucket at net 0, no order non-final or UNKNOWN, none missing fills
};

[[nodiscard]] SquareOffReport summarize_square_off(std::span<const BucketOutcome> buckets) noexcept;

// The report's name of a bucket's final state, such as CLOSED; parse_square_off_state reads it
// back (nullopt for any other text).
[[nodiscard]] std::string_view square_off_state_name(SquareOffState state);
[[nodiscard]] std::optional<SquareOffState> parse_square_off_state(std::string_view name);
// Whether o is the Square off close of key: an operator order with that request key.
[[nodiscard]] bool is_square_off_close(const Order &o, std::string_view key);
// A done bucket's detail, as "1 platform orders cancelled, 1 unknown, UNKNOWN_ORDER"; the platform
// net only for incomplete_residual and failed, as the manual shows it.
[[nodiscard]] std::string describe_square_off(const BucketOutcome &outcome);
// A done bucket's outcome rebuilt from its state and describe_square_off detail, as recorded, and
// the platform net now. Approximate: not_final and unknown are at most 1, and the net is the
// current one (0 for closed and nothing_to_do); it only feeds summarize_square_off's engine_flat.
[[nodiscard]] BucketOutcome recorded_outcome(SquareOffState state, std::string_view detail,
                                             Quantity platform_net);

} // namespace tp::domain
