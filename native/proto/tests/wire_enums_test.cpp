// Guards the 1:1 mapping between the domain order enums and RejectCode and tp.v1 (common.proto).
// tp_domain stays free of protobuf; only this test sees both.
#include "tp/domain/order_enums.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/v1/common.pb.h"

#include <google/protobuf/descriptor.h>
#include <gtest/gtest.h>
#include <optional>
#include <string_view>
#include <utility>

namespace {

using namespace tp::domain;

static_assert(std::to_underlying(Side::buy) == tp::v1::SIDE_BUY);
static_assert(std::to_underlying(Side::sell) == tp::v1::SIDE_SELL);
static_assert(std::to_underlying(OrderType::market) == tp::v1::ORDER_TYPE_MARKET);
static_assert(std::to_underlying(OrderType::limit) == tp::v1::ORDER_TYPE_LIMIT);
static_assert(std::to_underlying(OrderType::sl) == tp::v1::ORDER_TYPE_SL);
static_assert(std::to_underlying(OrderType::sl_m) == tp::v1::ORDER_TYPE_SL_M);
static_assert(std::to_underlying(Product::intraday) == tp::v1::PRODUCT_INTRADAY);
static_assert(std::to_underlying(Product::delivery) == tp::v1::PRODUCT_DELIVERY);
static_assert(std::to_underlying(Product::normal) == tp::v1::PRODUCT_NORMAL);
static_assert(std::to_underlying(Purpose::order) == tp::v1::PURPOSE_ORDER);
static_assert(std::to_underlying(Purpose::close) == tp::v1::PURPOSE_CLOSE);
static_assert(std::to_underlying(Purpose::stoploss) == tp::v1::PURPOSE_STOPLOSS);
static_assert(std::to_underlying(Purpose::target) == tp::v1::PURPOSE_TARGET);
static_assert(std::to_underlying(OrderStatus::pending_submit) ==
              tp::v1::ORDER_STATUS_PENDING_SUBMIT);
static_assert(std::to_underlying(OrderStatus::working) == tp::v1::ORDER_STATUS_WORKING);
static_assert(std::to_underlying(OrderStatus::partially_filled) ==
              tp::v1::ORDER_STATUS_PARTIALLY_FILLED);
static_assert(std::to_underlying(OrderStatus::filled) == tp::v1::ORDER_STATUS_FILLED);
static_assert(std::to_underlying(OrderStatus::rejected) == tp::v1::ORDER_STATUS_REJECTED);
static_assert(std::to_underlying(OrderStatus::cancelled) == tp::v1::ORDER_STATUS_CANCELLED);
static_assert(std::to_underlying(OrderStatus::expired) == tp::v1::ORDER_STATUS_EXPIRED);
static_assert(std::to_underlying(OrderStatus::unknown) == tp::v1::ORDER_STATUS_UNKNOWN);

// RejectCode values, one by one. using enum keeps each on one line.
using enum RejectCode;
using enum tp::v1::ErrorCode;
constexpr bool same(RejectCode code, tp::v1::ErrorCode wire) {
  return std::to_underlying(code) == wire;
}
static_assert(same(invalid_argument, ERROR_CODE_INVALID_ARGUMENT));
static_assert(same(cap_quantity, ERROR_CODE_CAP_QUANTITY));
static_assert(same(cap_value, ERROR_CODE_CAP_VALUE));
static_assert(same(no_reference_price, ERROR_CODE_NO_REFERENCE_PRICE));
static_assert(same(purpose_would_increase, ERROR_CODE_PURPOSE_WOULD_INCREASE));
static_assert(same(purpose_would_flip, ERROR_CODE_PURPOSE_WOULD_FLIP));
static_assert(same(no_platform_position, ERROR_CODE_NO_PLATFORM_POSITION));
static_assert(same(ambiguous_bucket, ERROR_CODE_AMBIGUOUS_BUCKET));
static_assert(same(ambiguous_exceeds_broker_position,
                   ERROR_CODE_AMBIGUOUS_EXCEEDS_BROKER_POSITION));
static_assert(same(broker_position_unknown, ERROR_CODE_BROKER_POSITION_UNKNOWN));
static_assert(same(key_conflict, ERROR_CODE_KEY_CONFLICT));
static_assert(same(busy, ERROR_CODE_BUSY));
static_assert(same(algo_stopped, ERROR_CODE_ALGO_STOPPED));
static_assert(same(not_started, ERROR_CODE_NOT_STARTED));
static_assert(same(unknown_order, ERROR_CODE_UNKNOWN_ORDER));
static_assert(same(not_cancellable, ERROR_CODE_NOT_CANCELLABLE));
static_assert(same(action_pending, ERROR_CODE_ACTION_PENDING));
static_assert(same(protocol_incompatible, ERROR_CODE_PROTOCOL_INCOMPATIBLE));
static_assert(same(rate_limited, ERROR_CODE_RATE_LIMITED));
static_assert(same(internal, ERROR_CODE_INTERNAL));
static_assert(same(not_modifiable, ERROR_CODE_NOT_MODIFIABLE));
static_assert(same(deployment_active, ERROR_CODE_DEPLOYMENT_ACTIVE));
static_assert(same(square_off_running, ERROR_CODE_SQUARE_OFF_RUNNING));

// Every non-zero wire value has a domain value, a name and a parser entry. last is the domain's
// highest enumerator, so a wire value added to common.proto alone fails here.
template <typename E>
void expect_covers_wire(const google::protobuf::EnumDescriptor &wire, E last,
                        std::optional<E> (*parse)(std::string_view) noexcept) {
  SCOPED_TRACE(wire.full_name());
  const int domain_count = std::to_underlying(last);
  ASSERT_EQ(wire.value_count() - 1, domain_count) << "non-zero wire values vs domain values";
  for (int i = 0; i < wire.value_count(); ++i) {
    const int number = wire.value(i)->number();
    if (number != 0) {
      ASSERT_TRUE(number >= 1 && number <= domain_count) << wire.value(i)->name();
      const auto value = static_cast<E>(number);
      EXPECT_EQ(parse(to_string(value)), value) << wire.value(i)->name();
    }
  }
}

TEST(WireEnums, DomainCoversEveryWireValue) {
  expect_covers_wire(*tp::v1::Side_descriptor(), Side::sell, parse_side);
  expect_covers_wire(*tp::v1::OrderType_descriptor(), OrderType::sl_m, parse_order_type);
  expect_covers_wire(*tp::v1::Product_descriptor(), Product::normal, parse_product);
  expect_covers_wire(*tp::v1::Purpose_descriptor(), Purpose::target, parse_purpose);
  expect_covers_wire(*tp::v1::OrderStatus_descriptor(), OrderStatus::unknown, parse_order_status);
}

// ErrorCode has no 1 (OK is reserved). The static_asserts above pin every RejectCode value, so
// equal counts mean common.proto has no value the domain lacks.
TEST(WireEnums, RejectCodeCoversEveryWireValue) {
  constexpr int first = std::to_underlying(RejectCode::invalid_argument);
  constexpr int last = std::to_underlying(RejectCode::square_off_running);
  EXPECT_EQ(tp::v1::ErrorCode_descriptor()->value_count() - 1, last - first + 1)
      << "non-zero wire values vs domain values";
}

} // namespace
