#include "tp/domain/quantity.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>

namespace {

using tp::domain::Quantity;
using tp::domain::QuantityError;

constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();

TEST(Quantity, CheckedArithmetic) {
  EXPECT_EQ(Quantity(75).add(Quantity(25)), Quantity(100));
  EXPECT_EQ(Quantity(40).sub(Quantity(100)), Quantity(-60));
  EXPECT_EQ(Quantity(kMax).sub(Quantity(kMax)), Quantity(0));
  EXPECT_EQ(Quantity(kMin).add(Quantity(kMax)), Quantity(-1));
  EXPECT_EQ(Quantity(kMax).add(Quantity(1)).error(), QuantityError::overflow);
  EXPECT_EQ(Quantity(kMin).add(Quantity(-1)).error(), QuantityError::overflow);
  EXPECT_EQ(Quantity(kMin).sub(Quantity(1)).error(), QuantityError::overflow);
  EXPECT_EQ(Quantity(kMax).sub(Quantity(-1)).error(), QuantityError::overflow);
  EXPECT_EQ(Quantity(0).sub(Quantity(kMin)).error(), QuantityError::overflow);
}

TEST(Quantity, LotMultiples) {
  EXPECT_TRUE(Quantity(75).is_multiple_of(Quantity(75)));
  EXPECT_TRUE(Quantity(150).is_multiple_of(Quantity(75)));
  EXPECT_TRUE(Quantity(-150).is_multiple_of(Quantity(75)));
  EXPECT_FALSE(Quantity(1).is_multiple_of(Quantity(75)));
  EXPECT_FALSE(Quantity(100).is_multiple_of(Quantity(75)));
  EXPECT_FALSE(Quantity(75).is_multiple_of(Quantity(0)));
  EXPECT_FALSE(Quantity(75).is_multiple_of(Quantity(-75)));
  EXPECT_FALSE(Quantity(kMin).is_multiple_of(Quantity(kMin)));
  EXPECT_FALSE(Quantity(kMin).is_multiple_of(Quantity(75)));
}

} // namespace
