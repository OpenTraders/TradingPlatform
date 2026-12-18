#include "tp/ipc/framing.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tp::ipc {

std::string_view to_string(FrameError error) noexcept {
  switch (error) {
  case FrameError::too_large:
    return "too_large";
  case FrameError::truncated:
    return "truncated";
  }
  std::unreachable();
}

std::expected<void, FrameError> append_frame(std::string &out, std::string_view payload) {
  if (payload.size() > max_frame_payload) {
    return std::unexpected(FrameError::too_large);
  }
  const auto size = static_cast<std::uint32_t>(payload.size());
  for (const unsigned shift : {24U, 16U, 8U, 0U}) {
    out.push_back(static_cast<char>((size >> shift) & 0xFFU));
  }
  out.append(payload);
  return {};
}

// Every step that can throw comes before the state change it belongs to, so the decoder stays
// consistent if an allocation fails.
std::expected<void, FrameError> FrameDecoder::feed(std::string_view data,
                                                   std::vector<std::string> &frames) {
  while (!error_ && !data.empty()) {
    if (remaining_ == 0) {
      const std::size_t take = std::min(data.size(), frame_header_size - buf_.size());
      buf_.append(data.substr(0, take));
      data.remove_prefix(take);
      if (buf_.size() < frame_header_size) {
        break;
      }
      std::uint32_t size = 0; // big-endian
      for (const char byte : buf_) {
        size = (size << 8U) | static_cast<unsigned char>(byte);
      }
      if (size > max_frame_payload) {
        error_ = FrameError::too_large;
        break;
      }
      std::string payload;
      payload.reserve(size); // bounded by the cap; the appends below then cannot throw
      buf_ = std::move(payload);
      remaining_ = size;
    }
    const std::size_t take = std::min(data.size(), remaining_);
    if (take == remaining_) {
      frames.emplace_back();
    }
    buf_.append(data.substr(0, take));
    data.remove_prefix(take);
    remaining_ -= take;
    if (remaining_ == 0) {
      frames.back().swap(buf_);
    }
  }
  if (error_) {
    return std::unexpected(*error_);
  }
  return {};
}

std::expected<void, FrameError> FrameDecoder::finish() {
  if (!error_ && (remaining_ != 0 || !buf_.empty())) {
    error_ = FrameError::truncated;
  }
  if (error_) {
    return std::unexpected(*error_);
  }
  return {};
}

} // namespace tp::ipc
