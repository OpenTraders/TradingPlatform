#include "tp/engine/fault_hook.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>

namespace tp::engine {

namespace {

constexpr std::array<std::string_view, 9> kNames{
    "before_intent_commit", "after_intent_commit",  "after_adapter_submit",
    "before_fill_commit",   "after_fill_commit",    "before_cancel_commit",
    "after_cancel_commit",  "before_modify_commit", "after_modify_commit"}; // indexed by FaultPoint
static_assert(kNames.size() == std::to_underlying(FaultPoint::after_modify_commit) + 1U);

} // namespace

std::string_view to_string(FaultPoint point) noexcept {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): each point has a name
  return kNames[std::to_underlying(point)];
}

std::optional<FaultPoint> parse_fault_point(std::string_view name) noexcept {
  const auto *const found = std::ranges::find(kNames, name);
  return found == kNames.end() ? std::nullopt
                               : std::optional{static_cast<FaultPoint>(found - kNames.begin())};
}

void FaultHook::fire(FaultPoint point) {
  if (mode_ == Mode::exit_process) {
    std::_Exit(kExitCode);
  }
  armed_.reset();
  throw SimulatedCrash{.point = point};
}

} // namespace tp::engine
