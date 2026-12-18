#include "tp/adapters/clock.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <gtest/gtest.h>
#include <limits>

namespace {

using namespace tp::adapters;

constexpr std::int64_t kSecond = 1'000'000'000;

TEST(ManualClock, AdvanceAndSetMoveForward) {
  ManualClock clock(5 * kSecond);
  EXPECT_EQ(clock.now_ns(), 5 * kSecond);
  ASSERT_TRUE(clock.advance(kSecond).has_value());
  EXPECT_EQ(clock.now_ns(), 6 * kSecond);
  ASSERT_TRUE(clock.set(9 * kSecond).has_value());
  EXPECT_EQ(clock.now_ns(), 9 * kSecond);
}

TEST(ManualClock, BackwardsAndOverflowRejectedTimeUnchanged) {
  ManualClock clock(kSecond);
  EXPECT_EQ(clock.set(kSecond - 1).error(), ClockError::backwards);
  EXPECT_EQ(clock.advance(-1).error(), ClockError::backwards);
  EXPECT_EQ(clock.advance(std::numeric_limits<std::int64_t>::max()).error(), ClockError::overflow);
  EXPECT_EQ(clock.now_ns(), kSecond);
}

TEST(ManualClock, DeadlineDueAtExactInstantNotBefore) {
  ManualClock clock(kSecond);
  const std::int64_t deadline = clock.now_ns() + (10 * kSecond); // the dispatch deadline
  ASSERT_TRUE(clock.advance((10 * kSecond) - 1).has_value());
  EXPECT_FALSE(is_due(deadline, clock.now_ns()));
  ASSERT_TRUE(clock.advance(1).has_value());
  EXPECT_TRUE(is_due(deadline, clock.now_ns()));
}

TEST(ManualClock, ExtremesAtInt64Limits) {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  ManualClock clock(kSecond);
  ASSERT_TRUE(clock.set(kMax).has_value());
  EXPECT_EQ(clock.advance(1).error(), ClockError::overflow);
  EXPECT_EQ(clock.now_ns(), kMax);
  ManualClock other(kSecond);
  EXPECT_EQ(other.advance(std::numeric_limits<std::int64_t>::min()).error(), ClockError::backwards);
  EXPECT_EQ(other.now_ns(), kSecond);
}

TEST(DeadlineAfter, AddsAndSaturates) {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  EXPECT_EQ(deadline_after(kSecond, 10 * kSecond), 11 * kSecond);
  EXPECT_EQ(deadline_after(kMax - 5, 5), kMax);
  EXPECT_EQ(deadline_after(kMax - 5, 6), kMax);
  EXPECT_EQ(deadline_after(kMax, kMax), kMax);
  EXPECT_EQ(deadline_after(-5, 3), -2);
  EXPECT_EQ(deadline_after(std::numeric_limits<std::int64_t>::min() + 5, -10),
            std::numeric_limits<std::int64_t>::min());
}

TEST(SystemClock, MonotonicAndNearWallClock) {
  SystemClock clock;
  const std::int64_t first = clock.now_ns();
  EXPECT_GE(clock.now_ns(), first);
  const auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count();
  EXPECT_LT(std::abs(static_cast<std::int64_t>(wall) - clock.now_ns()), 30 * kSecond);
}

} // namespace
