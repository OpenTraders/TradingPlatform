#include "tp/domain/instrument.hpp"
#include "tp/domain/order_enums.hpp"

#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using tp::domain::InstrumentId;

TEST(InstrumentId, Grammar) {
  const std::string max_length = "NSE:" + std::string(60, 'A');
  const std::vector<std::pair<std::string, bool>> rows{
      {"NSE:INFY", true},
      {"NFO:NIFTY26NOVFUT", true},
      {"NSE:M&M", true},
      {"NSE:BAJAJ-AUTO", true},
      {max_length, true},
      {max_length + "A", false},
      {"nse:infy", false},
      {"NSE:infy", false},
      {"NSE", false},
      {"NSE:", false},
      {":INFY", false},
      {"NSE:INFY:EQ", false},
      {"NSE:NIFTY 50", false},
      {":", false},
      {"NSE::INFY", false},
      {"NSE:IN\xC3\x89", false},
      {"", false},
      {std::string("NSE:A\0B", 7), false},
  };
  for (const auto &[text, valid] : rows) {
    const auto id = InstrumentId::parse(text);
    ASSERT_EQ(id.has_value(), valid) << "'" << text << "'";
    if (id) {
      EXPECT_EQ(id->value(), text);
    }
  }
}

TEST(BucketKey, ComparesEveryField) {
  using tp::domain::BucketKey;
  using tp::domain::Product;
  const auto infy = InstrumentId::parse("NSE:INFY");
  const auto tcs = InstrumentId::parse("NSE:TCS");
  ASSERT_TRUE(infy && tcs);
  if (infy && tcs) { // repeated for clang-tidy's optional-access check
    const BucketKey key{.account = "AB1234", .instrument = *infy, .product = Product::intraday};
    EXPECT_EQ(key, (BucketKey{"AB1234", *infy, Product::intraday}));
    EXPECT_NE(key, (BucketKey{"AB1235", *infy, Product::intraday}));
    EXPECT_NE(key, (BucketKey{"AB1234", *tcs, Product::intraday}));
    EXPECT_NE(key, (BucketKey{"AB1234", *infy, Product::delivery}));
  }
}

} // namespace
