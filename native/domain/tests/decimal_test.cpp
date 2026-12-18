#include "tp/domain/decimal.hpp"
#include "tsv.hpp"

#include <expected>
#include <gtest/gtest.h>
#include <string>

namespace {

using tp::domain::Decimal;
using tp::domain::DecimalError;
using tp::domain::test::load_tsv;
using tp::domain::test::TsvRow;

std::string render(const std::expected<Decimal, DecimalError> &value) {
  return value ? value->to_string() : "error:" + std::string(tp::domain::to_string(value.error()));
}

Decimal operand(const std::string &text) {
  const auto value = Decimal::parse(text);
  EXPECT_TRUE(value.has_value()) << "bad operand '" << text << "'";
  return value.value_or(Decimal{});
}

std::string evaluate(const TsvRow &row) {
  const auto &op = row.fields[0];
  const auto &a = row.fields[1];
  const auto &b = row.fields[2];
  if (op == "parse") {
    return render(Decimal::parse(a));
  }
  if (op == "add") {
    return render(operand(a).add(operand(b)));
  }
  if (op == "sub") {
    return render(operand(a).sub(operand(b)));
  }
  if (op == "mul") {
    return render(operand(a).mul(std::stoll(b)));
  }
  if (op == "multiple_of") {
    return operand(a).is_multiple_of(operand(b)) ? "true" : "false";
  }
  ADD_FAILURE() << "unknown op '" << op << "'";
  return {};
}

TEST(Decimal, SharedVectors) {
  // tests/vectors/decimal.tsv is shared with the Python SDK tests.
  const auto rows = load_tsv(TP_DECIMAL_VECTORS, 4, "op\t");
  ASSERT_GE(rows.size(), 30U);
  for (const auto &row : rows) {
    SCOPED_TRACE("decimal.tsv line " + std::to_string(row.line));
    EXPECT_EQ(evaluate(row), row.fields[3]);
  }
}

TEST(Decimal, ScaledRoundTrip) {
  EXPECT_EQ(Decimal::from_scaled(1'000'500).to_string(), "100.05");
  EXPECT_EQ(Decimal::parse("100.05")->scaled(), 1'000'500);
  EXPECT_EQ(Decimal{}.to_string(), "0");
}

TEST(Decimal, Ordering) {
  EXPECT_LT(operand("-0.0001"), operand("0"));
  EXPECT_LT(operand("100.05"), operand("100.1"));
  EXPECT_EQ(operand("-0"), operand("0.0000"));
  EXPECT_GT(operand("2"), operand("1.9999"));
}

} // namespace
