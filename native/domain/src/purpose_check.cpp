#include "tp/domain/purpose_check.hpp"

#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"

#include <expected>
#include <optional>

namespace tp::domain {

namespace {

// |net| for a position on the given side; |INT64_MIN| does not fit.
std::expected<Quantity, QuantityError> size_of(Quantity net, bool long_pos) noexcept {
  return long_pos ? std::expected<Quantity, QuantityError>(net) : Quantity{}.sub(net);
}

} // namespace

std::expected<Resolved, RejectCode> check_purpose(Purpose purpose, Side side,
                                                  std::optional<Quantity> quantity,
                                                  const BucketView &bucket) noexcept {
  using enum RejectCode;
  // validate() refuses a quantity <= 0 and an `order` without one; never size an entry here.
  if (quantity && *quantity <= Quantity{}) {
    return std::unexpected(invalid_argument);
  }
  if (purpose == Purpose::order) { // limited only by the cap
    if (!quantity) {
      return std::unexpected(invalid_argument);
    }
    return Resolved{.side = side, .quantity = *quantity};
  }
  if (!quantity && bucket.ambiguous) {
    return std::unexpected(ambiguous_bucket);
  }
  const Quantity net = bucket.platform_net;
  if (net == Quantity{}) {
    return std::unexpected(no_platform_position);
  }
  const bool long_pos = net > Quantity{};
  if (side != (long_pos ? Side::sell : Side::buy)) {
    return std::unexpected(purpose_would_increase);
  }
  const auto size = size_of(net, long_pos);
  if (!size) {
    return std::unexpected(internal);
  }
  if (!quantity) {
    return Resolved{.side = side, .quantity = *size};
  }
  if (*quantity > *size) {
    return std::unexpected(purpose_would_flip);
  }
  if (!bucket.ambiguous) { // resting exits are not reserved in a clear bucket
    return Resolved{.side = side, .quantity = *quantity};
  }
  // Ambiguous bucket (ADR-0005 step 5): the exit plus the resting opposite-side exits must fit
  // within both positions, and the broker's must be on the same side, so the account never flips.
  if (!bucket.broker_net) {
    return std::unexpected(broker_position_unknown);
  }
  const Quantity broker = *bucket.broker_net;
  if (long_pos ? broker <= Quantity{} : broker >= Quantity{}) {
    return std::unexpected(ambiguous_exceeds_broker_position);
  }
  const auto exits = quantity->add(bucket.resting_opposite);
  const auto broker_size = size_of(broker, long_pos);
  if (bucket.resting_opposite < Quantity{} || !exits || !broker_size) {
    return std::unexpected(internal);
  }
  if (*exits > *broker_size) {
    return std::unexpected(ambiguous_exceeds_broker_position);
  }
  if (*exits > *size) {
    return std::unexpected(purpose_would_flip);
  }
  return Resolved{.side = side, .quantity = *quantity};
}

} // namespace tp::domain
