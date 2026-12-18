#include "tp/adapters/broker_adapter.hpp"
#include "tp/domain/decimal.hpp"
#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/quantity.hpp"

#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace tp::adapters;
using tp::domain::BucketKey;
using tp::domain::Decimal;
using tp::domain::InstrumentId;
using tp::domain::Quantity;

InstrumentId infy() {
  return InstrumentId::parse("NSE:INFY").value(); // NOLINT(bugprone-unchecked-optional-access)
}

BucketKey infy_bucket() {
  return {.account = "AB1234", .instrument = infy(), .product = tp::domain::Product::intraday};
}

TEST(BrokerEvent, EveryAlternativeConstructs) {
  using tp::domain::OrderStatus;
  const Decimal price = Decimal::from_scaled(15'000'000); // 1500
  const std::vector<BrokerEvent> events = {
      SubmitAccepted{.engine_order_id = 1, .broker_order_id = "B1"},
      SubmitRejected{.engine_order_id = 2, .reason = "margin"},
      ModifyResult{.action_id = 3, .accepted = true, .reason = ""},
      CancelResult{.action_id = 4, .accepted = false, .reason = "filled"},
      OrderUpdate{.tag = "tpabc1231",
                  .update = {.broker_order_id = "B1",
                             .status = OrderStatus::working,
                             .filled = Quantity(0)},
                  .terms = {.quantity = Quantity(50), .price = price},
                  .provider_ns = 6},
      BrokerFill{.broker_order_id = "B1",
                 .tag = std::nullopt,
                 .bucket = infy_bucket(),
                 .fill = {.broker_fill_id = "NSE:T1",
                          .side = tp::domain::Side::buy,
                          .quantity = Quantity(40),
                          .price = price,
                          .provider_ns = 7}},
      AccountPosition{.bucket = infy_bucket(), .net = Quantity(-40), .provider_ns = 8},
      Tick{.instrument = infy(), .last_price = price, .provider_ns = 9},
  };
  ASSERT_EQ(events.size(), std::variant_size_v<BrokerEvent>);
  for (std::size_t i = 0; i < events.size(); ++i) {
    EXPECT_EQ(events[i].index(), i);
  }
  EXPECT_EQ(std::get<Tick>(events[7]).last_price, price);
  EXPECT_EQ(std::get<OrderUpdate>(events[4]).provider_ns, 6);
}

TEST(OrderTerms, OmittedFieldsAreAbsent) {
  const ModifyRequest request{
      .action_id = 1, .broker_order_id = "B1", .terms = {.price = Decimal{}}};
  EXPECT_FALSE(request.terms.quantity.has_value());
  EXPECT_TRUE(request.terms.price.has_value());
  EXPECT_FALSE(request.terms.trigger.has_value());
}

static_assert(std::is_abstract_v<BrokerAdapter>);
static_assert(noexcept(std::declval<BrokerAdapter &>().broker()));
static_assert(
    noexcept(std::declval<BrokerAdapter &>().submit(std::declval<const SubmitRequest &>())));
static_assert(
    noexcept(std::declval<BrokerAdapter &>().modify(std::declval<const ModifyRequest &>())));
static_assert(
    noexcept(std::declval<BrokerAdapter &>().cancel(std::declval<const CancelRequest &>())));
static_assert(noexcept(std::declval<BrokerAdapter &>().poll(0)));
static_assert(noexcept(std::declval<BrokerAdapter &>().resync()));

// The smallest adapter; fake only when given a status.
class StubAdapter final : public BrokerAdapter {
public:
  explicit StubAdapter(std::optional<FakeStatus> status) : status_(status) {}
  [[nodiscard]] std::string_view broker() const noexcept override { return "stub"; }
  void submit(const SubmitRequest & /*request*/) noexcept override {}
  void modify(const ModifyRequest & /*request*/) noexcept override {}
  void cancel(const CancelRequest & /*request*/) noexcept override {}
  std::vector<BrokerEvent> poll(std::int64_t /*now_ns*/) noexcept override { return {}; }
  void resync() noexcept override {}
  [[nodiscard]] std::optional<std::int64_t> next_deadline() const noexcept override { return {}; }
  [[nodiscard]] std::optional<tp::domain::InstrumentSpec>
  instrument_spec(const InstrumentId & /*id*/) const noexcept override {
    return {};
  }
  [[nodiscard]] std::optional<FakeStatus> fake_status() const noexcept override { return status_; }

private:
  std::optional<FakeStatus> status_;
};

// Checked on a derived adapter: an abstract class is never copy constructible.
static_assert(!std::is_copy_constructible_v<StubAdapter>);
static_assert(!std::is_move_constructible_v<StubAdapter>);

TEST(BrokerAdapter, IsFakeOnlyWithFakeStatus) {
  EXPECT_FALSE(StubAdapter(std::nullopt).is_fake());
  EXPECT_TRUE(StubAdapter(FakeStatus{.received_submits = 1}).is_fake());
  EXPECT_EQ(StubAdapter(std::nullopt).broker(), "stub");
}

} // namespace
