#include "tp/engine/proto_mapping.hpp"

#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"
#include "tp/v1/common.pb.h"
#include "tp/v1/orders.pb.h"

#include <cstdint>
#include <expected>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace tp::engine {

namespace {

using domain::RejectCode;

std::unexpected<Rejection> invalid(std::string message) {
  return std::unexpected(
      Rejection{.code = RejectCode::invalid_argument, .message = std::move(message)});
}

// The value of E numbered wire, if it has one (first..last): the numbers are the same.
template <typename E> Mapped<E> checked(int wire, E last, std::string_view what, int first = 1) {
  if (wire < first || wire > std::to_underlying(last)) {
    return invalid(std::format("{} missing or unknown ({})", what, wire));
  }
  return static_cast<E>(wire);
}

template <typename W, typename E> W wire(E value) {
  return static_cast<W>(std::to_underlying(value));
}

// The first rejection among mapped, in order, if any.
template <typename... T> std::optional<Rejection> first_error(const Mapped<T> &...mapped) {
  std::optional<Rejection> error;
  ((error = (error || mapped) ? error : std::optional(mapped.error())), ...);
  return error;
}

// The quantity, price and trigger_price of in: absent stays absent; a present decimal must be
// valid.
template <typename M> Mapped<domain::OrderTerms> terms_from(const M &in) {
  using Price = Mapped<std::optional<domain::Decimal>>;
  const Price price = in.has_price() ? Price(from_proto(in.price())) : std::nullopt;
  const Price trigger =
      in.has_trigger_price() ? Price(from_proto(in.trigger_price())) : std::nullopt;
  if (auto error = first_error(price, trigger)) {
    return std::unexpected(std::move(*error));
  }
  return domain::OrderTerms{
      .quantity = in.has_quantity() ? std::optional(domain::Quantity(in.quantity())) : std::nullopt,
      .price = *price,
      .trigger = *trigger};
}

// Sets the terms in out that are present.
template <typename M> void set_terms(M &out, const domain::OrderTerms &terms) {
  if (terms.quantity) {
    out.set_quantity(terms.quantity->units());
  }
  if (terms.price) {
    *out.mutable_price() = to_proto(*terms.price);
  }
  if (terms.trigger) {
    *out.mutable_trigger_price() = to_proto(*terms.trigger);
  }
}

} // namespace

Mapped<domain::Decimal> from_proto(const v1::Decimal &decimal) {
  const auto parsed = domain::Decimal::parse(decimal.value());
  if (!parsed) {
    return invalid(
        std::format("bad decimal \"{}\": {}", decimal.value(), domain::to_string(parsed.error())));
  }
  return *parsed;
}

v1::Decimal to_proto(domain::Decimal decimal) {
  v1::Decimal out;
  out.set_value(decimal.to_string());
  return out;
}

Mapped<domain::InstrumentId> from_proto(const v1::InstrumentId &id) {
  auto parsed = domain::InstrumentId::parse(id.value());
  if (!parsed) {
    return invalid(std::format("bad instrument id \"{}\"", id.value()));
  }
  return std::move(*parsed);
}

v1::InstrumentId to_proto(const domain::InstrumentId &id) {
  v1::InstrumentId out;
  out.set_value(std::string(id.value()));
  return out;
}

Mapped<domain::BucketKey> from_proto(const v1::Bucket &bucket, std::string_view account) {
  auto instrument = from_proto(bucket.instrument());
  auto product = from_proto(bucket.product());
  if (!instrument || !product) {
    return std::unexpected(instrument ? product.error() : instrument.error());
  }
  return domain::BucketKey{.account =
                               bucket.account().empty() ? std::string(account) : bucket.account(),
                           .instrument = std::move(*instrument),
                           .product = *product};
}

v1::Bucket to_proto(const domain::BucketKey &bucket) {
  v1::Bucket out;
  out.set_account(bucket.account);
  *out.mutable_instrument() = to_proto(bucket.instrument);
  out.set_product(to_proto(bucket.product));
  return out;
}

Mapped<domain::Side> from_proto(v1::Side side) { return checked(side, domain::Side::sell, "side"); }
Mapped<domain::OrderType> from_proto(v1::OrderType type) {
  return checked(type, domain::OrderType::sl_m, "order_type");
}
Mapped<domain::Product> from_proto(v1::Product product) {
  return checked(product, domain::Product::normal, "product");
}
Mapped<domain::Purpose> from_proto(v1::Purpose purpose) {
  return checked(purpose, domain::Purpose::target, "purpose");
}
Mapped<domain::OrderStatus> from_proto(v1::OrderStatus status) {
  return checked(status, domain::OrderStatus::unknown, "order_status");
}

