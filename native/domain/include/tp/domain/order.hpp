#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace tp::domain {

// One platform order as the engine keeps it (ADR-0004). The flags never change the status.
struct Order { // NOLINT(cppcoreguidelines-pro-type-member-init): no default params or key
  std::uint64_t engine_order_id = 0;
  std::string scope; // request-key scope: the strategy id, or "operator" (ADR-0004, ADR-0007)
  RequestKey request_key;
  // As sent, but price and trigger are the current ones (a confirmed modify sets them); an omitted
  // quantity stays omitted.
  OrderParams params;
  Resolved resolved; // side, and the current quantity: as placed, or as a confirmed modify set it
  OrderStatus status = OrderStatus::pending_submit;
  std::optional<std::string> broker_order_id; // absent until the broker names the order
  Quantity filled = Quantity(0);              // sum of deduplicated fills only (IMPL-231)
  // NOLINTNEXTLINE(readability-redundant-member-init): `{}` for gcc -Wmissing-field-initializers
  std::map<std::string, std::pair<Quantity, Side>> fills{}; // quantity and side by fill id
  bool cancel_pending = false;
  bool cancel_unconfirmed = false; // cancel got no answer by the dispatch deadline; never resent
  bool modify_pending = false;
  // The new quantity of a modify not confirmed yet (pending or UNKNOWN): the order may fill up to
  // it. In memory only, from the modify's action.
  std::optional<Quantity> modify_quantity{}; // NOLINT(readability-redundant-member-init): see fills
  std::uint64_t revision = 0;                // increases on every change
  // NOLINTNEXTLINE(readability-redundant-member-init): see fills
  std::optional<std::string> reject_reason{}; // the broker's, kept only for REJECTED
  friend bool operator==(const Order &, const Order &) = default;
};

// The broker's report of an order's status, already matched to the order by broker order id or
// tag (IMPL-214). Its cumulative filled quantity is informational: quantities come only from fills.
struct BrokerOrderUpdate {
  std::string broker_order_id;
  OrderStatus status;
  Quantity filled;
  // NOLINTNEXTLINE(readability-redundant-member-init): see Order::fills
  std::optional<std::string> reject_reason{}; // the broker's reason, for REJECTED
};

// One execution at the broker, already matched to the order (IMPL-214). See apply_fill.
struct Fill {
  std::string broker_fill_id;
  Side side;
  Quantity quantity;
  Decimal price;
  std::int64_t provider_ns; // broker's fill time, nanoseconds since the Unix epoch (UTC)
  friend bool operator==(const Fill &, const Fill &) = default;
};

enum class UpdateOutcome : std::uint8_t {
  applied,       // status moved forward or broker order id learned; revision increased
  ignored_stale, // no newer evidence; no change
  conflict,      // contradicts the order (other broker order id, or another final status)
};

// Moves the status only forward. Rank: PENDING_SUBMIT and UNKNOWN (never broker-reported, so no
// evidence) < WORKING < PARTIALLY_FILLED < final. An order without a broker order id learns it even
// from a stale update (fills may come first); an empty id is absent. Never changes filled. A final
// status clears cancel_pending and cancel_unconfirmed. Only `applied` changes the order (strong
// exception guarantee). Moving to REJECTED takes the update's reject_reason.
[[nodiscard]] UpdateOutcome apply_update(Order &order, const BrokerOrderUpdate &update);

// Whether update names a broker order id other than the order's (an empty id names none).
[[nodiscard]] bool names_other_order(const Order &order, const BrokerOrderUpdate &update) noexcept;

// Whether the broker knows the order: reported (not PENDING_SUBMIT or UNKNOWN) with a broker order
// id. Only such an order can be cancelled.
[[nodiscard]] bool broker_known(const Order &order) noexcept;

// What the order may fill up to: resolved.quantity, but while it is not final, the larger of that
// and modify_quantity, as the broker may apply a pending increase before it answers.
[[nodiscard]] Quantity fill_limit(const Order &order) noexcept;

