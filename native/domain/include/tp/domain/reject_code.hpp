#pragma once

#include <cstdint>

namespace tp::domain {

// Why a request was not accepted. Mirrors tp.v1.ErrorCode (common.proto) value for value. There is
// no OK (ADR-0006), so values start at 2. Meanings: ADR-0005, ADR-0006 and ADR-0007.
enum class RejectCode : std::uint8_t {
  invalid_argument = 2,
  cap_quantity = 3,
  cap_value = 4,
  no_reference_price = 5,
  purpose_would_increase = 6,
  purpose_would_flip = 7,
  no_platform_position = 8,
  ambiguous_bucket = 9,
  ambiguous_exceeds_broker_position = 10,
  broker_position_unknown = 11,
  key_conflict = 12,
  busy = 13,
  algo_stopped = 14,
  not_started = 15,
  unknown_order = 16,
  not_cancellable = 17,
  action_pending = 18,
  protocol_incompatible = 19,
  rate_limited = 20,
  internal = 21,
  not_modifiable = 22,
  deployment_active = 23,
  square_off_running = 24,
};

} // namespace tp::domain
