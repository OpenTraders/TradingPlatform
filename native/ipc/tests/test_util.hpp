#pragma once

#include "tp/ipc/fd.hpp"
#include "tp/ipc/framing.hpp"

#include <array>
#include <cstddef>
#include <gtest/gtest.h>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace tp::ipc::test {

using Frames = std::vector<std::string>;

// A connected non-blocking, close-on-exec Unix stream pair.
inline std::pair<Fd, Fd> socket_pair() {
  std::array<int, 2> fds{-1, -1};
  EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds.data()), 0);
  return {Fd{fds[0]}, Fd{fds[1]}};
}

inline std::string frame(std::string_view payload) {
  std::string out;
  EXPECT_TRUE(append_frame(out, payload).has_value());
  return out;
}

// All frames in bytes, which must be a whole number of frames.
inline Frames decode(std::string_view bytes) {
  FrameDecoder decoder;
  Frames frames;
  EXPECT_TRUE(decoder.feed(bytes, frames).has_value());
  EXPECT_TRUE(decoder.finish().has_value());
  return frames;
}

// One recv of at most max bytes once fd is readable (waits up to 5 s); empty on timeout, end of
// stream or error.
[[nodiscard]] inline std::string read_some(const Fd &fd, std::size_t max) {
  pollfd ready{.fd = fd.get(), .events = POLLIN, .revents = 0};
  if (::poll(&ready, 1, 5000) <= 0) {
    return {};
  }
  std::string bytes(max, '\0');
  const ssize_t got = ::recv(fd.get(), bytes.data(), max, 0);
  bytes.resize(got > 0 ? static_cast<std::size_t>(got) : 0);
  return bytes;
}

// Exactly n bytes, or fewer on timeout, end of stream or error.
[[nodiscard]] inline std::string read_exactly(const Fd &fd, std::size_t n) {
  std::string out;
  while (out.size() < n) {
    const std::string chunk = read_some(fd, n - out.size());
    if (chunk.empty()) {
      break;
    }
    out += chunk;
  }
  return out;
}

} // namespace tp::ipc::test
