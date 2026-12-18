#include "test_util.hpp"
#include "tp/ipc/fd.hpp"
#include "tp/ipc/framing.hpp"
#include "tp/ipc/outbound_queue.hpp"

#include <cerrno>
#include <cstddef>
#include <gtest/gtest.h>
#include <string>
#include <sys/socket.h>
#include <system_error>

namespace {

using namespace tp::ipc;
using namespace tp::ipc::test;

// Each 2-byte payload is a 6-byte frame.
constexpr OutboundLimits small{.capacity = 30, .tick_limit = 18};

// Alternates flush and read until total bytes have arrived; fewer if either side fails.
[[nodiscard]] std::string pump(OutboundQueue &queue, int writer, const Fd &reader,
                               std::size_t total) {
  std::string received;
  while (received.size() < total && queue.flush(writer).has_value()) {
    const std::string chunk = read_some(reader, total - received.size());
    if (chunk.empty()) {
      break;
    }
    received += chunk;
  }
  return received;
}

TEST(OutboundQueue, TickAboveTheLimitIsDroppedAndCounted) {
  OutboundQueue queue{small};
  EXPECT_TRUE(queue.push(FrameClass::tick, "t1").has_value());
  EXPECT_TRUE(queue.push(FrameClass::execution, "e1").has_value());
  EXPECT_TRUE(queue.push(FrameClass::tick, "t2").has_value()); // exactly 18: accepted
  EXPECT_TRUE(queue.push(FrameClass::tick, "t3").has_value()); // 24 > 18: dropped
  EXPECT_TRUE(queue.push(FrameClass::tick, "t4").has_value()); // dropped
  EXPECT_EQ(queue.queued_bytes(), 18U);
  EXPECT_EQ(queue.ticks_dropped(), 2U);
  EXPECT_EQ(queue.take_ticks_dropped(), 2U);
  EXPECT_EQ(queue.ticks_dropped(), 0U);
}

TEST(OutboundQueue, ExecutionOverflowAndTooLargeAreErrors) {
  OutboundQueue queue{small};
  for (int i = 0; i < 5; ++i) {
    EXPECT_TRUE(queue.push(FrameClass::execution, "ex").has_value());
  }
  EXPECT_EQ(queue.push(FrameClass::execution, "ex").error(), QueueError::overflow);
  EXPECT_EQ(queue.queued_bytes(), 30U);
  EXPECT_EQ(queue.push(FrameClass::tick, std::string(max_frame_payload + 1, 'x')).error(),
            QueueError::too_large);
  EXPECT_EQ(to_string(QueueError::overflow), "overflow");
}

TEST(OutboundQueue, FramesLeaveInPushOrder) {
  OutboundQueue queue{small};
  for (const FrameClass cls : {FrameClass::tick, FrameClass::execution, FrameClass::tick}) {
    EXPECT_TRUE(queue.push(cls, cls == FrameClass::tick ? "tk" : "ex").has_value());
  }
  auto [a, b] = socket_pair();
  EXPECT_TRUE(queue.flush(a.get()).has_value());
  EXPECT_TRUE(queue.empty());
  EXPECT_EQ(decode(read_exactly(b, 18)), (Frames{"tk", "ex", "tk"}));
}

TEST(OutboundQueue, PartialWriteResumesWhereItStopped) {
  auto [a, b] = socket_pair();
  const int sndbuf = 16 * 1024; // many partial writes and compactions
  // NOLINTNEXTLINE(misc-include-cleaner): glibc defines SOL_SOCKET/SO_SNDBUF in <asm/socket.h>
  ASSERT_EQ(::setsockopt(a.get(), SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)), 0);
  OutboundQueue queue;
  const Frames sent{std::string(300'001, 'a'), std::string(200'003, 'b')};
  ASSERT_TRUE(queue.push(FrameClass::execution, sent[0]).has_value());
  ASSERT_TRUE(queue.push(FrameClass::execution, sent[1]).has_value());
  const std::size_t total = queue.queued_bytes();
  ASSERT_TRUE(queue.flush(a.get()).has_value());
  ASSERT_FALSE(queue.empty()); // the socket buffer is full, the rest waits
  const std::string received = pump(queue, a.get(), b, total);
  EXPECT_TRUE(queue.empty());
  EXPECT_EQ(received.size(), total);
  EXPECT_EQ(decode(received), sent);
}

TEST(OutboundQueue, PeerClosedIsAnErrorNotSigpipe) {
  auto [a, b] = socket_pair();
  b = Fd{};
  OutboundQueue queue;
  ASSERT_TRUE(queue.push(FrameClass::execution, "x").has_value());
  EXPECT_EQ(queue.flush(a.get()).error(), std::error_code(EPIPE, std::system_category()));
  EXPECT_FALSE(queue.empty());
}

} // namespace
