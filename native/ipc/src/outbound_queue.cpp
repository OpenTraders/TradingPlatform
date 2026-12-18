#include "tp/ipc/outbound_queue.hpp"

#include "tp/ipc/framing.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <system_error>
#include <utility>

namespace tp::ipc {

std::string_view to_string(QueueError error) noexcept {
  switch (error) {
  case QueueError::too_large:
    return "too_large";
  case QueueError::overflow:
    return "overflow";
  }
  std::unreachable();
}

std::expected<void, QueueError> OutboundQueue::push(FrameClass cls, std::string_view payload) {
  if (payload.size() > max_frame_payload) {
    return std::unexpected(QueueError::too_large);
  }
  const std::size_t frame_size = frame_header_size + payload.size();
  const std::size_t after = queued_bytes() + frame_size;
  if (cls == FrameClass::tick && after > limits_.tick_limit) {
    ++ticks_dropped_;
    return {};
  }
  if (after > limits_.capacity) {
    return std::unexpected(QueueError::overflow);
  }
  const std::size_t need = buf_.size() + frame_size;
  if (need > buf_.capacity()) { // geometric, and may throw before anything is appended
    buf_.reserve(std::max(need, 2 * buf_.capacity()));
  }
  append_frame(buf_, payload).value(); // size checked above; cannot fail or allocate
  return {};
}

std::expected<void, std::error_code> OutboundQueue::flush(int fd) {
  while (!empty()) {
    const std::string_view unsent = std::string_view{buf_}.substr(sent_);
    const ssize_t n = ::send(fd, unsent.data(), unsent.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN) { // == EWOULDBLOCK on Linux
        break;
      }
      return std::unexpected(std::error_code{errno, std::system_category()});
    }
    sent_ += static_cast<std::size_t>(n);
  }
  if (sent_ != 0 && sent_ * 2 >= buf_.size()) { // amortized: each byte moves at most once
    buf_.erase(0, sent_);
    sent_ = 0;
    if (buf_.empty() && buf_.capacity() > limits_.capacity) {
      std::string{}.swap(buf_); // do not keep a burst's memory for the connection's lifetime
    }
  }
  return {};
}

std::uint64_t OutboundQueue::take_ticks_dropped() noexcept {
  return std::exchange(ticks_dropped_, 0);
}

} // namespace tp::ipc
