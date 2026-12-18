#include "order_fixture.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/domain/square_off.hpp"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace tp::domain;
using enum OrderStatus;
using enum SquareOffState;
using Action = SquareOffAction;
using Kind = SquareOffStepKind;
using Detail = IncompleteDetail;
using Failure = SquareOffFailure;
using Ids = std::vector<std::uint64_t>;

constexpr std::string_view kCloseKey = "sq:op1:b1";
constexpr std::array<std::uint64_t, 1> kOne{1}; // cancel_sent or modify_unknown: order 1
constexpr std::array<std::uint64_t, 1> kTwo{2}; // cancel_sent: order 2

// A platform SELL order (a target or an entry) for `quantity`. FILLED: all fills in.
Order sell(std::uint64_t id, OrderStatus status, std::int64_t quantity) {
  Order o = test::order_in(status);
  o.filled = Quantity(status == filled ? quantity : 0);
  o.engine_order_id = id;
  o.params.side = Side::sell;
  o.resolved = {.side = Side::sell, .quantity = Quantity(quantity)};
  return o;
}

// The cancelled SELL 20 target (order 1) with `filled` of it filled first.
Order cancelled_target(std::int64_t filled) {
  Order o = sell(1, cancelled, 20);
  o.filled = Quantity(filled);
  return o;
}

// The Square off close, found by its key even before close_order is set.
Order sq_close(std::uint64_t id, OrderStatus status, Side side, std::int64_t quantity) {
  Order o = sell(id, status, quantity);
  o.scope = "operator";
  o.request_key = *RequestKey::parse(kCloseKey); // NOLINT(bugprone-unchecked-optional-access)
  o.params.purpose = Purpose::close;
  o.params.side = o.resolved.side = side;
  return o;
}

// A platform SELL 20 reported FILLED with `received` of its fills in: the target (order 1) or
// one added later (order 2).
Order lagging_order(std::uint64_t id, Quantity received) {
  Order o = sell(id, filled, 20);
  o.filled = received;
  return o;
}
Order lagging_target(std::int64_t received) { return lagging_order(1, Quantity(received)); }
Order lagging_added(std::int64_t received) { return lagging_order(2, Quantity(received)); }

// The close SELL 100 (order 9) in `status` with `received` of its fills in.
Order close100(OrderStatus status, std::int64_t received) {
  Order o = sq_close(9, status, Side::sell, 100);
  o.filled = Quantity(received);
  return o;
}

// A WORKING SELL 20 (order 1) whose cancel got no answer.
Order with_cancel_unanswered() {
  Order o = sell(1, working, 20);
  o.cancel_pending = o.cancel_unconfirmed = true;
  return o;
}

// A WORKING SELL 20 (order 1) with a modify PENDING.
Order with_modify_pending() {
  Order o = sell(1, working, 20);
  o.modify_pending = true;
  return o;
}

SquareOffBucket bucket(std::int64_t net, const std::vector<Order> &orders, bool ambiguous = false) {
  return {.platform_net = Quantity(net),
          .ambiguous = ambiguous,
          .orders = orders,
          .close_key = kCloseKey};
}

SquareOffStep run(std::int64_t net, const std::vector<Order> &orders,
                  const SquareOffProgress &progress = {}, bool ambiguous = false,
                  std::span<const std::uint64_t> modify_unknown = {}) {
  SquareOffBucket b = bucket(net, orders, ambiguous);
  b.modify_unknown = modify_unknown;
  return next_square_off_step(b, progress);
}

// As run, with the broker's cumulative filled for platform orders (and, optionally, the close).
SquareOffStep run_bf(std::int64_t net, const std::vector<Order> &orders,
                     const SquareOffProgress &progress, std::span<const BrokerFilled> reports,
                     bool ambiguous = false, std::optional<Quantity> close_broker_filled = {}) {
  SquareOffBucket b = bucket(net, orders, ambiguous);
  b.broker_filled = reports;
  b.close_broker_filled = close_broker_filled;
  return next_square_off_step(b, progress);
}

// As run, with the broker's cumulative filled for the close.
SquareOffStep run_cum(std::int64_t net, const std::vector<Order> &orders,
                      const SquareOffProgress &progress, std::int64_t broker_filled) {
  return run_bf(net, orders, progress, {}, false, Quantity(broker_filled));
}

const SquareOffStep kWaitCancels{.kind = Kind::wait_cancels};
const SquareOffStep kWaitClose{.kind = Kind::wait_close};

SquareOffStep cancel(Ids ids) { return {.kind = Kind::cancel, .cancel = std::move(ids)}; }

SquareOffStep close(Side side, std::int64_t quantity) {
  return {.kind = Kind::close, .close = Resolved{.side = side, .quantity = Quantity(quantity)}};
}

SquareOffStep done(const BucketOutcome &outcome) {
  return {.kind = Kind::done, .outcome = outcome};
}

// The counts of an incomplete_unknown outcome.
struct Counts {
  int cancelled = 0;
  int not_final = 0;
  int unknown = 0;
};

// An incomplete_unknown outcome at the bucket's net of 100.
SquareOffStep open100(Detail detail, Counts c) {
  return done({.state = incomplete_unknown,
               .detail = detail,
               .net = Quantity(100),
               .cancelled = c.cancelled,
               .not_final = c.not_final,
               .unknown = c.unknown});
}

// CLOSE_FILLS_MISSING at `net`: the close counts as unknown.
SquareOffStep fills_missing(std::int64_t net, int cancelled = 0, int unknown = 1) {
  return done({.state = incomplete_unknown,
               .detail = Detail::close_fills_missing,
               .net = Quantity(net),
               .cancelled = cancelled,
               .unknown = unknown});
}

