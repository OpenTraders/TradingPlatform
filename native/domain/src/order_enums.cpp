#include "tp/domain/order_enums.hpp"

#include <optional>
#include <string_view>
#include <utility>

namespace tp::domain {

namespace {

// The enumerator in 1..last whose to_string is text, if any.
template <typename E> std::optional<E> find_name(std::string_view text, E last) noexcept {
  for (int n = 1; n <= std::to_underlying(last); ++n) {
    if (to_string(static_cast<E>(n)) == text) {
      return static_cast<E>(n);
    }
  }
  return std::nullopt;
}

} // namespace

std::string_view to_string(Side side) noexcept {
  switch (side) {
  case Side::buy:
    return "buy";
  case Side::sell:
    return "sell";
  }
  std::unreachable();
}

std::string_view to_string(OrderType type) noexcept {
  switch (type) {
  case OrderType::market:
    return "market";
  case OrderType::limit:
    return "limit";
  case OrderType::sl:
    return "sl";
  case OrderType::sl_m:
    return "sl_m";
  }
  std::unreachable();
}

std::string_view to_string(Product product) noexcept {
  switch (product) {
  case Product::intraday:
    return "intraday";
  case Product::delivery:
    return "delivery";
  case Product::normal:
    return "normal";
  }
  std::unreachable();
}

std::string_view to_string(Purpose purpose) noexcept {
  switch (purpose) {
  case Purpose::order:
    return "order";
  case Purpose::close:
    return "close";
  case Purpose::stoploss:
    return "stoploss";
  case Purpose::target:
    return "target";
  }
  std::unreachable();
}

std::string_view to_string(OrderStatus status) noexcept {
  switch (status) {
  case OrderStatus::pending_submit:
    return "pending_submit";
  case OrderStatus::working:
    return "working";
  case OrderStatus::partially_filled:
    return "partially_filled";
  case OrderStatus::filled:
    return "filled";
  case OrderStatus::rejected:
    return "rejected";
  case OrderStatus::cancelled:
    return "cancelled";
  case OrderStatus::expired:
    return "expired";
  case OrderStatus::unknown:
    return "unknown";
  }
  std::unreachable();
}

std::optional<Side> parse_side(std::string_view text) noexcept {
  return find_name(text, Side::sell);
}

std::optional<OrderType> parse_order_type(std::string_view text) noexcept {
  return find_name(text, OrderType::sl_m);
}

std::optional<Product> parse_product(std::string_view text) noexcept {
  return find_name(text, Product::normal);
}

std::optional<Purpose> parse_purpose(std::string_view text) noexcept {
  return find_name(text, Purpose::target);
}

std::optional<OrderStatus> parse_order_status(std::string_view text) noexcept {
  return find_name(text, OrderStatus::unknown);
}

bool is_terminal(OrderStatus status) noexcept {
  switch (status) {
  case OrderStatus::filled:
  case OrderStatus::rejected:
  case OrderStatus::cancelled:
  case OrderStatus::expired:
    return true;
  case OrderStatus::pending_submit:
  case OrderStatus::working:
  case OrderStatus::partially_filled:
  case OrderStatus::unknown:
    return false;
  }
  std::unreachable();
}

} // namespace tp::domain
