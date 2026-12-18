#pragma once

#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"
#include "tp/v1/common.pb.h"
#include "tp/v1/orders.pb.h"

#include <expected>
#include <string_view>

namespace tp::engine {

// Pure conversion between tp.v1 messages and the domain and engine types (IMPL-221): no I/O and
// no engine state. Nothing defaults: a required value that is absent, UNSPECIFIED or a number
// this build does not know, a bad decimal or a bad id is a Rejection with INVALID_ARGUMENT (also
// for a decoded ErrorCode), which the dispatcher replies as the request's error. A message that
// is absent reads as empty, so a missing Decimal or id is a bad one.
template <typename T> using Mapped = std::expected<T, Rejection>;

// The canonical text out ("100.05"); in, any valid text ("100.0500").
[[nodiscard]] Mapped<domain::Decimal> from_proto(const v1::Decimal &decimal);
[[nodiscard]] v1::Decimal to_proto(domain::Decimal decimal);
[[nodiscard]] Mapped<domain::InstrumentId> from_proto(const v1::InstrumentId &id);
[[nodiscard]] v1::InstrumentId to_proto(const domain::InstrumentId &id);
// Instrument and product are required; an empty or absent account defaults to `account`.
// Other accounts pass through: callers that accept only the engine's own must check it.
[[nodiscard]] Mapped<domain::BucketKey> from_proto(const v1::Bucket &bucket,
                                                   std::string_view account);
[[nodiscard]] v1::Bucket to_proto(const domain::BucketKey &bucket);

// The domain enums number their values as tp.v1 does (wire_enums_test pins it).
[[nodiscard]] Mapped<domain::Side> from_proto(v1::Side side);
[[nodiscard]] Mapped<domain::OrderType> from_proto(v1::OrderType type);
[[nodiscard]] Mapped<domain::Product> from_proto(v1::Product product);
[[nodiscard]] Mapped<domain::Purpose> from_proto(v1::Purpose purpose);
[[nodiscard]] Mapped<domain::OrderStatus> from_proto(v1::OrderStatus status);
[[nodiscard]] v1::Side to_proto(domain::Side side);
[[nodiscard]] v1::OrderType to_proto(domain::OrderType type);
[[nodiscard]] v1::Product to_proto(domain::Product product);
[[nodiscard]] v1::Purpose to_proto(domain::Purpose purpose);
[[nodiscard]] v1::OrderStatus to_proto(domain::OrderStatus status);

// Every RejectCode has its ErrorCode of the same number; UNSPECIFIED and the reserved OK have none.
[[nodiscard]] Mapped<domain::RejectCode> from_proto(v1::ErrorCode code);
[[nodiscard]] v1::ErrorCode to_proto(domain::RejectCode code);
[[nodiscard]] v1::Error to_proto(const Rejection &rejection);

// scope and deployment_id are the caller's; the request key is checked by the engine. Absent
// values stay absent, not zero. A submit needs the instrument and every enum; a modify needs
// engine_order_id in 1..INT64_MAX, and "at least one new value" is the engine's check.
[[nodiscard]] Mapped<SubmitCommand> from_proto(const v1::SubmitOrder &submit);
[[nodiscard]] Mapped<ModifyCommand> from_proto(const v1::ModifyOrder &modify);

// Values as requested, absent if not changed.
[[nodiscard]] v1::ModifyView modify_view(const ActionRecord &action);
// account is the engine's (an Order has none); the caller sets last_modify with modify_view.
[[nodiscard]] v1::OrderView to_proto(const domain::Order &order, std::string_view account);

} // namespace tp::engine
