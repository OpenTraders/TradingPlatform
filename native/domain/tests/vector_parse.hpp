#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

// Field parsers for the shared tests/vectors/*.tsv files. A bad field is reported as a test
// failure and parsed as a default value, so the rest of the row still runs.
namespace tp::domain::test {

// For std::optional and std::expected results.
template <typename V> auto must(V value, std::string_view text) {
  EXPECT_TRUE(value.has_value()) << "bad value: '" << text << "'";
  return value.value_or(typename V::value_type{});
}

template <typename Int> Int integer(std::string_view text) {
  Int value = 0;
  const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
  EXPECT_TRUE(ec == std::errc{} && ptr == text.data() + text.size())
      << "not an integer: '" << text << "'";
  return value;
}

inline Quantity quantity(std::string_view text) { return Quantity(integer<std::int64_t>(text)); }

inline Decimal decimal(std::string_view text) { return must(Decimal::parse(text), text); }

// "-" means no value.
inline std::optional<Quantity> quantity_or_none(std::string_view text) {
  return text == "-" ? std::nullopt : std::optional{quantity(text)};
}

inline std::optional<Decimal> decimal_or_none(std::string_view text) {
  return text == "-" ? std::nullopt : std::optional{decimal(text)};
}

// The tp.v1.ErrorCode name without its ERROR_CODE_ prefix, e.g. CAP_VALUE.
inline RejectCode reject_code(std::string_view name) {
  using enum RejectCode;
  static constexpr std::array<std::pair<std::string_view, RejectCode>, 23> kNames{{
      {"INVALID_ARGUMENT", invalid_argument},
      {"CAP_QUANTITY", cap_quantity},
      {"CAP_VALUE", cap_value},
      {"NO_REFERENCE_PRICE", no_reference_price},
      {"PURPOSE_WOULD_INCREASE", purpose_would_increase},
      {"PURPOSE_WOULD_FLIP", purpose_would_flip},
      {"NO_PLATFORM_POSITION", no_platform_position},
      {"AMBIGUOUS_BUCKET", ambiguous_bucket},
      {"AMBIGUOUS_EXCEEDS_BROKER_POSITION", ambiguous_exceeds_broker_position},
      {"BROKER_POSITION_UNKNOWN", broker_position_unknown},
      {"KEY_CONFLICT", key_conflict},
      {"BUSY", busy},
      {"ALGO_STOPPED", algo_stopped},
      {"NOT_STARTED", not_started},
      {"UNKNOWN_ORDER", unknown_order},
      {"NOT_CANCELLABLE", not_cancellable},
      {"ACTION_PENDING", action_pending},
      {"PROTOCOL_INCOMPATIBLE", protocol_incompatible},
      {"RATE_LIMITED", rate_limited},
      {"INTERNAL", internal},
      {"NOT_MODIFIABLE", not_modifiable},
      {"DEPLOYMENT_ACTIVE", deployment_active},
      {"SQUARE_OFF_RUNNING", square_off_running},
  }};
  // Values run without gaps from 2 to square_off_running, the last; a new last one needs a row.
  static_assert(kNames.size() == std::to_underlying(square_off_running) - 1);
  const auto *found =
      std::ranges::find(kNames, name, &std::pair<std::string_view, RejectCode>::first);
  EXPECT_NE(found, kNames.end()) << "unknown reject code: '" << name << "'";
  return found == kNames.end() ? internal : found->second;
}

} // namespace tp::domain::test
