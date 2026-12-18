#pragma once

#include <cstdint>
#include <string_view>

namespace tp::domain {

// Mirrors schemas/tp/v1/protocol_version.proto. Kept free of protobuf so the rule stays pure.
struct ProtocolVersion {
  std::uint32_t major;
  std::uint32_t minor;
};

// Wire protocol version spoken by this build.
inline constexpr ProtocolVersion kProtocolVersion{.major = 1, .minor = 0};

enum class CompatReason : std::uint8_t {
  ok,             // identical versions
  minor_differs,  // same major, different minor: compatible, reported
  major_mismatch, // different non-zero majors
  local_unset,    // local major is 0
  peer_unset,     // peer major is 0
};

struct CompatResult {
  bool compatible;
  CompatReason reason;
};

// Rule (ADR-0002): compatible iff both majors are equal and non-zero. Local is checked first.
[[nodiscard]] CompatResult check_compat(ProtocolVersion local, ProtocolVersion peer) noexcept;

// Stable lower_snake_case name, as used in tests/vectors/protocol_compat.tsv.
[[nodiscard]] std::string_view to_string(CompatReason reason) noexcept;

} // namespace tp::domain
