#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/reject_code.hpp"
#include "tp/engine/engine.hpp"
#include "tp/engine/proto_mapping.hpp"
#include "tp/v1/common.pb.h"

#include <google/protobuf/generated_enum_reflection.h>
#include <gtest/gtest.h>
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
  const auto parsed = from_proto(infy_bucket(), "ENGINE");
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->account, "ACC");
  EXPECT_EQ(to_proto(*parsed).SerializeAsString(), infy_bucket().SerializeAsString());
}

TEST(ProtoMapping, BucketAccountDefaultsOthersRequired) {
  tp::v1::Bucket bucket = infy_bucket();
  bucket.clear_account();
  const auto defaulted = from_proto(bucket, "ENGINE");
  ASSERT_TRUE(defaulted && defaulted->account == "ENGINE");
  bucket.clear_product();
  EXPECT_EQ(code(from_proto(bucket, "ENGINE")), RejectCode::invalid_argument);
  bucket = infy_bucket();
  bucket.mutable_instrument()->set_value("nse:infy"); // ids are exact
  EXPECT_EQ(code(from_proto(bucket, "ENGINE")), RejectCode::invalid_argument);
  bucket.clear_instrument();
  EXPECT_EQ(code(from_proto(bucket, "ENGINE")), RejectCode::invalid_argument);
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