void expect_step(const SquareOffStep &got, const SquareOffStep &want) {
  EXPECT_EQ(got.kind, want.kind);
  EXPECT_EQ(got.cancel, want.cancel);
  EXPECT_EQ(got.close, want.close);
  EXPECT_EQ(got.outcome, want.outcome);
}

SquareOffReport report_of(const SquareOffStep &step) {
  return summarize_square_off(std::vector{step.outcome.value_or(BucketOutcome{.state = failed})});
}

struct PlanRow {
  std::string_view name;
  std::int64_t net;
  std::vector<Order> orders;
  bool ambiguous;
  Action action;
};

TEST(SquareOff, PlanActions) {
  Order strategy_keyed = sq_close(1, working, Side::sell, 100);
  strategy_keyed.scope = "s1"; // the close's key, but not the operator's: an order to cancel
  const std::vector<PlanRow> rows{
      // Engine +100, broker +60 after a manual SELL 40: cancel the SELL 20 target, no close.
      {"Ambiguous", 100, {sell(1, working, 20)}, true, Action::cancel_only},
      {"Unknown", 100, {sell(1, unknown, 20), sell(2, working, 30)}, false, Action::cancel_only},
      {"WorkingTarget", 100, {sell(1, working, 20)}, false, Action::cancel_then_close},
      {"PendingSubmitTarget", 100, {sell(1, pending_submit, 20)}, false, Action::cancel_then_close},
      {"PreExistingCancelPending",
       100,
       {with_cancel_unanswered()},
       false,
       Action::cancel_then_close},
      {"PendingModify", 100, {with_modify_pending()}, false, Action::cancel_then_close},
      {"CloseByKeyNotCancelled",
       100,
       {sq_close(1, working, Side::sell, 100)},
       false,
       Action::close},
      {"CloseKeyStrategyScope", 100, {strategy_keyed}, false, Action::cancel_then_close},
      {"ShortNoOrders", -50, {}, false, Action::close},
      {"FinalOrdersOnly", 100, {sell(1, filled, 20), sell(2, cancelled, 30)}, false, Action::close},
      {"FlatNoOrders", 0, {}, false, Action::nothing_to_do},
      // A target reported FILLED with fills missing is not cancelled: the steps wait for it.
      {"FillsMissing", 100, {lagging_target(0)}, false, Action::close},
      {"FillsMissingAtZero", 0, {lagging_target(0)}, false, Action::nothing_to_do},
  };
  for (const PlanRow &row : rows) {
    SCOPED_TRACE(row.name);
    EXPECT_EQ(plan_square_off(bucket(row.net, row.orders, row.ambiguous)), row.action);
  }
}

struct ReportRow {
  std::string_view name;
  std::vector<BucketOutcome> buckets;
  bool complete;
  bool engine_flat;
};

// COMPLETE only if every bucket is CLOSED or NOTHING_TO_DO. Engine flat: every bucket at net 0
// with no platform order open or UNKNOWN and no close missing fills; manual trades never count.
TEST(SquareOff, Report) {
  const std::vector<ReportRow> rows{
      {"ClosedAndNothingToDo",
       {{.state = closed}, {.state = nothing_to_do, .cancelled = 1}},
       true,
       true},
      {"NoBuckets", {}, true, true},
      // The manual's example: engine +100, broker +60, the target cancelled and no close sent.
      {"AmbiguousLong100",
       {{.state = closed}, {.state = skipped_ambiguous, .net = Quantity(100), .cancelled = 1}},
       false,
       false},
      {"AmbiguousAtZero", {{.state = skipped_ambiguous, .cancelled = 1}}, false, true},
      {"AmbiguousFills", {{.state = skipped_ambiguous, .unknown = 1}}, false, false},
      {"OrderNotFinal", {{.state = incomplete_unknown, .not_final = 1}}, false, false},
      {"OrderUnknown", {{.state = incomplete_unknown, .unknown = 1}}, false, false},
      // Steps/OrderFillsLagAfterClose/deadline: at net 0, never COMPLETE or engine flat.
      {"OrderFillsMissingAtZero",
       {{.state = incomplete_unknown, .detail = Detail::order_fills_missing, .unknown = 1}},
       false,
       false},
      {"Residual", {{.state = incomplete_residual, .net = Quantity(-20)}}, false, false},
      {"Failed", {{.state = failed, .net = Quantity(100)}}, false, false},
      {"AllClosedOrNothingToDo",
       {{.state = closed},
        {.state = nothing_to_do, .cancelled = 2},
        {.state = closed, .cancelled = 1},
        {.state = nothing_to_do}},
       true,
       true},
      // Every bucket at net 0, but one ambiguous: engine flat, not COMPLETE.
      {"MixedAtZero",
       {{.state = closed}, {.state = skipped_ambiguous, .cancelled = 1}, {.state = nothing_to_do}},
       false,
       true},
      {"MixedOneOfEach",
       {{.state = closed},
        {.state = nothing_to_do},
        {.state = skipped_ambiguous, .cancelled = 1},
        {.state = incomplete_unknown, .detail = Detail::close_not_final, .not_final = 1},
        {.state = incomplete_residual, .net = Quantity(40)},
        {.state = failed, .failure = Failure::close_rejected, .net = Quantity(100)}},
       false,
       false},
  };
  for (const ReportRow &row : rows) {
    SCOPED_TRACE(row.name);
    const SquareOffReport report = summarize_square_off(row.buckets);
    EXPECT_EQ(report.complete, row.complete);
    EXPECT_EQ(report.engine_flat, row.engine_flat);
  }
}

