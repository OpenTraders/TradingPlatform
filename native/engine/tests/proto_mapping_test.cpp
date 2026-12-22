#include "tp/domain/decimal.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/quantity.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/journal.hpp"
#include "tp/engine/proto_mapping.hpp"
#include "tp/v1/common.pb.h"
#include "tp/v1/orders.pb.h"

#include <cstdint>
#include <google/protobuf/generated_enum_reflection.h>
#include <google/protobuf/text_format.h>
#include <gtest/gtest.h>
#include <limits>
#include <string>
#include <utility>

namespace {

using namespace tp::engine;
using tp::domain::RejectCode;

template <typename T> RejectCode code(const Mapped<T> &mapped) {
  return mapped ? RejectCode::internal : mapped.error().code; // internal: it was accepted
}

tp::v1::Decimal decimal(const std::string &text) {
  tp::v1::Decimal out;
  out.set_value(text);
  return out;
}

tp::v1::Bucket infy_bucket() {
  tp::v1::Bucket out;
  out.set_account("ACC");
  out.mutable_instrument()->set_value("NSE:INFY");
  out.set_product(tp::v1::PRODUCT_INTRADAY);
  return out;
}

// NOLINTBEGIN(bugprone-unchecked-optional-access): each result is checked first
TEST(ProtoMapping, DecimalRoundTripsCanonical) {
  const auto parsed = from_proto(decimal("100.0500"));
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->scaled(), 1'000'500);
  EXPECT_EQ(to_proto(*parsed).value(), "100.05");
  EXPECT_EQ(from_proto(to_proto(*parsed)), parsed);
}

TEST(ProtoMapping, BadDecimalIsInvalidArgument) {
  for (const char *text : {"", "1e5", "1.00001", "+1", " 1", "abc", "9223372036854775807"}) {
    EXPECT_EQ(code(from_proto(decimal(text))), RejectCode::invalid_argument) << text;
  }
  EXPECT_EQ(code(from_proto(tp::v1::Decimal{})), RejectCode::invalid_argument); // value absent
}

TEST(ProtoMapping, BucketRoundTrips) {
  const auto parsed = from_proto(infy_bucket(), "ACC");
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->account, "ACC");
  EXPECT_EQ(to_proto(*parsed).SerializeAsString(), infy_bucket().SerializeAsString());
}

TEST(ProtoMapping, BucketAccountDefaultsOthersRequired) {
  tp::v1::Bucket bucket = infy_bucket();
  bucket.clear_account();
  const auto defaulted = from_proto(bucket, "ENGINE");
  ASSERT_TRUE(defaulted && defaulted->account == "ENGINE");
  bucket.set_account("OTHER"); // a foreign account passes through
  const auto other = from_proto(bucket, "ENGINE");
  ASSERT_TRUE(other && other->account == "OTHER");
  bucket.clear_product();
  EXPECT_EQ(code(from_proto(bucket, "ENGINE")), RejectCode::invalid_argument);
  bucket = infy_bucket();
  bucket.mutable_instrument()->set_value("nse:infy"); // ids are exact
  EXPECT_EQ(code(from_proto(bucket, "ENGINE")), RejectCode::invalid_argument);
  bucket.clear_instrument();
  EXPECT_EQ(code(from_proto(bucket, "ENGINE")), RejectCode::invalid_argument);
}

// The M written as text.
template <typename M> M parse(const std::string &written) {
  M message;
  EXPECT_TRUE(google::protobuf::TextFormat::ParseFromString(written, &message)) << written;
  return message;
}

tp::v1::SubmitOrder sl_submit() {
  return parse<tp::v1::SubmitOrder>(R"(request_key: "k1" instrument { value: "NSE:INFY" }
    product: PRODUCT_INTRADAY side: SIDE_SELL order_type: ORDER_TYPE_SL purpose: PURPOSE_STOPLOSS
    quantity: 5 price { value: "99.5" } trigger_price { value: "100" })");
}

