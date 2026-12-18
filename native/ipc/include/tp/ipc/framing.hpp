#pragma once

// Length-prefixed frames (ADR-0005 "Sockets and framing"). Moves bytes only: encoding and
// decoding tp.v1.Envelope is done by the caller.

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tp::ipc {

// A frame is a 4-byte big-endian unsigned payload length, then the payload.
inline constexpr std::size_t frame_header_size = 4;
inline constexpr std::size_t max_frame_payload = 1'048'576;

enum class FrameError : std::uint8_t {
  too_large, // declared or given payload above max_frame_payload
  truncated, // end of stream inside a frame
};

[[nodiscard]] std::string_view to_string(FrameError error) noexcept;

// Appends the frame for payload to out; on error out is unchanged.
[[nodiscard]] std::expected<void, FrameError> append_frame(std::string &out,
                                                           std::string_view payload);

// Splits a byte stream fed in arbitrary chunks into payloads. After an error is returned, every
// later call returns that error. An oversize length is rejected before anything is allocated.
class FrameDecoder {
public:
  // Consumes data and appends each completed payload to frames, also those completed before an
  // error in the same call.
  [[nodiscard]] std::expected<void, FrameError> feed(std::string_view data,
                                                     std::vector<std::string> &frames);
  // Call at end of stream: truncated if a frame was partly received.
  [[nodiscard]] std::expected<void, FrameError> finish();

private:
  std::string buf_;           // header bytes while remaining_ == 0, else the payload so far
  std::size_t remaining_ = 0; // payload bytes still missing; 0 while reading a header
  std::optional<FrameError> error_;
};

} // namespace tp::ipc