// Engine +100, broker +60 after a manual SELL 40: ambiguous. The resting SELL 20 target is
// cancelled and no close is sent; account flat would have needed a SELL 60, engine flat a SELL 100.
TEST(SquareOff, EngineLong100ManualSell40CancelOnlyNoClose) {
  expect_step(run(100, {sell(1, working, 20)}, {}, true), cancel({1}));
  expect_step(run(100, {sell(1, working, 20)}, {.cancel_sent = kOne}, true), kWaitCancels);
  const SquareOffStep last = run(100, {sell(1, cancelled, 20)}, {.cancel_sent = kOne}, true);
  expect_step(last, done({.state = skipped_ambiguous, .net = Quantity(100), .cancelled = 1}));
  EXPECT_FALSE(report_of(last).complete || report_of(last).engine_flat);
}

// Short 50, no orders: BUY 50 at once (no price wait), CLOSED; COMPLETE and engine flat.
TEST(SquareOff, ClearShortClosedComplete) {
  expect_step(run(-50, {}), close(Side::buy, 50));
  expect_step(run(-50, {sq_close(9, working, Side::buy, 50)}, {.close_order = 9}), kWaitClose);
  const SquareOffStep last = run(0, {sq_close(9, filled, Side::buy, 50)}, {.close_order = 9});
  expect_step(last, done({.state = closed}));
  EXPECT_TRUE(report_of(last).complete && report_of(last).engine_flat);
}

struct StepRow {
  std::string_view name;
  SquareOffStep got;
  SquareOffStep want;
};

