#include "tp/domain/order.hpp"

#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <algorithm>
#include <optional>
#include <utility>

namespace tp::domain {

namespace {

// Status rank; see apply_update in order.hpp.
int rank(OrderStatus status) noexcept {
  switch (status) {
  case OrderStatus::pending_submit:
  case OrderStatus::unknown:
    return 0;
  case OrderStatus::working:
    return 1;
  case OrderStatus::partially_filled:
    return 2;
  case OrderStatus::filled:
  case OrderStatus::rejected:
  case OrderStatus::cancelled:
  case OrderStatus::expired:
    return 3;
  }
  std::unreachable();
}

} // namespace

bool names_other_order(const Order &order, const BrokerOrderUpdate &update) noexcept {
  return !update.broker_order_id.empty() && order.broker_order_id &&
         *order.broker_order_id != update.broker_order_id;
}

bool broker_known(const Order &order) noexcept {
  return rank(order.status) > 0 && order.broker_order_id.has_value();
}

Quantity fill_limit(const Order &order) noexcept {
  return is_terminal(order.status)
             ? order.resolved.quantity
             : std::max(order.resolved.quantity,
                        order.modify_quantity.value_or(order.resolved.quantity));
}

Quantity left(const Order &order) noexcept {
  if (is_terminal(order.status)) {
    return Quantity{};
  }
  // overfilled: none
  return std::max(fill_limit(order).sub(order.filled).value_or(Quantity{}), Quantity{});
}

bool settled(const Order &order, std::optional<Quantity> broker_filled) noexcept {
  return is_terminal(order.status) &&
         (order.status != OrderStatus::filled || order.filled >= order.resolved.quantity) &&
         (!broker_filled || order.filled >= *broker_filled);
}

UpdateOutcome apply_update(Order &order, const BrokerOrderUpdate &update) {
  if (names_other_order(order, update)) {
    return UpdateOutcome::conflict;
  }
  const bool names_id = !update.broker_order_id.empty(); // an empty id is no id
  if (is_terminal(order.status) && is_terminal(update.status) && order.status != update.status) {
    return UpdateOutcome::conflict;
  }
  const bool learns_id = names_id && !order.broker_order_id && rank(update.status) > 0;
  const bool newer = rank(update.status) > rank(order.status);
  if (!learns_id && !newer) {
    return UpdateOutcome::ignored_stale;
  }
  // Copied first, so a throw leaves no partial change.
  auto reason =
      newer && update.status == OrderStatus::rejected ? update.reject_reason : order.reject_reason;
  if (learns_id) {
    order.broker_order_id = update.broker_order_id;
  }
  order.reject_reason = std::move(reason);
  if (newer) {
    order.status = update.status;
    if (is_terminal(order.status)) {
      order.cancel_pending = false;
      order.cancel_unconfirmed = false;
    }
  }
  ++order.revision;
  return UpdateOutcome::applied;
}

} // namespace tp::domain
