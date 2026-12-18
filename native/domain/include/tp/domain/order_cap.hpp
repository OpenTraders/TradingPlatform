#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"

#include <expected>
#include <optional>

namespace tp::domain {

// Per-order cap, set by the tp-engine flags --max-order-qty and --max-order-value (IMPL-222, not
// yet available). Both limits must be > 0 and are inclusive: an order exactly at a limit passes.
struct OrderCap {
  Quantity max_quantity;
  Decimal max_value;
};

// Step 2 of the engine checks (ADR-0005), for every strategy order purpose; Square off closes
// are exempt (their caller does not call it). Preconditions: validate() passed and
// check_purpose() resolved the quantity (a full-position exit is capped at its resolved size).
// The reference price is the limit price, else the trigger for SL_M, else last_price (the last
// tick, for MARKET). First failure returned: quantity <= 0 -> INVALID_ARGUMENT (defensive);
// quantity > max -> CAP_QUANTITY; no reference price, or one <= 0 -> NO_REFERENCE_PRICE;
// quantity x price > max, or too large for a Decimal -> CAP_VALUE. Vectors: order_cap.tsv.
[[nodiscard]] std::expected<void, RejectCode> check_cap(const OrderCap &cap,
                                                        const OrderParams &params,
                                                        Quantity quantity,
                                                        std::optional<Decimal> last_price) noexcept;

} // namespace tp::domain