// One row per checked step: "<scenario>" or "<scenario>/<step>". Long 100 unless shown.
TEST(SquareOff, Steps) {
  constexpr auto min = std::numeric_limits<std::int64_t>::min();
  const SquareOffProgress sent{.cancel_sent = kOne};
  const SquareOffProgress sent_late{.cancel_deadline_passed = true, .cancel_sent = kOne};
  const SquareOffProgress late{.cancel_deadline_passed = true};
  const SquareOffProgress close9{.close_order = 9};
  const SquareOffProgress close9_late{.close_deadline_passed = true, .close_order = 9};
  const std::vector<StepRow> rows{
      // The SELL 20 target fills 10 while its cancel is pending: close SELL 90.
      {"LateFillDuringCancel/cancel", run(100, {sell(1, working, 20)}), cancel({1})},
      {"LateFillDuringCancel/close", run(90, {cancelled_target(10)}, sent), close(Side::sell, 90)},
      // Long 20, an entry SELL 50 fills while its cancel is pending: net -30, close BUY 30.
      {"NetFlipsDuringCancels", run(-30, {sell(1, filled, 50)}, sent), close(Side::buy, 30)},
      // Long 20, the SELL 20 target fills while its cancel is pending: net 0, no close.
      {"NetZeroDuringCancels", run(0, {sell(1, filled, 20)}, sent), done({.state = nothing_to_do})},
      // The bucket turns ambiguous while its cancel is pending: no close.
      {"AmbiguityDuringWait/wait", run(100, {sell(1, working, 20)}, sent), kWaitCancels},
      {"AmbiguityDuringWait/skipped", run(100, {sell(1, cancelled, 20)}, sent, true),
       done({.state = skipped_ambiguous, .net = Quantity(100), .cancelled = 1})},
      // An UNKNOWN order cannot be cancelled: the WORKING one is cancelled, no close is sent.
      {"UnknownOrder/cancel", run(100, {sell(1, unknown, 20), sell(2, working, 30)}), cancel({2})},
      {"UnknownOrder/incomplete", run(100, {sell(1, unknown, 20), sell(2, cancelled, 30)}),
       open100(Detail::unknown_order, {.cancelled = 1, .unknown = 1})},
      // UNKNOWN blocks the close for the whole release, so its detail comes first.
      {"UnknownBeforeCancelUnconfirmed",
       run(100, {sell(1, working, 20), sell(2, unknown, 30)}, sent_late),
       open100(Detail::unknown_order, {.not_final = 1, .unknown = 1})},
      // A cancel pending from before Square off is waited on, not sent again.
      {"PreExistingCancelPending", run(100, {with_cancel_unanswered()}), kWaitCancels},
      // The cancel got no answer by the cancel deadline: no close. Ambiguous: counted only.
      {"CancelUnconfirmed/wait", run(100, {with_cancel_unanswered()}, sent), kWaitCancels},
      {"CancelUnconfirmed/incomplete", run(100, {with_cancel_unanswered()}, sent_late),
       open100(Detail::cancel_unconfirmed, {.not_final = 1})},
      {"CancelUnconfirmed/ambiguous", run(100, {with_cancel_unanswered()}, sent_late, true),
       done({.state = skipped_ambiguous, .net = Quantity(100), .not_final = 1})},
      // The broker rejected the cancel, so cancel_pending is clear: never sent again.
      {"CancelNeverResent", run(100, {sell(1, working, 20)}, sent_late),
       open100(Detail::cancel_unconfirmed, {.not_final = 1})},
      // Only the order not in cancel_sent gets a cancel.
      {"CancelSentOnce", run(100, {sell(1, working, 20), sell(2, working, 30)}, sent), cancel({2})},
      // A cancellable order is cancelled even after the cancel deadline.
      {"CancelAfterDeadline", run(100, {sell(1, working, 20)}, late), cancel({1})},
      // A PENDING_SUBMIT target cannot be cancelled yet: wait (then cancel once it is WORKING).
      {"PendingSubmitTarget", run(100, {sell(1, pending_submit, 20)}), kWaitCancels},
      // Still PENDING_SUBMIT at the cancel deadline: no cancel was sent, and it is not UNKNOWN.
      {"PendingSubmitAtDeadline", run(100, {sell(1, pending_submit, 20)}, late),
       open100(Detail::cancel_not_sent, {.not_final = 1})},
      // A PENDING modify blocks the cancel until the cancel deadline; an UNKNOWN one does not.
      {"PendingModify/wait", run(100, {with_modify_pending()}), kWaitCancels},
      {"PendingModify/deadline", run(100, {with_modify_pending()}, late),
       open100(Detail::cancel_not_sent, {.not_final = 1})},
      {"UnknownModifyGetsCancel", run(100, {with_modify_pending()}, {}, false, kOne), cancel({1})},
      // The close is recognised by its key before close_order is set, and never cancelled.
      {"CloseFoundByKey", run(100, {sq_close(9, working, Side::sell, 100)}), kWaitClose},
      // Once close_order is set, another order with the close's key is cancelled like any other.
      {"SecondKeyedOrderCancelled",
       run(0, {sq_close(9, filled, Side::sell, 100), sq_close(10, working, Side::sell, 20)},
           close9),
       cancel({10})},
      // A close not acked yet is in flight, not UNKNOWN.
      {"CloseInPendingSubmit", run(100, {sq_close(9, pending_submit, Side::sell, 100)}, close9),
       kWaitClose},
      {"CloseNotFinalAtDeadline", run(100, {sq_close(9, working, Side::sell, 100)}, close9_late),
       open100(Detail::close_not_final, {.not_final = 1})},
      // After the close, CLOSE_NOT_FINAL comes before an UNKNOWN platform order.
      {"CloseNotFinalBeforeUnknown",
       run(100, {sq_close(9, working, Side::sell, 100), sell(2, unknown, 20)}, close9_late),
       open100(Detail::close_not_final, {.not_final = 1, .unknown = 1})},
      {"CloseNotFinalAmbiguous", run(100, {close100(working, 0)}, close9_late, true),
       done({.state = skipped_ambiguous, .net = Quantity(100), .not_final = 1})},
      // Target SELL 20 cancelled, close SELL 100 sent, then the target's late fill of 20. A final
      // close at net != 0 waits for fills until the close deadline.
      {"OverCloseResidual/wait", run(-20, {cancelled_target(20), close100(filled, 100)}, close9),
       kWaitClose},
      {"OverCloseResidual/deadline",
       run(-20, {cancelled_target(20), close100(filled, 100)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(-20), .cancelled = 1})},
      // A FILLED close whose fills lag its status: CLOSED once they all land, else
      // CLOSE_FILLS_MISSING, which comes before UNKNOWN_ORDER. An overfill of 20 is a residual.
      {"FilledFillsLag/wait", run(100, {close100(filled, 0)}, close9), kWaitClose},
      {"FilledFillsLag/closed", run(0, {close100(filled, 100)}, close9), done({.state = closed})},
      {"FilledFillsLag/deadline", run(40, {close100(filled, 60)}, close9_late), fills_missing(40)},
      {"FillsMissingBeforeUnknown",
       run(40, {close100(filled, 60), sell(2, unknown, 20)}, close9_late), fills_missing(40, 0, 2)},
      {"FilledOverfill/wait", run(-20, {close100(filled, 120)}, close9), kWaitClose},
      {"FilledOverfill/deadline", run(-20, {close100(filled, 120)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(-20)})},
      // Another SELL 100 fills (net 0), the close is reported FILLED before its fills land: wait.
      // Its fills take the net to short 100, a residual; any missing: CLOSE_FILLS_MISSING.
      {"FilledAtZeroFillsLag/wait", run(0, {sell(2, filled, 100), close100(filled, 0)}, close9),
       kWaitClose},
      {"FilledAtZeroFillsLag/fills",
       run(-100, {sell(2, filled, 100), close100(filled, 100)}, close9), kWaitClose},
      {"FilledAtZeroFillsLag/deadline",
       run(-100, {sell(2, filled, 100), close100(filled, 100)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(-100)})},
      {"FilledAtZeroFillsLag/noFills",
       run(0, {sell(2, filled, 100), close100(filled, 0)}, close9_late), fills_missing(0)},
      {"FilledAtZeroFillsLag/partial",
       run(0, {sell(2, filled, 40), close100(filled, 60)}, close9_late), fills_missing(0)},
      // Ambiguous: SKIPPED_AMBIGUOUS, the close still unknown (its report: Report/AmbiguousFills).
      {"FilledAtZeroFillsLag/ambiguous",
       run(0, {sell(2, filled, 100), close100(filled, 0)}, close9_late, true),
       done({.state = skipped_ambiguous, .unknown = 1})},
      // A target SELL 20 reported FILLED before its fills land: no close until they do, within
      // the cancel deadline; then the close is sized from the net. Else ORDER_FILLS_MISSING, which
      // comes first before the close. An overfill is not missing.
      {"OrderFillsLag/wait", run(100, {lagging_target(0)}), kWaitCancels},
      {"OrderFillsLag/partial", run(90, {lagging_target(10)}), kWaitCancels},
      {"OrderFillsLag/filled", run(80, {sell(1, filled, 20)}), close(Side::sell, 80)},
      {"OrderFillsLag/deadline", run(100, {lagging_target(0)}, late),
       open100(Detail::order_fills_missing, {.unknown = 1})},
      {"OrderFillsLag/ambiguousWait", run(100, {lagging_target(0)}, {}, true), kWaitCancels},
      {"OrderFillsLag/ambiguous", run(100, {lagging_target(0)}, late, true),
       done({.state = skipped_ambiguous, .net = Quantity(100), .unknown = 1})},
      {"OrderFillsMissingBeforeUnknown", run(100, {lagging_target(0), sell(2, unknown, 30)}, late),
       open100(Detail::order_fills_missing, {.unknown = 2})},
      {"OrderFillsMissingBeforeCancelUnconfirmed",
       run(100, {with_cancel_unanswered(), lagging_added(0)}, sent_late),
       open100(Detail::order_fills_missing, {.not_final = 1, .unknown = 1})},
      {"OrderOverfill", run(70, {lagging_target(30)}), close(Side::sell, 70)},
      // Sent a cancel, then reported FILLED before its fills land: waited on, then
      // ORDER_FILLS_MISSING, not CANCEL_UNCONFIRMED.
      {"CancelSentThenFillsLag/wait", run(100, {lagging_target(0)}, sent), kWaitCancels},
      {"CancelSentThenFillsLag/deadline", run(100, {lagging_target(0)}, sent_late),
       open100(Detail::order_fills_missing, {.unknown = 1})},
      // Its fills land just as the cancel deadline passes: sized from the net they leave.
      {"OrderFillsLag/filledAtDeadline", run(80, {sell(1, filled, 20)}, late),
       close(Side::sell, 80)},
      // At net 0 it is still waited on, then ORDER_FILLS_MISSING, never NOTHING_TO_DO.
      {"OrderFillsLagAtZero/wait", run(0, {lagging_target(0)}), kWaitCancels},
      {"OrderFillsLagAtZero/deadline", run(0, {lagging_target(0)}, late),
       done({.state = incomplete_unknown, .detail = Detail::order_fills_missing, .unknown = 1})},
      // After the close fills, a SELL 20 added later is reported FILLED before its fills land: it
      // blocks CLOSED until the close deadline. Then ORDER_FILLS_MISSING at any net, after
      // CLOSE_FILLS_MISSING and before UNKNOWN_ORDER; ambiguous: counted as unknown.
      {"OrderFillsLagAfterClose/wait", run(0, {close100(filled, 100), lagging_added(0)}, close9),
       kWaitClose},
      {"OrderFillsLagAfterClose/deadline",
       run(0, {close100(filled, 100), lagging_added(0)}, close9_late),
       done({.state = incomplete_unknown, .detail = Detail::order_fills_missing, .unknown = 1})},
      {"OrderFillsLagAfterClose/filled",
       run(-20, {close100(filled, 100), sell(2, filled, 20)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(-20)})},
      {"CloseFillsMissingBeforeOrder",
       run(40, {close100(filled, 60), lagging_added(0)}, close9_late), fills_missing(40, 0, 2)},
      {"OrderFillsMissingAfterCloseBeforeUnknown",
       run(0, {close100(filled, 100), lagging_added(0), sell(3, unknown, 30)}, close9_late),
       done({.state = incomplete_unknown, .detail = Detail::order_fills_missing, .unknown = 2})},
      // An UNKNOWN or missing close is not waited on, but an order missing fills is; it comes
      // before UNKNOWN_ORDER, and both count as unknown.
      {"OrderFillsLagCloseUnknown/wait", run(100, {close100(unknown, 0), lagging_added(0)}, close9),
       kWaitClose},
      {"OrderFillsLagCloseUnknown/deadline",
       run(100, {close100(unknown, 0), lagging_added(0)}, close9_late),
       open100(Detail::order_fills_missing, {.unknown = 2})},
      {"OrderFillsLagCloseMissing/deadline", run(100, {lagging_added(0)}, close9_late),
       open100(Detail::order_fills_missing, {.unknown = 2})},
      // An overfill after the close is not missing: short 30, a residual at the close deadline.
      {"OrderOverfillAfterClose/wait", run(-30, {close100(filled, 100), lagging_added(30)}, close9),
       kWaitClose},
      {"OrderOverfillAfterClose/deadline",
       run(-30, {close100(filled, 100), lagging_added(30)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(-30)})},
      {"OrderFillsLagAfterClose/ambiguousWait",
       run(0, {close100(filled, 100), lagging_added(0)}, close9, true), kWaitClose},
      {"OrderFillsLagAfterClose/ambiguous",
       run(0, {close100(filled, 100), lagging_added(0)}, close9_late, true),
       done({.state = skipped_ambiguous, .unknown = 1})},
      // A close REJECTED, EXPIRED or CANCELLED with nothing filled by the close deadline: FAILED.
      {"CloseRejected/wait", run(100, {close100(rejected, 0)}, close9), kWaitClose},
      {"CloseRejected/deadline", run(100, {close100(rejected, 0)}, close9_late),
       done({.state = failed, .failure = Failure::close_rejected, .net = Quantity(100)})},
      {"CloseExpired", run(100, {close100(expired, 0)}, close9_late),
       done({.state = failed, .failure = Failure::close_expired, .net = Quantity(100)})},
      {"CloseCancelled", run(100, {close100(cancelled, 0)}, close9_late),
       done({.state = failed, .failure = Failure::close_cancelled, .net = Quantity(100)})},
      {"FilledNothing", run(100, {sq_close(9, filled, Side::sell, 0)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(100)})}, // FILLED: never FAILED
      // EXPIRED arrives before the close's fills of 60: wait, then a partial close's residual.
      {"ExpiredFillsLag/wait", run(100, {close100(expired, 0)}, close9), kWaitClose},
      {"ExpiredFillsLag/deadline", run(40, {close100(expired, 60)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(40)})},
      {"PartialThenRejected", run(40, {close100(rejected, 60)}, close9_late),
       done({.state = incomplete_residual, .net = Quantity(40)})},
      // A SELL 40 added after the close fills before it could be cancelled, taking the partial
      // close's 40 to net 0: the close is not FILLED, so wait for fills until the close deadline.
      {"PartialThenNetZero/wait", run(0, {close100(rejected, 60), sell(2, filled, 40)}, close9),
       kWaitClose},
      {"PartialThenNetZero/deadline",
       run(0, {close100(rejected, 60), sell(2, filled, 40)}, close9_late), done({.state = closed})},
      // Long 20: target SELL 20 cancelled, close SELL 20 sent, the target's late fill of 20, then
      // the close is REJECTED, EXPIRED or CANCELLED with nothing filled by the close deadline:
      // nothing left to close.
      {"RejectedThenNetZero/wait",
       run(0, {cancelled_target(20), sq_close(9, rejected, Side::sell, 20)}, close9), kWaitClose},
      {"RejectedThenNetZero/deadline",
       run(0, {cancelled_target(20), sq_close(9, rejected, Side::sell, 20)}, close9_late),
       done({.state = nothing_to_do, .cancelled = 1})},
      {"ExpiredThenNetZero",
       run(0, {cancelled_target(20), sq_close(9, expired, Side::sell, 20)}, close9_late),
       done({.state = nothing_to_do, .cancelled = 1})},
      {"CancelledThenNetZero",
       run(0, {cancelled_target(20), sq_close(9, cancelled, Side::sell, 20)}, close9_late),
       done({.state = nothing_to_do, .cancelled = 1})},
      // The broker reports the close filled above the fills received: fills missing at any net,
      // whatever its final status. Equal to them, or below (ignored): the outcome above stands.
      {"RejectedBrokerFilled/wait",
       run_cum(0, {cancelled_target(20), sq_close(9, rejected, Side::sell, 20)}, close9, 20),
       kWaitClose},
      {"RejectedBrokerFilled/deadline",
       run_cum(0, {cancelled_target(20), sq_close(9, rejected, Side::sell, 20)}, close9_late, 20),
       fills_missing(0, 1)},
      {"ExpiredBrokerFilled/wait", run_cum(100, {close100(expired, 0)}, close9, 100), kWaitClose},
      {"ExpiredBrokerFilled/deadline", run_cum(100, {close100(expired, 0)}, close9_late, 100),
       fills_missing(100)},
      {"CancelledBrokerFilled/wait", run_cum(40, {close100(cancelled, 60)}, close9, 80),
       kWaitClose},
      {"CancelledBrokerFilled/deadline", run_cum(40, {close100(cancelled, 60)}, close9_late, 80),
       fills_missing(40)},
      {"FilledBrokerAbove/wait", run_cum(0, {close100(filled, 100)}, close9, 120), kWaitClose},
      {"FilledBrokerAbove/deadline", run_cum(0, {close100(filled, 100)}, close9_late, 120),
       fills_missing(0)},
      {"BrokerFilledEqual/closed", run_cum(0, {close100(filled, 100)}, close9, 100),
       done({.state = closed})},
      {"BrokerFilledEqual/failed", run_cum(100, {close100(rejected, 0)}, close9_late, 0),
       done({.state = failed, .failure = Failure::close_rejected, .net = Quantity(100)})},
      {"BrokerFilledEqual/residual", run_cum(40, {close100(rejected, 60)}, close9_late, 60),
       done({.state = incomplete_residual, .net = Quantity(40)})},
      {"BrokerFilledEqual/nothingToDo",
       run_cum(0, {cancelled_target(20), sq_close(9, cancelled, Side::sell, 20)}, close9_late, 0),
       done({.state = nothing_to_do, .cancelled = 1})},
      {"BrokerFilledBelow", run_cum(0, {close100(filled, 100)}, close9, 60),
       done({.state = closed})},
      {"BrokerFilledBelow/residual", run_cum(40, {close100(rejected, 60)}, close9_late, 30),
       done({.state = incomplete_residual, .net = Quantity(40)})},
      // An unfilled final close at net 0 with another order still open at the deadline: never
      // NOTHING_TO_DO.
      {"RejectedAtZeroOrderOpen",
       run(0, {cancelled_target(20), sq_close(9, rejected, Side::sell, 20), sell(2, working, 20)},
           {.close_deadline_passed = true, .cancel_sent = kTwo, .close_order = 9}),
       done({.state = incomplete_unknown,
             .detail = Detail::cancel_unconfirmed,
             .cancelled = 1,
             .not_final = 1})},
      // A SELL 20 appearing after a REJECTED close is cancelled (D1), even after the close
      // deadline.
      {"RejectedNewOrder/cancel", run(100, {close100(rejected, 0), sell(2, working, 20)}, close9),
       cancel({2})},
      {"RejectedNewOrder/deadline",
       run(100, {close100(rejected, 0), sell(2, working, 20)}, close9_late), cancel({2})},
      // The fills wait comes first; then ambiguity, then an open or UNKNOWN platform order, come
      // before a bad close's FAILED.
      {"RejectedAmbiguous/wait", run(100, {close100(rejected, 0)}, close9, true), kWaitClose},
      {"RejectedAmbiguous", run(100, {close100(rejected, 0)}, close9_late, true),
       done({.state = skipped_ambiguous, .net = Quantity(100)})},
      {"RejectedOrderOpen",
       run(100, {close100(rejected, 0), sell(2, working, 20)},
           {.close_deadline_passed = true, .cancel_sent = kTwo, .close_order = 9}),
       open100(Detail::cancel_unconfirmed, {.not_final = 1})},
      {"RejectedOrderUnknown/wait", run(100, {close100(rejected, 0), sell(2, unknown, 20)}, close9),
       kWaitClose},
      {"RejectedOrderUnknown", run(100, {close100(rejected, 0), sell(2, unknown, 20)}, close9_late),
       open100(Detail::unknown_order, {.unknown = 1})},
      // The bucket turns ambiguous after the close: never CLOSED, even at net 0.
      {"AmbiguityAfterClose", run(0, {sq_close(9, filled, Side::sell, 100)}, close9, true),
       done({.state = skipped_ambiguous})},
      {"CloseRefused", run(100, {}, {.close_refused = RejectCode::internal}),
       done({.state = failed,
             .failure = Failure::close_refused,
             .refused = RejectCode::internal,
             .net = Quantity(100)})},
      // The close was refused, then a late fill took the net to 0: nothing left to close.
      {"RefusedThenNetZero", run(0, {}, {.close_refused = RejectCode::internal}),
       done({.state = nothing_to_do})},
      // A close that became UNKNOWN, or is missing from the input, is UNKNOWN.
      {"CloseUnknown", run(100, {sq_close(9, unknown, Side::sell, 100)}, close9),
       open100(Detail::unknown_order, {.unknown = 1})},
      {"CloseMissing", run(100, {}, close9), open100(Detail::unknown_order, {.unknown = 1})},
      // An UNKNOWN close is not waited on, but another open platform order is.
      {"CloseUnknownOrderOpen",
       run(100, {sq_close(9, unknown, Side::sell, 100), sell(2, working, 20)},
           {.cancel_sent = kTwo, .close_order = 9}),
       kWaitClose},
      // Ambiguous at net 0, its order cancelled (its report: Report/AmbiguousAtZero).
      {"AmbiguousAtZero", run(0, {sell(1, cancelled, 20)}, {}, true),
       done({.state = skipped_ambiguous, .cancelled = 1})},
      {"Int64Min", run(min, {}),
       done({.state = failed,
             .failure = Failure::close_refused,
             .refused = RejectCode::internal,
             .net = Quantity(min)})},
  };
  for (const StepRow &row : rows) {
    SCOPED_TRACE(row.name);
    expect_step(row.got, row.want);
  }
}