TEST(ProtoMapping, SubmitOrderMissingIsNotZero) {
  tp::v1::SubmitOrder submit = sl_submit();
  submit.clear_quantity();
  submit.clear_price();
  submit.clear_trigger_price();
  const auto absent = from_proto(submit);
  ASSERT_TRUE(absent);
  EXPECT_EQ(absent->request_key, "k1");
  EXPECT_FALSE(absent->params.quantity || absent->params.price || absent->params.trigger);
  submit.set_quantity(0);
  *submit.mutable_price() = decimal("0");
  const auto zero = from_proto(submit); // present zeros are kept, for the engine to refuse
  ASSERT_TRUE(zero);
  EXPECT_EQ(zero->params.quantity, tp::domain::Quantity(0));
  EXPECT_EQ(zero->params.price, tp::domain::Decimal());
}

TEST(ProtoMapping, SubmitOrderRequiredFieldsAndBadDecimals) {
  for (const char *name : {"instrument", "product", "side", "order_type", "purpose"}) {
    tp::v1::SubmitOrder submit = sl_submit();
    tp::v1::SubmitOrder::GetReflection()->ClearField(
        &submit, tp::v1::SubmitOrder::GetDescriptor()->FindFieldByName(name));
    EXPECT_EQ(code(from_proto(submit)), RejectCode::invalid_argument) << name;
  }
  tp::v1::SubmitOrder submit = sl_submit();
  *submit.mutable_trigger_price() = decimal("1e2");
  EXPECT_EQ(code(from_proto(submit)), RejectCode::invalid_argument);
}

TEST(ProtoMapping, ModifyOrderMissingIsNotZero) {
  auto modify = parse<tp::v1::ModifyOrder>(
      R"(engine_order_id: 7 request_key: "m1" price { value: "101.25" })");
  const auto price_only = from_proto(modify);
  ASSERT_TRUE(price_only);
  EXPECT_EQ(price_only->engine_order_id, 7U);
  EXPECT_EQ(price_only->request_key, "m1");
  EXPECT_EQ(price_only->price->to_string(), "101.25");
  EXPECT_FALSE(price_only->quantity || price_only->trigger);
  modify.set_quantity(0);
  *modify.mutable_trigger_price() = decimal("0");
  const auto zeros = from_proto(modify);
  ASSERT_TRUE(zeros);
  EXPECT_EQ(zeros->quantity, tp::domain::Quantity(0));
  EXPECT_EQ(zeros->trigger, tp::domain::Decimal());
  *modify.mutable_trigger_price() = decimal("1.000001");
  EXPECT_EQ(code(from_proto(modify)), RejectCode::invalid_argument);
  modify.clear_trigger_price();
  modify.clear_engine_order_id();
  EXPECT_EQ(code(from_proto(modify)), RejectCode::invalid_argument);
  modify.set_engine_order_id(std::uint64_t{std::numeric_limits<std::int64_t>::max()} + 1);
  EXPECT_EQ(code(from_proto(modify)), RejectCode::invalid_argument);
}

// A SubmitOrder's fields come back in the OrderView of the order they made.
TEST(ProtoMapping, OrderViewShowsTheSubmittedOrder) {
  const auto submit = from_proto(sl_submit());
  ASSERT_TRUE(submit);
  const tp::domain::OrderParams &params = submit->params;
  tp::domain::Order order{.engine_order_id = 7,
                          .scope = std::string(kOperatorScope),
                          .request_key = *tp::domain::RequestKey::parse("k1"),
                          .params = params,
                          .resolved = {.side = params.side, .quantity = *params.quantity},
                          .status = tp::domain::OrderStatus::working,
                          .broker_order_id = {},
                          .filled = tp::domain::Quantity(2),
                          .cancel_pending = true,
                          .cancel_unconfirmed = true,
                          .modify_pending = true,
                          .revision = 4};
  const std::string submitted = R"(engine_order_id: 7 revision: 4 request_key: "k1"
    bucket { account: "ACC" instrument { value: "NSE:INFY" } product: PRODUCT_INTRADAY }
    side: SIDE_SELL order_type: ORDER_TYPE_SL purpose: PURPOSE_STOPLOSS quantity: 5
    price { value: "99.5" } trigger_price { value: "100" } status: ORDER_STATUS_WORKING
    filled_quantity: 2 cancel_pending: true cancel_unconfirmed: true modify_pending: true)";
  EXPECT_EQ(to_proto(order, "ACC").DebugString(),
            parse<tp::v1::OrderView>(submitted + " scope: ORDER_SCOPE_OPERATOR").DebugString());

  order.scope = "strategy-1";
  order.broker_order_id = "B1";
  order.reject_reason = "margin";
  ActionRecord action;
  action.action = {.engine_order_id = 7,
                   .scope = {},
                   .request_key = tp::domain::RequestKey::parse("m1"),
                   .price = tp::domain::Decimal::from_scaled(980'000),
                   .status = ActionStatus::rejected};
  action.reject_reason = "too far";
  auto view = to_proto(order, "ACC");
  *view.mutable_last_modify() = modify_view(action);
  EXPECT_EQ(view.DebugString(), parse<tp::v1::OrderView>(submitted + R"( scope: ORDER_SCOPE_STRATEGY
                broker_order_id: "B1" reject_reason: "margin"
                last_modify { request_key: "m1" status: MODIFY_STATUS_REJECTED
                              price { value: "98" } reject_reason: "too far" })")
                                    .DebugString());

  // An omitted-quantity CLOSE with a pending modify: the view shows the resolved terms.
  order.params.quantity.reset();
  order.resolved = {.side = tp::domain::Side::buy, .quantity = tp::domain::Quantity(7)};
  order.modify_quantity = tp::domain::Quantity(9);
  view = to_proto(order, "ACC");
  EXPECT_TRUE(view.side() == tp::v1::SIDE_BUY && view.quantity() == 7 && view.modify_pending());
}