// What may still fill: none if final, else fill_limit less filled, at least 0. Q4 counts it for
// resting exits.
[[nodiscard]] Quantity left(const Order &order) noexcept;

// Whether the order is final with all its fills (D5): as many as its quantity if FILLED, and at
// least broker_filled, the cumulative filled quantity of its latest final broker update, if any.
[[nodiscard]] bool settled(const Order &order, std::optional<Quantity> broker_filled) noexcept;

enum class FillOutcome : std::uint8_t {
  applied,          // added to filled; revision increased
  applied_overfill, // applied; filled now exceeds the order quantity (bucket OVERFILL, IMPL-233)
  duplicate,        // fill id already applied with the same quantity and side; no change
  conflict,         // fill id already applied with another quantity or side; no change
  invalid,          // empty id, quantity <= 0, other side or broker order id, overflow; no change
};

// Adds the fill to filled once per broker fill id; a known id is checked first (duplicate or
// conflict). Never dropped for being too large: filled may exceed fill_limit, the order's
// quantity (with a pending modify's, if larger). A non-final status, even before ack,
// moves to PARTIALLY_FILLED, or FILLED once filled reaches it (clearing both cancel flags); a final
// status is kept; an order without a broker order id gets broker_order_id, if any. Only applied
// outcomes change the order (strong exception guarantee).
[[nodiscard]] FillOutcome apply_fill(Order &order, const Fill &fill,
                                     std::string_view broker_order_id = {});

// A modify's answer (IMPL-234). Accepted, the broker applied terms: a live order takes them as its
// current terms (resolved.quantity, and price and trigger: repriced), as does one FILLED at the
// new quantity (it went final under it); refused, or another final order, keeps its own. Then, as
// apply_fill, a live order filled up to its quantity is FILLED (clearing both cancel flags). Clears
// modify_pending and modify_quantity. Returns whether filled exceeds the answer's quantity: the
// new one if accepted (even for a final order), else the current one.
[[nodiscard]] bool apply_modify(Order &order, bool accepted, const OrderTerms &terms);

// What a broker report (its status and the order's current terms) shows of an open modify of order
// to requested (IMPL-251): true applied, false not applied, nullopt neither (it stays open: fails
// safe). Only the values the modify changes count: applied when the report shows each as
// requested; not applied when the report is final and shows each as the order's current one. A
// live order still showing its current values is no evidence (the report may predate the modify),
// nor is a report without a value the modify changes, nor a live one shown applied unless
// live_counts (live_report_counts).
[[nodiscard]] std::optional<bool> modify_shown(const Order &order, const OrderTerms &requested,
                                               OrderStatus status, const OrderTerms &reported,
                                               bool live_counts = true);

// Whether a live report at provider_ns at may show a modify applied: it has a provider_ns and,
// once guarded (a modify of the order was confirmed, or one was open at a restart), is newer than
// barrier_ns, the latest report since then showing the confirmed terms (none: no report counts),
// as an older one may show terms from before (100 -> 80 -> 100 shows 100).
[[nodiscard]] bool live_report_counts(std::int64_t at, bool guarded,
                                      std::optional<std::int64_t> barrier_ns) noexcept;

// update applied to order (apply_update) with the verdict of its open modify to terms: applied, it
// takes them before the update, so a final order gets the new quantity; not applied, the modify
// ends after it. overfill: whether the verdict leaves filled above the order's quantity.
[[nodiscard]] UpdateOutcome apply_report(Order &order, const BrokerOrderUpdate &update,
                                         const OrderTerms &terms, bool applied, bool &overfill);

// Whether a broker report's terms show the order's current ones: its quantity, and its price and
// trigger if it has them.
[[nodiscard]] bool terms_shown(const Order &order, const OrderTerms &reported);

// A signed net after a fill of quantity on side (buys add, sells subtract); nullopt on overflow.
[[nodiscard]] std::optional<Quantity> add_fill(Quantity net, Side side, Quantity quantity) noexcept;

} // namespace tp::domain