// The broker reports a final platform order (not the close) filled above its fills received:
// fills missing like a FILLED short one (part 3), whatever its final status. Equal: unaffected;
// below: ignored. Long 100 unless shown.
TEST(SquareOff, OrderBrokerFilled) {
  const SquareOffProgress late{.cancel_deadline_passed = true};
  const SquareOffProgress close9{.close_order = 9};
  const SquareOffProgress close9_late{.close_deadline_passed = true, .close_order = 9};
  const auto cum = [](std::uint64_t id, std::int64_t filled) {
    return std::vector{BrokerFilled{.engine_order_id = id, .filled = Quantity(filled)}};
  };
  const auto c1_20 = cum(1, 20);
  const auto c1_10 = cum(1, 10);
  const auto c1_5 = cum(1, 5);
  const auto c1_30 = cum(1, 30);
  const auto c1_40 = cum(1, 40);
  const auto c2_20 = cum(2, 20);
  const auto c2_0 = cum(2, 0);
  const auto c9_50 = cum(9, 50);
  const auto c9_100 = cum(9, 100);
  const auto c9_120 = cum(9, 120);
  const std::vector c1_twice{BrokerFilled{.engine_order_id = 1, .filled = Quantity(20)},
                             BrokerFilled{.engine_order_id = 1, .filled = Quantity(5)}};
  const std::vector c1_twice_reversed{c1_twice[1], c1_twice[0]};
  const Order added = sell(2, cancelled, 20); // a SELL 20 added after the close, cancelled unfilled
  const std::vector<StepRow> rows{
      // Before the close: the cancelled target is waited on, then ORDER_FILLS_MISSING, no close;
      // counted unknown, not cancelled.
      {"Cancelled/wait", run_bf(100, {cancelled_target(0)}, {}, c1_20), kWaitCancels},
      {"Cancelled/deadline", run_bf(100, {cancelled_target(0)}, late, c1_20),
       open100(Detail::order_fills_missing, {.unknown = 1})},
      {"Cancelled/filled", run_bf(80, {cancelled_target(20)}, {}, c1_20), close(Side::sell, 80)},
      {"Cancelled/partial", run_bf(90, {cancelled_target(10)}, late, c1_20),
       done({.state = incomplete_unknown,
             .detail = Detail::order_fills_missing,
             .net = Quantity(90),
             .unknown = 1})},
      {"Cancelled/ambiguous", run_bf(100, {cancelled_target(0)}, late, c1_20, true),
       done({.state = skipped_ambiguous, .net = Quantity(100), .unknown = 1})},
      {"Cancelled/twice", run_bf(90, {cancelled_target(10)}, {}, c1_twice), kWaitCancels},
      {"Cancelled/twiceReversed", run_bf(90, {cancelled_target(10)}, {}, c1_twice_reversed),
       kWaitCancels},
      {"Expired/deadline", run_bf(100, {sell(1, expired, 20)}, late, c1_20),
       open100(Detail::order_fills_missing, {.unknown = 1})},
      {"Rejected/wait", run_bf(100, {sell(1, rejected, 20)}, {}, c1_20), kWaitCancels},
      {"Equal", run_bf(90, {cancelled_target(10)}, {}, c1_10), close(Side::sell, 90)},
      {"Below", run_bf(90, {cancelled_target(10)}, {}, c1_5), close(Side::sell, 90)},
      {"Equal/atZero", run_bf(0, {cancelled_target(20)}, {}, c1_20),
       done({.state = nothing_to_do, .cancelled = 1})},
      {"OtherOrder", run_bf(100, {cancelled_target(0)}, {}, c2_20), close(Side::sell, 100)},
      {"WorkingNotMissing", run_bf(100, {sell(1, working, 20)}, {}, c1_20), cancel({1})},
      {"UnknownNotMissing", run_bf(100, {sell(1, unknown, 20)}, late, c1_20),
       open100(Detail::unknown_order, {.unknown = 1})},
      {"PendingSubmitNotMissing", run_bf(100, {sell(1, pending_submit, 20)}, late, c1_20),
       open100(Detail::cancel_not_sent, {.not_final = 1})},
      // Part 3's FILLED short stays missing with the broker at or below it; an overfill is not
      // missing unless the broker reports more.
      {"FilledShortBrokerBelow", run_bf(90, {lagging_target(10)}, late, c1_5),
       done({.state = incomplete_unknown,
             .detail = Detail::order_fills_missing,
             .net = Quantity(90),
             .unknown = 1})},
      {"OverfillBrokerEqual", run_bf(70, {lagging_target(30)}, {}, c1_30), close(Side::sell, 70)},
      {"OverfillBrokerAbove", run_bf(70, {lagging_target(30)}, {}, c1_40), kWaitCancels},
      {"BeforeUnknown", run_bf(100, {cancelled_target(0), sell(2, unknown, 30)}, late, c1_20),
       open100(Detail::order_fills_missing, {.unknown = 2})},
      // After the close: it blocks CLOSED until the close deadline, after CLOSE_FILLS_MISSING.
      {"AfterClose/wait", run_bf(0, {close100(filled, 100), added}, close9, c2_20), kWaitClose},
      {"AfterClose/deadline", run_bf(0, {close100(filled, 100), added}, close9_late, c2_20),
       done({.state = incomplete_unknown, .detail = Detail::order_fills_missing, .unknown = 1})},
      {"AfterClose/equal", run_bf(0, {close100(filled, 100), added}, close9, c2_0),
       done({.state = closed, .cancelled = 1})},
      {"CloseFillsMissingFirst", run_bf(40, {close100(filled, 60), added}, close9_late, c2_20),
       fills_missing(40, 0, 2)},
      // An entry for the close counts like close_broker_filled; with both, the higher counts.
      {"CloseEntry/wait", run_bf(0, {close100(filled, 100)}, close9, c9_120), kWaitClose},
      {"CloseEntry/deadline", run_bf(100, {close100(expired, 0)}, close9_late, c9_100),
       fills_missing(100)},
      {"CloseEntry/higher",
       run_bf(40, {close100(expired, 60)}, close9_late, c9_100, false, Quantity(50)),
       fills_missing(40)},
      {"CloseEntry/lower",
       run_bf(40, {close100(expired, 60)}, close9_late, c9_50, false, Quantity(100)),
       fills_missing(40)},
  };
  for (const StepRow &row : rows) {
    SCOPED_TRACE(row.name);
    expect_step(row.got, row.want);
  }
}

