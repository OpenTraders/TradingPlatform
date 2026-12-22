#include "tp/engine/proto_mapping.hpp"

#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/v1/common.pb.h"

#include <expected>
#include <format>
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

} // namespace tp::engine
