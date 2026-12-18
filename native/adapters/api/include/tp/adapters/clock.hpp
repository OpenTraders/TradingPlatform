#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <limits>

namespace tp::adapters {

// The engine's only source of time (ADR-0004): SystemClock in the binary, ManualClock in tests.
// Times are int64 nanoseconds since the Unix epoch (UTC), the unit of provider_ns, so deadlines
// and broker times compare directly. Never decreases. Read only on the engine loop thread (adapters
// get time via poll(now_ns) and never call the clock from their own threads), so no
// synchronisation.
class Clock {
public:
  Clock(const Clock &) = delete;
  Clock(Clock &&) = delete;
  Clock &operator=(const Clock &) = delete;
  Clock &operator=(Clock &&) = delete;
  virtual ~Clock() = default;

  [[nodiscard]] virtual std::int64_t now_ns() = 0;

protected:
  Clock() = default;
};

// A deadline is due once now has reached it, including the exact instant.
[[nodiscard]] constexpr bool is_due(std::int64_t deadline_ns, std::int64_t now_ns) noexcept {
  return now_ns >= deadline_ns;
}

// now + delta, clamped to the int64 range instead of overflowing (INT64_MIN for a negative delta,
// else INT64_MAX).
[[nodiscard]] constexpr std::int64_t deadline_after(std::int64_t now_ns,
                                                    std::int64_t delta_ns) noexcept {
  std::int64_t deadline = 0;
  if (!__builtin_add_overflow(now_ns, delta_ns, &deadline)) {
    return deadline;
  }
  return delta_ns < 0 ? std::numeric_limits<std::int64_t>::min()
                      : std::numeric_limits<std::int64_t>::max();
}

enum class ClockError : std::uint8_t {
  backwards, // the new time is before now
  overflow,  // the new time is outside the int64 range
};

// Moves only when told to; a rejected move leaves the time unchanged.
class ManualClock final : public Clock {
public:
  explicit ManualClock(std::int64_t start_ns = 0) noexcept : now_ns_(start_ns) {}

  [[nodiscard]] std::int64_t now_ns() override { return now_ns_; }

  [[nodiscard]] std::expected<void, ClockError> set(std::int64_t ns) noexcept {
    if (ns < now_ns_) {
      return std::unexpected(ClockError::backwards);
    }
    now_ns_ = ns;
    return {};
  }

  [[nodiscard]] std::expected<void, ClockError> advance(std::int64_t delta_ns) noexcept {
    std::int64_t next = 0;
    if (__builtin_add_overflow(now_ns_, delta_ns, &next)) {
      return std::unexpected(ClockError::overflow);
    }
    return set(next);
  }

private:
  std::int64_t now_ns_;
};

// Anchored once at construction to the system clock, then advanced by the steady clock: monotonic
// (non-decreasing) and immune to wall-clock steps. Comparable with broker provider_ns up to the
// drift since start: the steady clock does not advance while the host is suspended (and NTP slews
// accumulate), so after a laptop sleep it lags wall time.
class SystemClock final : public Clock {
public:
  [[nodiscard]] std::int64_t now_ns() override {
    const auto elapsed = std::chrono::steady_clock::now() - steady0_;
    return epoch0_ns_ + static_cast<std::int64_t>(
                            std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
  }

private:
  const std::int64_t epoch0_ns_ =
      static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::system_clock::now().time_since_epoch())
                                    .count());
  const std::chrono::steady_clock::time_point steady0_ = std::chrono::steady_clock::now();
};

} // namespace tp::adapters