TEST(ProtoMapping, ModifyStatusEveryValue) {
  ActionRecord action;
  for (auto [status, wire] : {std::pair{ActionStatus::pending, tp::v1::MODIFY_STATUS_PENDING},
                              {ActionStatus::confirmed, tp::v1::MODIFY_STATUS_CONFIRMED},
                              {ActionStatus::rejected, tp::v1::MODIFY_STATUS_REJECTED},
                              {ActionStatus::unknown, tp::v1::MODIFY_STATUS_UNKNOWN}}) {
    action.action.status = status;
    EXPECT_EQ(modify_view(action).status(), wire);
  }
  action.action.quantity = tp::domain::Quantity(0); // a present zero is shown
  EXPECT_TRUE(modify_view(action).has_quantity());
}
// NOLINTEND(bugprone-unchecked-optional-access)

// Every named non-zero value of W round-trips; 0 (UNSPECIFIED), a reserved or an unknown number
// is INVALID_ARGUMENT. Returns how many values round-tripped.
template <typename W> int expect_round_trips() {
  const auto &wire = *google::protobuf::GetEnumDescriptor<W>();
  SCOPED_TRACE(wire.full_name());
  int mapped = 0;
  for (int n = -1; n <= wire.value_count() + 2; ++n) {
    const auto parsed = from_proto(static_cast<W>(n));
    if (n == 0 || wire.FindValueByNumber(n) == nullptr) {
      EXPECT_EQ(code(parsed), RejectCode::invalid_argument) << n;
    } else if (!parsed) {
      ADD_FAILURE() << wire.FindValueByNumber(n)->name();
    } else {
      EXPECT_EQ(to_proto(*parsed), n);
      ++mapped;
    }
  }
  return mapped;
}

TEST(ProtoMapping, EnumsRoundTripEveryValue) {
  EXPECT_EQ(expect_round_trips<tp::v1::Side>(), 2);
  EXPECT_EQ(expect_round_trips<tp::v1::OrderType>(), 4);
  EXPECT_EQ(expect_round_trips<tp::v1::Product>(), 3);
  EXPECT_EQ(expect_round_trips<tp::v1::Purpose>(), 4);
  EXPECT_EQ(expect_round_trips<tp::v1::OrderStatus>(), 8);
}

// Every RejectCode the engine can return has an ErrorCode, ACTION_PENDING included, and back.
TEST(ProtoMapping, EveryRejectCodeMapped) {
  EXPECT_EQ(to_proto(RejectCode::action_pending), tp::v1::ERROR_CODE_ACTION_PENDING);
  // RejectCode runs 2..square_off_running (the last) with no gaps, so this many named values
  // round-tripping in that range is every RejectCode.
  EXPECT_EQ(expect_round_trips<tp::v1::ErrorCode>(),
            std::to_underlying(RejectCode::square_off_running) - 1);
}

TEST(ProtoMapping, RejectionToError) {
  const tp::v1::Error error = to_proto(Rejection{.code = RejectCode::busy, .message = "64"});
  EXPECT_EQ(error.code(), tp::v1::ERROR_CODE_BUSY);
  EXPECT_EQ(error.message(), "64");
}

} // namespace
