#include "tp/domain/ids.hpp"

#include <gtest/gtest.h>
#include <string>
#include <utility>
#include <vector>

namespace {

using tp::domain::RequestKey;

void expect_key(const std::string &text, bool valid) {
  SCOPED_TRACE("key '" + text + "' (" + std::to_string(text.size()) + " bytes)");
  EXPECT_EQ(tp::domain::is_valid_id(text), valid);
  const auto key = RequestKey::parse(text);
  ASSERT_EQ(key.has_value(), valid);
  if (key) {
    EXPECT_EQ(key->value(), text);
  }
}

TEST(RequestKey, Grammar) {
  const std::string max_length(64, 'k');
  const std::vector<std::pair<std::string, bool>> rows{
      {"order-1", true},
      {"nifty.entry_2026-11-03:1", true},
      {"A", true},
      {"._:-", true},
      {max_length, true},
      {"", false},
      {max_length + "k", false},
      {"order 1", false},
      {"order/1", false},
      {"order#1", false},
      {"ordre\xC3\xA9", false},
      {std::string("a\0b", 3), false},
  };
  for (const auto &[text, valid] : rows) {
    expect_key(text, valid);
  }
}

TEST(RequestKey, CaseSensitive) {
  const auto lower = RequestKey::parse("order-1");
  const auto upper = RequestKey::parse("Order-1");
  ASSERT_TRUE(lower && upper);
  if (lower && upper) { // repeated for clang-tidy's optional-access check
    EXPECT_NE(lower->value(), upper->value());
  }
}

} // namespace
