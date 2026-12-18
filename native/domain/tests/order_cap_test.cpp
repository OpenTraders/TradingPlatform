#include "tp/domain/instrument.hpp"
#include "tp/domain/order_cap.hpp"
#include "tp/domain/order_enums.hpp"
#include "tp/domain/order_params.hpp"
#include "tp/domain/reject_code.hpp"
#include "tsv.hpp"
#include "vector_parse.hpp"

#include <expected>
#include <gtest/gtest.h>
#include <string>
#include <string_view>

namespace {

using namespace tp::domain;
using tp::domain::test::decimal;
using tp::domain::test::decimal_or_none;
using tp::domain::test::load_tsv;
using tp::domain::test::must;
using tp::domain::test::quantity;
using tp::domain::test::quantity_or_none;
using tp::domain::test::reject_code;
using Result = std::expected<void, RejectCode>;

Result expected_result(std::string_view name) {
  if (name == "ok") {
    return {};
  }
  return std::unexpected(reject_code(name));
}

// Reads tests/vectors/order_cap.tsv; columns are described in its header comment.
TEST(OrderCap, SharedVectors) {
  const auto rows = load_tsv(TP_ORDER_CAP_VECTORS, 11, "purpose\t");
  ASSERT_GE(rows.size(), 15U);
  const auto instrument = InstrumentId::parse("NSE:INFY");
  if (!instrument) { // InstrumentId has no default, so must() cannot be used; tidy needs the if
    FAIL() << "bad instrument id";
  }
  for (const auto &[line, f] : rows) {
    SCOPED_TRACE("order_cap.tsv line " + std::to_string(line));
    const OrderParams params{.instrument = *instrument,
                             .product = Product::intraday,
                             .side = must(parse_side(f[1]), f[1]),
                             .type = must(parse_order_type(f[2]), f[2]),
                             .purpose = must(parse_purpose(f[0]), f[0]),
                             .quantity = quantity_or_none(f[3]),
                             .price = decimal_or_none(f[5]),
                             .trigger = decimal_or_none(f[6])};
    const OrderCap cap{.max_quantity = quantity(f[8]), .max_value = decimal(f[9])};
    EXPECT_EQ(check_cap(cap, params, quantity(f[4]), decimal_or_none(f[7])),
              expected_result(f[10]));
  }
}

} // namespace
