#include "tp/domain/protocol_compat.hpp"

#include <string_view>
#include <utility>

namespace tp::domain {

CompatResult check_compat(ProtocolVersion local, ProtocolVersion peer) noexcept {
  if (local.major == 0) {
    return {.compatible = false, .reason = CompatReason::local_unset};
  }
  if (peer.major == 0) {
    return {.compatible = false, .reason = CompatReason::peer_unset};
  }
  if (local.major != peer.major) {
    return {.compatible = false, .reason = CompatReason::major_mismatch};
  }
  if (local.minor != peer.minor) {
    return {.compatible = true, .reason = CompatReason::minor_differs};
  }
  return {.compatible = true, .reason = CompatReason::ok};
}

std::string_view to_string(CompatReason reason) noexcept {
  switch (reason) {
  case CompatReason::ok:
    return "ok";
  case CompatReason::minor_differs:
    return "minor_differs";
  case CompatReason::major_mismatch:
    return "major_mismatch";
  case CompatReason::local_unset:
    return "local_unset";
  case CompatReason::peer_unset:
    return "peer_unset";
  }
  std::unreachable();
}

} // namespace tp::domain