// After the close, an order added later (a SELL 20) is cancelled like any other, then waited on
// until the close deadline: CLOSED once it is cancelled, else CANCEL_UNCONFIRMED, never COMPLETE.
TEST(SquareOff, OpenOrderAfterCloseCancelled) {
  const Order close = sq_close(9, filled, Side::sell, 100);
  const SquareOffProgress sent{.cancel_sent = kTwo, .close_order = 9};
  const SquareOffProgress sent_late{
      .close_deadline_passed = true, .cancel_sent = kTwo, .close_order = 9};
  expect_step(run(0, {close, sell(2, working, 20)}, {.close_order = 9}), cancel({2}));
  expect_step(run(0, {close, sell(2, working, 20)}, sent), kWaitClose);
  const SquareOffStep closed_step = run(0, {close, sell(2, cancelled, 20)}, sent);
  expect_step(closed_step, done({.state = closed, .cancelled = 1}));
  EXPECT_TRUE(report_of(closed_step).complete);
  const SquareOffStep last = run(0, {close, sell(2, working, 20)}, sent_late);
  expect_step(
      last,
      done({.state = incomplete_unknown, .detail = Detail::cancel_unconfirmed, .not_final = 1}));
  EXPECT_FALSE(report_of(last).complete || report_of(last).engine_flat);
  expect_step(run(0, {close, sell(2, unknown, 20)}, {.close_order = 9}),
              done({.state = incomplete_unknown, .detail = Detail::unknown_order, .unknown = 1}));
}

// A done bucket's saved state and detail, as the manual shows them.
TEST(SquareOff, DescribesOutcome) {
  EXPECT_EQ(square_off_state_name(skipped_ambiguous), "SKIPPED_AMBIGUOUS");
  EXPECT_EQ(describe_square_off({.state = incomplete_unknown,
                                 .detail = IncompleteDetail::unknown_order,
                                 .cancelled = 1,
                                 .not_final = 1,
                                 .unknown = 1}),
            "1 platform orders cancelled, 1 not final, 1 unknown, UNKNOWN_ORDER");
  EXPECT_EQ(describe_square_off({.state = failed,
                                 .failure = SquareOffFailure::close_refused,
                                 .refused = RejectCode::internal,
                                 .net = Quantity(50)}),
            "0 platform orders cancelled, platform net 50, CLOSE_REFUSED (reject code 21)");
}

} // namespace
