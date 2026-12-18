#include "tp/domain/protocol_compat.hpp"
#include "tsv.hpp"
#include "vector_parse.hpp"

#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace {

using tp::domain::check_compat;
using tp::domain::ProtocolVersion;
using tp::domain::test::integer;
using tp::domain::test::load_tsv;

struct Vector {
  int line;
  ProtocolVersion local;
  ProtocolVersion peer;
  bool compatible;
  std::string reason;
};

// Reads tests/vectors/protocol_compat.tsv (shared with the Python SDK tests).
std::vector<Vector> load_vectors() {
  std::vector<Vector> vectors;
  for (const auto &[line, f] : load_tsv(TP_PROTOCOL_COMPAT_VECTORS, 6, "local_major\t")) {
    vectors.push_back(Vector{
        .line = line,
        .local = {.major = integer<std::uint32_t>(f[0]), .minor = integer<std::uint32_t>(f[1])},
        .peer = {.major = integer<std::uint32_t>(f[2]), .minor = integer<std::uint32_t>(f[3])},
        .compatible = f[4] == "true",
        .reason = f[5],
    });
  }
  return vectors;
}

TEST(ProtocolCompat, SharedVectors) {
  const auto vectors = load_vectors();
  ASSERT_GE(vectors.size(), 5U);
  for (const auto &v : vectors) {
    SCOPED_TRACE("protocol_compat.tsv line " + std::to_string(v.line));
    const auto result = check_compat(v.local, v.peer);
    EXPECT_EQ(result.compatible, v.compatible);
    EXPECT_EQ(tp::domain::to_string(result.reason), v.reason);
  }
}

TEST(ProtocolCompat, CurrentVersionIsSelfCompatibleAndSet) {
  const auto result = check_compat(tp::domain::kProtocolVersion, tp::domain::kProtocolVersion);
  EXPECT_TRUE(result.compatible);
  EXPECT_NE(tp::domain::kProtocolVersion.major, 0U);
}

} // namespace
