#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace tp::domain {

FillOutcome apply_fill(Order &order, const Fill &fill, std::string_view broker_order_id) {
  if (!broker_order_id.empty() && order.broker_order_id &&
      *order.broker_order_id != broker_order_id) {
    return FillOutcome::invalid; // another broker order's fill
  }
  const std::pair applied{fill.quantity, fill.side};
  if (const auto known = order.fills.find(fill.broker_fill_id); known != order.fills.end()) {
    return known->second == applied ? FillOutcome::duplicate : FillOutcome::conflict;
  }
  if (fill.broker_fill_id.empty() || fill.quantity <= Quantity{} ||
      fill.side != order.resolved.side) {
    return FillOutcome::invalid;
  }
  const auto filled = order.filled.add(fill.quantity);
  if (!filled) {
    return FillOutcome::invalid;
  }
  const bool learns = !order.broker_order_id && !broker_order_id.empty();
  std::optional<std::string> learnt = // built before any change, as it may throw
      learns ? std::optional<std::string>{broker_order_id} : std::nullopt;
  order.fills.emplace(fill.broker_fill_id, applied); // first, so a throw leaves no partial change
  if (learns) {
    order.broker_order_id = std::move(learnt);
  }
  order.filled = *filled;
  const Quantity quantity = fill_limit(order);
  if (!is_terminal(order.status)) {
    const bool complete = order.filled >= quantity;
    order.status = complete ? OrderStatus::filled : OrderStatus::partially_filled;
    if (complete) {
      order.cancel_pending = order.cancel_unconfirmed = false;
    }
  }
  ++order.revision;
  return order.filled > quantity ? FillOutcome::applied_overfill : FillOutcome::applied;
}

bool apply_modify(Order &order, bool accepted, const OrderTerms &terms) {
  const bool live = !is_terminal(order.status);
  const Quantity quantity =
      accepted ? terms.quantity.value_or(order.resolved.quantity) : order.resolved.quantity;
  // FILLED at the new quantity: it went final under the pending one (fill_limit), so it takes it.
  const bool filled_at = order.status == OrderStatus::filled && order.filled == quantity;
  if (accepted && (live || filled_at)) {
    order.resolved.quantity = quantity;
    order.params = repriced(std::move(order.params), terms);
  }
  if (live && order.filled >= quantity) {
    order.status = OrderStatus::filled;
    order.cancel_pending = order.cancel_unconfirmed = false;
  }
  order.modify_pending = false;
  order.modify_quantity.reset();
  ++order.revision;
  return order.filled > quantity;
}

std::optional<bool> modify_shown(const Order &order, const OrderTerms &requested,
                                 OrderStatus status, const OrderTerms &reported, bool live_counts) {
  bool applied = true;
  bool kept = is_terminal(status);
  const auto compare = [&](const auto &wanted, const auto &current, const auto &shown) {
    if (wanted && wanted != current) { // a value the modify changes
      applied = applied && shown == wanted;
      kept = kept && shown == current;
    }
  };
  compare(requested.quantity, std::optional{order.resolved.quantity}, reported.quantity);
  compare(requested.price, order.params.price, reported.price);
  compare(requested.trigger, order.params.trigger, reported.trigger);
  if (applied) {
    return live_counts || is_terminal(status) ? std::optional{true} : std::nullopt;
  }
  return kept ? std::optional{false} : std::nullopt;
}

bool live_report_counts(std::int64_t at, bool guarded,
                        std::optional<std::int64_t> barrier_ns) noexcept {
  return at > 0 && (!guarded || (barrier_ns && at > *barrier_ns));
}

UpdateOutcome apply_report(Order &order, const BrokerOrderUpdate &update, const OrderTerms &terms,
                           bool applied, bool &overfill) {
  overfill = applied && apply_modify(order, true, terms);
  const UpdateOutcome outcome = apply_update(order, update);
  if (!applied) {
    overfill = apply_modify(order, false, terms);
  }
  return outcome;
}

bool terms_shown(const Order &order, const OrderTerms &reported) {
  return reported.quantity == order.resolved.quantity &&
         (!order.params.price || reported.price == order.params.price) &&
         (!order.params.trigger || reported.trigger == order.params.trigger);
}

std::optional<Quantity> add_fill(Quantity net, Side side, Quantity quantity) noexcept {
  const auto sum = side == Side::buy ? net.add(quantity) : net.sub(quantity);
  return sum ? std::optional{*sum} : std::nullopt;
}

} // namespace tp::domain
