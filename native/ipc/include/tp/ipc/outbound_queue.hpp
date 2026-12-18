#pragma once

// Per-connection outbound frames with the ADR-0005 flow-control rules.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>

namespace tp::ipc {

// EXECUTION (replies, order, fill and position events) is never dropped; TICK may be.
enum class FrameClass : std::uint8_t { execution, tick };

enum class QueueError : std::uint8_t {
  too_large, // payload above max_frame_payload
  overflow,  // an EXECUTION frame would exceed the capacity: close the connection (ADR-0005)
};

[[nodiscard]] std::string_view to_string(QueueError error) noexcept;

// Limits on queued (unsent) frame bytes, headers included; tick_limit must be <= capacity. The
// buffer itself can reach about twice capacity between compactions, and a buffer grown past
// capacity is released once the queue is empty.
struct OutboundLimits {
  std::size_t capacity = std::size_t{4} << 20U;   // ADR-0005 outbound buffer per connection
  std::size_t tick_limit = std::size_t{2} << 20U; // ticks are dropped above this, so a tick
                                                  // flood leaves room for execution frames
};

// One connection's outbound frames. Frames leave in push order, whatever their class. Ticks are
// dropped only in push; the gap a dropped tick leaves in the per-connection seq is always
// followed by a TicksDropped marker. The session layer therefore:
// - after each flush, if ticks_dropped() > 0 and the marker fits, pushes
//   TicksDropped{ticks_dropped()} as EXECUTION, and calls take_ticks_dropped() only once that
//   push succeeded;
// - polls for POLLOUT while !empty().
class OutboundQueue {
public:
  explicit OutboundQueue(OutboundLimits limits = {}) noexcept : limits_(limits) {}

  // A TICK frame that would exceed tick_limit is dropped and counted; that is not an error.
  [[nodiscard]] std::expected<void, QueueError> push(FrameClass cls, std::string_view payload);
  // Sends with MSG_NOSIGNAL | MSG_DONTWAIT until done or the socket would block; a partly sent
  // frame resumes at the next unsent byte. Any error other than EAGAIN means the connection is
  // broken.
  [[nodiscard]] std::expected<void, std::error_code> flush(int fd);

  [[nodiscard]] bool empty() const noexcept { return queued_bytes() == 0; }
  [[nodiscard]] std::size_t queued_bytes() const noexcept { return buf_.size() - sent_; }
  [[nodiscard]] std::uint64_t ticks_dropped() const noexcept { return ticks_dropped_; }
  // Returns the drop count and resets it to zero.
  [[nodiscard]] std::uint64_t take_ticks_dropped() noexcept;

private:
  OutboundLimits limits_;
  std::string buf_;      // framed bytes; [0, sent_) are already sent
  std::size_t sent_ = 0; // a partly sent frame resumes here
  std::uint64_t ticks_dropped_ = 0;
};

} // namespace tp::ipc
