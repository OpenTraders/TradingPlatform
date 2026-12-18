#include "test_util.hpp"
#include "tp/ipc/fd.hpp"
#include "tp/ipc/framing.hpp"

#include <cstddef>
#include <gtest/gtest.h>
#include <initializer_list>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <utility>

namespace {

using namespace tp::ipc;
using namespace tp::ipc::test;

TEST(AppendFrame, HeaderIsBigEndian) {
  EXPECT_EQ(frame("abc"), std::string("\0\0\0\3abc", 7));
  // 0xC8 has the high bit set: a sign-extending decoder would misread it.
  const std::string payload(200, 'p');
  EXPECT_EQ(frame(payload).substr(0, 4), std::string("\0\0\0\xC8", 4));
  EXPECT_EQ(decode(frame(payload)), Frames{payload});
  const std::string hand_built = std::string("\0\0\x01\x02", 4) + std::string(258, 'q');
  EXPECT_EQ(decode(hand_built), Frames{std::string(258, 'q')});

  std::string out = "x";
  EXPECT_EQ(append_frame(out, std::string(max_frame_payload + 1, 'x')).error(),
            FrameError::too_large);
  EXPECT_EQ(out, "x");
  EXPECT_EQ(to_string(FrameError::too_large), "too_large");
}

TEST(FrameDecoder, ByteByByteEndingWithEmptyFrame) {
  const std::string stream = frame("hello") + frame("world") + frame("");
  FrameDecoder decoder;
  Frames frames;
  for (const char byte : stream) {
    ASSERT_TRUE(decoder.feed(std::string_view{&byte, 1}, frames).has_value());
  }
  EXPECT_EQ(frames, (Frames{"hello", "world", ""}));
  EXPECT_TRUE(decoder.finish().has_value());
}

TEST(FrameDecoder, TwoFramesInOneRead) {
  EXPECT_EQ(decode(frame("first") + frame("second")), (Frames{"first", "second"}));
}

TEST(FrameDecoder, PayloadAtExactlyTheCap) {
  const std::string payload(max_frame_payload, 'x');
  EXPECT_EQ(decode(frame(payload)), Frames{payload});
}

TEST(FrameDecoder, LengthOverTheCapIsAStickyError) {
  // max_frame_payload + 1, and a hostile 0xFFFFFFFF; the frame before it is still delivered.
  for (const std::string &header : {std::string("\0\x10\0\x01", 4), std::string(4, '\xFF')}) {
    FrameDecoder decoder;
    Frames frames;
    EXPECT_EQ(decoder.feed(frame("ok") + header, frames).error(), FrameError::too_large);
    EXPECT_EQ(decoder.feed(frame("later"), frames).error(), FrameError::too_large);
    EXPECT_EQ(decoder.finish().error(), FrameError::too_large);
    EXPECT_EQ(frames, Frames{"ok"});
  }
}

TEST(FrameDecoder, EofMidFrameIsTruncated) {
  for (const std::size_t cut : {2U, 5U}) { // inside the header, inside the payload
    FrameDecoder decoder;
    Frames frames;
    EXPECT_TRUE(decoder.feed(frame("abc").substr(0, cut), frames).has_value());
    EXPECT_EQ(decoder.finish().error(), FrameError::truncated) << "cut at " << cut;
    EXPECT_TRUE(frames.empty());
  }
}

TEST(Fd, MovedOwnerClosesOnReset) {
  auto [first, peer] = socket_pair();
  Fd owner{std::move(first)};
  owner = Fd{};
  char byte = 0;
  EXPECT_EQ(::recv(peer.get(), &byte, 1, 0), 0); // the peer sees end of stream
}

} // namespace
