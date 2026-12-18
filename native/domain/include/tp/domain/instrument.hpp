#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <compare>
#include <optional>
#include <string>
#include <string_view>

namespace tp::domain {

// Canonical instrument id "EXCHANGE:SYMBOL" (ADR-0005), e.g. "NSE:INFY" or "NFO:NIFTY26NOVFUT".
// EXCHANGE is [A-Z]+, SYMBOL is [A-Z0-9&._-]+, at most kMaxIdLength (ids.hpp) characters in all.
// Ids are exact: "nse:infy" is rejected, not rewritten.
class InstrumentId {
public:
  [[nodiscard]] static std::optional<InstrumentId> parse(std::string_view text);

  [[nodiscard]] std::string_view value() const noexcept { return value_; }

  friend auto operator<=>(const InstrumentId &, const InstrumentId &) = default;

private:
  explicit InstrumentId(std::string_view text) : value_(text) {}

  std::string value_;
};

// Positions and ambiguity are tracked per bucket (ADR-0005).
struct BucketKey {
  std::string account;
  InstrumentId instrument;
  Product product;

  friend auto operator<=>(const BucketKey &, const BucketKey &) = default;
};

// Trading rules of one instrument, looked up by its exact id. Prices are whole multiples of
// tick_size and quantities of lot_size.
struct InstrumentSpec {
  InstrumentId id;
  Decimal tick_size;
  Quantity lot_size;
};

} // namespace tp::domain
