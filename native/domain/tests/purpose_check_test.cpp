#include "tp/domain/order_enums.hpp"
#include "tp/domain/purpose_check.hpp"
#include "tp/domain/reject_code.hpp"
#include "tsv.hpp"
#include "vector_parse.hpp"

#include <expected>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace tp::domain;
using tp::domain::test::load_tsv;
using tp::domain::test::must;
using tp::domain::test::quantity;
using tp::domain::test::quantity_or_none;
using tp::domain::test::reject_code;
using Result = std::expected<Resolved, RejectCode>;

bool flag(std::string_view text) {
  EXPECT_TRUE(text == "true" || text == "false") << "not a bool: '" << text << "'";
  return text == "true";
}

// The ok, resolved_side, resolved_qty and reject columns of a row.
Result expected_result(const std::vector<std::string> &f) {
  if (flag(f[7])) {
    EXPECT_EQ(f[10], "-");
    return Resolved{.side = must(parse_side(f[8]), f[8]), .quantity = quantity(f[9])};
  }
  EXPECT_EQ(f[8], "-");
  EXPECT_EQ(f[9], "-");
  return std::unexpected(reject_code(f[10]));
}

// Reads tests/vectors/purpose_checks.tsv; columns are described in its header comment.
TEST(PurposeCheck, SharedVectors) {
  const auto rows = load_tsv(TP_PURPOSE_CHECK_VECTORS, 11, "purpose\t");
  ASSERT_GE(rows.size(), 80U);
  for (const auto &[line, f] : rows) {
    SCOPED_TRACE("purpose_checks.tsv line " + std::to_string(line));
    const BucketView bucket{.platform_net = quantity(f[3]),
                            .ambiguous = flag(f[4]),
                            .broker_net = quantity_or_none(f[5]),
                            .resting_opposite = quantity(f[6])};
    EXPECT_EQ(check_purpose(must(parse_purpose(f[0]), f[0]), must(parse_side(f[1]), f[1]),
                            quantity_or_none(f[2]), bucket),
              expected_result(f));
  }
}

} // namespace
