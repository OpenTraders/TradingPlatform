#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace tp::engine {

// Where a crash test stops the engine (ADR-0004 crash points).
enum class FaultPoint : std::uint8_t {
  before_intent_commit, // C1: nothing recorded
  after_intent_commit,  // C2: PENDING_SUBMIT recorded, not sent
  after_adapter_submit, // C3: sent, no answer recorded
  before_fill_commit,   // C5: a fill to record (counted or not) received, not recorded
  after_fill_commit,    // the fill recorded, not yet applied in memory (if counted) or reported
  before_cancel_commit, // a cancel to record: nothing recorded or sent
  after_cancel_commit,  // the cancel action and cancel_pending recorded, not sent
  before_modify_commit, // a modify to record: nothing recorded or sent
  after_modify_commit,  // the modify action and modify_pending recorded, not sent
};
// A point's name is its enumerator's, for example "after_intent_commit".
[[nodiscard]] std::string_view to_string(FaultPoint point) noexcept;
[[nodiscard]] std::optional<FaultPoint> parse_fault_point(std::string_view name) noexcept;

// What an armed FaultHook throws in simulate mode.
struct SimulatedCrash {
  FaultPoint point;
};

// Stops the engine once, at its armed point. Unarmed (the default), a hit is one comparison.
// Single-threaded and unsynchronised: it is armed and hit on the engine's loop thread (D1).
class FaultHook {
public:
  enum class Mode : std::uint8_t { simulate, exit_process };
  static constexpr int kExitCode = 86;

  // The next hit of point disarms the hook and throws SimulatedCrash (simulate), or ends the
  // process at once with std::_Exit(kExitCode) (exit_process): no destructors, no flush.
  // The tp-engine executable (IMPL-255) reads TP_FAULT and calls parse_fault_point, then
  // arm(point, Mode::exit_process).
  void arm(FaultPoint point, Mode mode = Mode::simulate) noexcept {
    armed_ = point;
    mode_ = mode;
  }

  void hit(FaultPoint point) {
    if (armed_ == point) [[unlikely]] {
      fire(point);
    }
  }

private:
  [[noreturn]] void fire(FaultPoint point);
  std::optional<FaultPoint> armed_;
  Mode mode_ = Mode::simulate;
};

} // namespace tp::engine