v1::Side to_proto(domain::Side side) { return wire<v1::Side>(side); }
v1::OrderType to_proto(domain::OrderType type) { return wire<v1::OrderType>(type); }
v1::Product to_proto(domain::Product product) { return wire<v1::Product>(product); }
v1::Purpose to_proto(domain::Purpose purpose) { return wire<v1::Purpose>(purpose); }
v1::OrderStatus to_proto(domain::OrderStatus status) { return wire<v1::OrderStatus>(status); }

Mapped<RejectCode> from_proto(v1::ErrorCode code) {
  return checked(code, RejectCode::square_off_running, "error_code",
                 std::to_underlying(RejectCode::invalid_argument));
}

v1::ErrorCode to_proto(RejectCode code) { return wire<v1::ErrorCode>(code); }

v1::Error to_proto(const Rejection &rejection) {
  v1::Error out;
  out.set_code(to_proto(rejection.code));
  out.set_message(rejection.message);
  return out;
}

Mapped<SubmitCommand> from_proto(const v1::SubmitOrder &submit) {
  auto instrument = from_proto(submit.instrument());
  const auto product = from_proto(submit.product());
  const auto side = from_proto(submit.side());
  const auto type = from_proto(submit.order_type());
  const auto purpose = from_proto(submit.purpose());
  const auto terms = terms_from(submit);
  if (auto error = first_error(instrument, product, side, type, purpose, terms)) {
    return std::unexpected(std::move(*error));
  }
  return SubmitCommand{.scope = {},
                       .request_key = submit.request_key(),
                       .params = {.instrument = std::move(*instrument),
                                  .product = *product,
                                  .side = *side,
                                  .type = *type,
                                  .purpose = *purpose,
                                  .quantity = terms->quantity,
                                  .price = terms->price,
                                  .trigger = terms->trigger}};
}

Mapped<ModifyCommand> from_proto(const v1::ModifyOrder &modify) {
  if (modify.engine_order_id() == 0 ||
      modify.engine_order_id() > std::numeric_limits<std::int64_t>::max()) {
    return invalid(
        std::format("engine_order_id missing or out of range ({})", modify.engine_order_id()));
  }
  return terms_from(modify).transform([&](const domain::OrderTerms &terms) {
    return ModifyCommand{.scope = {},
                         .request_key = modify.request_key(),
                         .engine_order_id = modify.engine_order_id(),
                         .quantity = terms.quantity,
                         .price = terms.price,
                         .trigger = terms.trigger};
  });
}

v1::ModifyView modify_view(const ActionRecord &action) {
  v1::ModifyView out;
  const OrderAction &modify = action.action;
  if (modify.request_key) {
    out.set_request_key(std::string(modify.request_key->value()));
  }
  // ModifyStatus numbers ActionStatus from 1 (0 is UNSPECIFIED).
  out.set_status(static_cast<v1::ModifyStatus>(std::to_underlying(modify.status) + 1));
  set_terms(out, {.quantity = modify.quantity, .price = modify.price, .trigger = modify.trigger});
  if (!action.reject_reason.empty()) {
    out.set_reject_reason(action.reject_reason);
  }
  return out;
}

v1::OrderView to_proto(const domain::Order &order, std::string_view account) {
  v1::OrderView out;
  out.set_engine_order_id(order.engine_order_id);
  out.set_revision(order.revision);
  out.set_scope(order.scope == kOperatorScope ? v1::ORDER_SCOPE_OPERATOR
                                              : v1::ORDER_SCOPE_STRATEGY);
  out.set_request_key(std::string(order.request_key.value()));
  const domain::OrderParams &params = order.params;
  *out.mutable_bucket() = to_proto(domain::BucketKey{
      .account = std::string(account), .instrument = params.instrument, .product = params.product});
  out.set_side(to_proto(order.resolved.side));
  out.set_order_type(to_proto(params.type));
  out.set_purpose(to_proto(params.purpose));
  set_terms(
      out, {.quantity = order.resolved.quantity, .price = params.price, .trigger = params.trigger});
  out.set_status(to_proto(order.status));
  out.set_filled_quantity(order.filled.units());
  if (order.broker_order_id) {
    out.set_broker_order_id(*order.broker_order_id);
  }
  if (order.reject_reason) {
    out.set_reject_reason(*order.reject_reason);
  }
  out.set_cancel_pending(order.cancel_pending);
  out.set_cancel_unconfirmed(order.cancel_unconfirmed);
  out.set_modify_pending(order.modify_pending);
  return out;
}

} // namespace tp::engine
