#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace tp::domain {

// The enums below mirror schemas/tp/v1/common.proto value for value; *_UNSPECIFIED is wire-only.
// Names are the proto names without the prefix, in lower case ("sl_m", "pending_submit").
// There is no unspecified value: map wire *_UNSPECIFIED and unknown numbers before converting.
enum class Side : std::uint8_t { buy = 1, sell = 2 };
enum class OrderType : std::uint8_t { market = 1, limit = 2, sl = 3, sl_m = 4 };
enum class Product : std::uint8_t { intraday = 1, delivery = 2, normal = 3 };
enum class Purpose : std::uint8_t { order = 1, close = 2, stoploss = 3, target = 4 };
enum class OrderStatus : std::uint8_t {
  pending_submit = 1,
  working = 2,
  partially_filled = 3,
  filled = 4,
  rejected = 5,
  cancelled = 6,
  expired = 7,
  unknown = 8,
};

[[nodiscard]] std::string_view to_string(Side side) noexcept;
[[nodiscard]] std::string_view to_string(OrderType type) noexcept;
[[nodiscard]] std::string_view to_string(Product product) noexcept;
[[nodiscard]] std::string_view to_string(Purpose purpose) noexcept;
[[nodiscard]] std::string_view to_string(OrderStatus status) noexcept;

// Exact, case-sensitive inverse of to_string; any other text is nullopt.
[[nodiscard]] std::optional<Side> parse_side(std::string_view text) noexcept;
[[nodiscard]] std::optional<OrderType> parse_order_type(std::string_view text) noexcept;
[[nodiscard]] std::optional<Product> parse_product(std::string_view text) noexcept;
[[nodiscard]] std::optional<Purpose> parse_purpose(std::string_view text) noexcept;
[[nodiscard]] std::optional<OrderStatus> parse_order_status(std::string_view text) noexcept;

// FILLED, REJECTED, CANCELLED and EXPIRED are final (ADR-0004); UNKNOWN is not.
[[nodiscard]] bool is_terminal(OrderStatus status) noexcept;

} // namespace tp::domain
