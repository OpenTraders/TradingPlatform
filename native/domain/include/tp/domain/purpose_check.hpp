#pragma once

#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"

#include <expected>
#include <optional>

namespace tp::domain {

// What the engine knows about one bucket (account, instrument, product) when an order arrives.
struct BucketView {
  Quantity platform_net;              // signed net of the platform's own fills
  bool ambiguous = false;             // broker and platform positions have disagreed
  std::optional<Quantity> broker_net; // latest broker position; unknown until reported
  Quantity resting_opposite;          // remaining qty of non-final opposite-side platform orders
};

// The side and quantity the order is placed with. A full-position exit is sized here, once.
struct Resolved {
  Side side;
  Quantity quantity;
  friend constexpr bool operator==(const Resolved &, const Resolved &) noexcept = default;
};

// Steps 3 to 5 of the engine checks (ADR-0005, ADR-0006 A). Runs after validate() passed. A
// full-position quantity (|platform net|) still needs the caller's lot-size re-check (ADR-0005
// step 4, IMPL-213). broker_net and resting_opposite are used only in an ambiguous bucket.
[[nodiscard]] std::expected<Resolved, RejectCode> check_purpose(Purpose purpose, Side side,
                                                                std::optional<Quantity> quantity,
                                                                const BucketView &bucket) noexcept;

} // namespace tp::domain
