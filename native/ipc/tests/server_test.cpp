#include "test_util.hpp"
#include "tp/adapters/clock.hpp"
#include "tp/ipc/fd.hpp"
#include "tp/ipc/framing.hpp"
#include "tp/ipc/outbound_queue.hpp"
#include "tp/ipc/server.hpp"
#include "tp/ipc/server_session.hpp"
#include "tp/ipc/socket.hpp"
#include "tp/testing/temp_dir.hpp"
#include "tp/v1/common.pb.h"
#include "tp/v1/session.pb.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <gtest/gtest.h>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using namespace tp::ipc;
using namespace tp::ipc::test;

using Received = std::vector<std::pair<ConnId, std::uint64_t>>; // connection, correlation id

struct Log {
  std::map<ConnId, Listener> opened;
  Received frames;
  std::vector<ConnId> closed;
  std::vector<std::size_t> closed_at_open; // closed.size() at each on_open
  std::map<ConnId, ConnId> close_with;     // on_close(first) closes second
};

// The i-th of flood_frames replies of 64 KiB: together more than a socket buffer takes at once.
constexpr std::uint64_t flood_frames = 16;
[[nodiscard]] tp::v1::Envelope flood_reply(std::uint64_t i) {
  tp::v1::Envelope envelope;
  envelope.set_correlation_id(i);
  envelope.mutable_error()->set_message(std::string(std::size_t{64} << 10U, 'a'));
  return envelope;
}

// Records every call and echoes each frame back on its connection. After the echo, a frame with
// correlation id close_on closes its own connection, one with close_other + n connection n, and
// one with flood queues the flood replies.
class Recorder final : public Handler {
public:
  Recorder(Log &log, const std::unique_ptr<Server> &server) : log_(&log), server_(&server) {}
  static constexpr std::uint64_t close_on = 99;
  static constexpr std::uint64_t close_other = 1000;
  static constexpr std::uint64_t flood = 98;

  void on_open(ConnId conn, Listener listener) override {
    log_->opened.emplace(conn, listener);
    log_->closed_at_open.push_back(log_->closed.size());
  }
  void on_frame(ConnId conn, const tp::v1::Envelope &envelope) override {
    log_->frames.emplace_back(conn, envelope.correlation_id());
    EXPECT_TRUE((*server_)->send(conn, FrameClass::execution, envelope).has_value());
    if (envelope.correlation_id() == close_on) {
      (*server_)->close(conn);
    } else if (envelope.correlation_id() > close_other) {
      (*server_)->close(envelope.correlation_id() - close_other);
    } else if (envelope.correlation_id() == flood) {
      for (std::uint64_t i = 0; i < flood_frames; ++i) {
        EXPECT_TRUE((*server_)->send(conn, FrameClass::execution, flood_reply(i)).has_value());
      }
    }
  }
  void on_close(ConnId conn) override {
    log_->closed.push_back(conn);
    if (const auto it = log_->close_with.find(conn); it != log_->close_with.end()) {
      (*server_)->close(it->second);
    }
  }

private:
  Log *log_;
  const std::unique_ptr<Server> *server_;
};

[[nodiscard]] std::string request(std::uint64_t correlation_id) {
  tp::v1::Envelope envelope;
  envelope.set_correlation_id(correlation_id);
  envelope.mutable_engine_status_request();
  return frame(envelope.SerializeAsString());
}

void write_all(const Fd &fd, const std::string &bytes) {
  ASSERT_EQ(::write(fd.get(), bytes.data(), bytes.size()), static_cast<ssize_t>(bytes.size()));
}

// The next frame from fd as an Envelope; an empty one, and a test failure, if none arrives.
[[nodiscard]] tp::v1::Envelope read_envelope(const Fd &fd) {
  const std::string header = read_exactly(fd, frame_header_size);
  tp::v1::Envelope envelope;
  if (header.size() != frame_header_size) {
    ADD_FAILURE() << "no frame";
    return envelope;
  }
  std::size_t size = 0;
  for (const char byte : header) { // big-endian
    size = (size << 8U) | static_cast<unsigned char>(byte);
  }
  EXPECT_TRUE(envelope.ParseFromString(read_exactly(fd, size)));
  return envelope;
}

// Appends to got what fd has now, never waiting; returns how much that was.
std::size_t drain(const Fd &fd, std::string &got) {
  const std::size_t before = got.size();
  std::string chunk(std::size_t{1} << 16U, '\0');
  for (ssize_t n = 0; (n = ::recv(fd.get(), chunk.data(), chunk.size(), MSG_DONTWAIT)) > 0;) {
    got.append(chunk, 0, static_cast<std::size_t>(n));
  }
  return got.size() - before;
}

// The server already closed fd's peer, so this never waits.
[[nodiscard]] bool at_eof(const Fd &fd) {
  char byte = 0;
  return ::recv(fd.get(), &byte, 1, MSG_DONTWAIT) == 0;
}

// A Server listening in the test directory.
class ServerTest : public tp::test::TempDirTest {
protected:
  void SetUp() override {
    TempDirTest::SetUp();
    if (HasFatalFailure()) {
      return;
    }
    auto server = Server::listen(dir(), recorder_);
    ASSERT_TRUE(server.has_value()) << server.error().message();
    server_ = std::make_unique<Server>(std::move(*server));
  }
  void TearDown() override {
    server_.reset();
    TempDirTest::TearDown();
  }

  [[nodiscard]] Fd connect(const std::string &name) const {
    auto fd = unix_connect(dir() + "/" + name);
    EXPECT_TRUE(fd.has_value()) << name;
    return fd ? std::move(*fd) : Fd{};
  }

  // Steps the server until done() holds. Each step returns as soon as a socket is ready, so this
  // only waits when a test is about to fail.
  template <typename Done> [[nodiscard]] bool step_until(const Done &done) {
    for (int step = 0; step < 20 && !done(); ++step) {
      EXPECT_TRUE(server_->run_once(5000).has_value());
    }
    return done();
  }

  // On a new connection, a request then bad: the reply, an error frame, then end of stream.
  void expect_rejected(const std::string &bad) {
    const Fd client = connect("strategy.sock");
    write_all(client, request(1) + bad);
    const std::size_t closed = log_.closed.size();
    ASSERT_TRUE(step_until([&] { return log_.closed.size() > closed; }));
    EXPECT_EQ(log_.frames.back(), (std::pair{log_.closed.back(), std::uint64_t{1}}));
    EXPECT_EQ(read_envelope(client).correlation_id(), 1U);
    EXPECT_EQ(read_envelope(client).error().code(), tp::v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_TRUE(at_eof(client));
  }

  // NOLINTBEGIN(*-non-private-member-variables-in-classes)
  Log log_;
  std::unique_ptr<Server> server_;
  Recorder recorder_{log_, server_};
  // NOLINTEND(*-non-private-member-variables-in-classes)
};

TEST_F(ServerTest, ListensOnBothSocketsWithTheirModes) {
  for (const auto &[name, mode] : {std::pair{"strategy.sock", 0660U}, {"control.sock", 0600U}}) {
    struct stat info{};
    ASSERT_EQ(::stat((dir() + "/" + name).c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777U, mode) << name;
  }
  const Fd strategy = connect("strategy.sock");
  const Fd control = connect("control.sock");
  ASSERT_TRUE(step_until([&] { return log_.opened.size() == 2; }));
  EXPECT_EQ(log_.opened,
            (std::map<ConnId, Listener>{{1, Listener::strategy}, {2, Listener::control}}));
}

TEST_F(ServerTest, FailedListenLeavesNoNewSocketFile) {
  const auto again = Server::listen(dir(), recorder_);
  ASSERT_FALSE(again.has_value());
  EXPECT_EQ(again.error(), std::errc::address_in_use);
  // With strategy.sock free and control.sock taken, the strategy.sock just bound is removed again.
  ASSERT_EQ(::unlink((dir() + "/strategy.sock").c_str()), 0);
  EXPECT_FALSE(Server::listen(dir(), recorder_).has_value());
  EXPECT_FALSE(std::filesystem::exists(dir() + "/strategy.sock"));
}

TEST_F(ServerTest, FrameSplitAcrossStepsRoundTrips) {
  const Fd client = connect("control.sock");
  const std::string bytes = request(7);
  write_all(client, bytes.substr(0, 5));
  ASSERT_TRUE(step_until([&] { return !log_.opened.empty(); }));
  ASSERT_TRUE(server_->run_once(5000).has_value()); // reads the partial frame
  EXPECT_TRUE(log_.frames.empty());
  write_all(client, bytes.substr(5));
  ASSERT_TRUE(step_until([&] { return !log_.frames.empty(); }));
  EXPECT_EQ(log_.frames, (Received{{1, 7}}));
  const tp::v1::Envelope reply = read_envelope(client); // sent in the step that delivered it
  EXPECT_EQ(reply.correlation_id(), 7U);
  EXPECT_TRUE(reply.has_engine_status_request());
}

TEST_F(ServerTest, BadFrameGetsAnErrorFrameThenClose) {
  expect_rejected(std::string("\0\x10\0\x01", 4)); // a length above the 1 MiB cap
  expect_rejected(frame("\xFF"));                  // a payload that is not an Envelope
  EXPECT_EQ(log_.closed.size(), 2U);
  EXPECT_EQ(server_->connection_count(), 0U);
}

TEST_F(ServerTest, PeerEofMidFrameClosesWithoutAFrame) {
  Fd client = connect("strategy.sock");
  write_all(client, request(3).substr(0, 6));
  client = Fd{};
  ASSERT_TRUE(step_until([&] { return !log_.closed.empty(); }));
  EXPECT_EQ(log_.closed, std::vector<ConnId>{1});
  EXPECT_TRUE(log_.frames.empty());
  EXPECT_EQ(server_->connection_count(), 0U);
}

TEST_F(ServerTest, ManyConnectionsEachGetTheirOwnReplies) {
  constexpr std::uint64_t count = 50; // within the listen backlog
  constexpr std::array names{"strategy.sock", "control.sock"};
  constexpr std::array listeners_by{Listener::strategy, Listener::control};
  std::vector<Fd> clients;
  for (std::uint64_t i = 0; i < count; ++i) { // even correlation ids use strategy.sock
    clients.push_back(connect(names.at(i % 2)));
    write_all(clients.back(), request(100 + i));
  }
  ASSERT_TRUE(step_until([&] { return log_.frames.size() == count; }));
  std::map<ConnId, Listener> listeners;
  Received replies; // each on the connection of its request
  for (const auto &[conn, correlation] : log_.frames) {
    listeners.emplace(conn, listeners_by.at(correlation % 2));
    replies.emplace_back(conn, read_envelope(clients[correlation - 100]).correlation_id());
  }
  EXPECT_EQ(log_.opened, listeners);
  EXPECT_EQ(replies, log_.frames);
  clients.clear();
  ASSERT_TRUE(step_until([&] { return log_.closed.size() == count; }));
  EXPECT_EQ(server_->connection_count(), 0U);
}

TEST_F(ServerTest, AcceptOutOfFdsIsRetriedWithoutAClose) {
  const Fd client = connect("strategy.sock");
  rlimit saved{};
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &saved), 0);
  const int lowest_free = ::dup(client.get());
  ASSERT_GE(lowest_free, 0);
  ::close(lowest_free);
  rlimit low = saved;
  low.rlim_cur = static_cast<rlim_t>(lowest_free); // the accepted fd would need lowest_free
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &low), 0);
  const auto step = server_->run_once(5000); // accept fails with EMFILE
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &saved), 0);
  ASSERT_TRUE(step.has_value());
  EXPECT_TRUE(log_.opened.empty());
  // The next step skips the listeners; the one after polls them again, though nothing closed.
  ASSERT_TRUE(server_->run_once(0).has_value());
  EXPECT_TRUE(log_.opened.empty());
  ASSERT_TRUE(server_->run_once(0).has_value());
  EXPECT_EQ(log_.opened.size(), 1U);
}

TEST_F(ServerTest, HandlerCloseSendsWhatIsQueuedAndDropsLaterFrames) {
  const Fd client = connect("strategy.sock");
  write_all(client, request(Recorder::close_on) + request(5));
  ASSERT_TRUE(step_until([&] { return !log_.closed.empty(); }));
  EXPECT_EQ(log_.frames, (Received{{1, Recorder::close_on}}));
  EXPECT_EQ(log_.closed, std::vector<ConnId>{1});
  EXPECT_EQ(read_envelope(client).correlation_id(), Recorder::close_on);
  EXPECT_TRUE(at_eof(client));
}

TEST_F(ServerTest, CloseOutsideRunOnceIsDeliveredBeforeThePoll) {
  const Fd first = connect("strategy.sock");
  ASSERT_TRUE(step_until([&] { return log_.opened.size() == 1; }));
  server_->close(1);
  const Fd second = connect("strategy.sock");
  ASSERT_TRUE(step_until([&] { return log_.opened.size() == 2; }));
  EXPECT_EQ(log_.closed, std::vector<ConnId>{1});
  EXPECT_EQ(log_.closed_at_open, (std::vector<std::size_t>{0, 1})); // on_close(1) came first
}

TEST_F(ServerTest, HandlerMayCloseAnotherConnection) {
  const Fd first = connect("strategy.sock");
  const Fd second = connect("strategy.sock");
  ASSERT_TRUE(step_until([&] { return log_.opened.size() == 2; }));
  write_all(second, request(Recorder::close_other + 1));
  ASSERT_TRUE(step_until([&] { return !log_.closed.empty(); }));
  EXPECT_EQ(log_.closed, std::vector<ConnId>{1});
  EXPECT_TRUE(at_eof(first));
  EXPECT_EQ(server_->connection_count(), 1U);
}

TEST_F(ServerTest, OnCloseMayCloseAnotherConnectionInTheSameStep) {
  Fd first = connect("strategy.sock");
  const Fd second = connect("strategy.sock");
  ASSERT_TRUE(step_until([&] { return log_.opened.size() == 2; }));
  log_.close_with[1] = 2;
  first = Fd{};
  ASSERT_TRUE(step_until([&] { return !log_.closed.empty(); }));
  EXPECT_EQ(log_.closed, (std::vector<ConnId>{1, 2}));
  EXPECT_TRUE(at_eof(second));
}

TEST_F(ServerTest, RepliesBeyondTheSocketBufferArriveAsItDrains) {
  const Fd client = connect("strategy.sock");
  write_all(client, request(Recorder::flood));
  std::string want = request(Recorder::flood); // the echo, then the flood
  for (std::uint64_t i = 0; i < flood_frames; ++i) {
    want += frame(flood_reply(i).SerializeAsString());
  }
  // Each step wakes on POLLOUT once the client has drained, never waiting out its timeout.
  std::string got;
  int steps_with_data = 0;
  for (int step = 0; step < 100 && got.size() < want.size(); ++step) {
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(server_->run_once(5000).has_value());
    ASSERT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds{2500}) << step;
    steps_with_data += drain(client, got) > 0 ? 1 : 0;
  }
  EXPECT_GE(steps_with_data, 2); // else it all fit in the socket buffer: POLLOUT went untested
  EXPECT_TRUE(got == want);      // not EXPECT_EQ, which would print megabytes
}

TEST_F(ServerTest, PeerGoneWithRepliesQueuedClosesOnce) {
  {
    const Fd client = connect("strategy.sock");
    write_all(client, request(5));
  } // gone before the server reads the request, so its echo cannot be written
  ASSERT_TRUE(step_until([&] { return !log_.frames.empty(); }));
  EXPECT_EQ(log_.closed, std::vector<ConnId>{1}); // in the step that read the request
  ASSERT_TRUE(server_->run_once(0).has_value());
  EXPECT_EQ(log_.closed, std::vector<ConnId>{1});
  EXPECT_EQ(server_->connection_count(), 0U);
}

TEST_F(ServerTest, SendReturnsQueueErrorsAndIgnoresUnknownConnections) {
  const Fd client = connect("strategy.sock");
  ASSERT_TRUE(step_until([&] { return log_.opened.size() == 1; }));
  tp::v1::Envelope big;
  big.mutable_error()->set_message(std::string(max_frame_payload, 'x'));
  EXPECT_EQ(server_->send(1, FrameClass::execution, big), std::unexpected{QueueError::too_large});
  big.mutable_error()->set_message(std::string(max_frame_payload / 2, 'x'));
  std::expected<void, QueueError> sent;
  for (int i = 0; i < 9 && sent; ++i) { // the 4 MiB capacity takes 7 of these
    sent = server_->send(1, FrameClass::execution, big);
  }
  EXPECT_EQ(sent, std::unexpected{QueueError::overflow});
  server_->close(1);
  EXPECT_TRUE(server_->send(1, FrameClass::execution, big).has_value()); // closed
  EXPECT_TRUE(server_->send(7, FrameClass::execution, big).has_value()); // never opened
  EXPECT_EQ(server_->connection_count(), 0U);
}

// A framed Hello, changed by edit if given.
[[nodiscard]] std::string hello(tp::v1::Role role, std::uint32_t major = 1,
                                void (*edit)(tp::v1::Hello &) = nullptr) {
  tp::v1::Envelope envelope;
  envelope.set_correlation_id(1);
  auto &body = *envelope.mutable_hello();
  body.mutable_protocol_version()->set_major(major);
  body.set_role(role);
  if (role == tp::v1::ROLE_STRATEGY) {
    body.set_strategy_id("s1");
    body.set_deployment_id("d1");
  }
  if (edit != nullptr) {
    edit(body);
  }
  return frame(envelope.SerializeAsString());
}

// reply is the HelloAck to hello(), refused with code or accepted if code is UNSPECIFIED.
void expect_ack(const tp::v1::Envelope &reply, tp::v1::ErrorCode code) {
  EXPECT_EQ(reply.correlation_id(), 1U);
  EXPECT_EQ(reply.hello_ack().error().code(), code);
  EXPECT_EQ(reply.hello_ack().engine_instance(), code == tp::v1::ERROR_CODE_UNSPECIFIED ? 7U : 0U);
  EXPECT_EQ(reply.hello_ack().engine_version(), "1.2.3");
  EXPECT_EQ(reply.hello_ack().protocol_version().major(), 1U);
}

// A Session listening in the test directory; the fixture is its handler and records its calls.
class SessionTest : public tp::test::TempDirTest, public SessionHandler {
protected:
  void SetUp() override {
    TempDirTest::SetUp();
    if (!HasFatalFailure()) {
      ASSERT_TRUE(session_.listen(dir()).has_value());
    }
  }
  std::optional<tp::v1::Error> on_hello(ConnId conn, const tp::v1::Hello & /*hello*/) override {
    hellos_.push_back(conn);
    return refuse_;
  }
  void on_request(ConnId conn, const tp::v1::Envelope &request) override {
    requests_.emplace_back(conn, request.correlation_id());
  }
  void on_closed(ConnId conn) override { closed_.push_back(conn); }

  // A connection to listener's socket that sent bytes, which the session accepted and read.
  [[nodiscard]] Fd open(Listener listener, const std::string &bytes) {
    auto fd =
        unix_connect(dir() + (listener == Listener::strategy ? "/strategy.sock" : "/control.sock"));
    EXPECT_TRUE(fd.has_value());
    write_all(*fd, bytes);
    step(); // accepts
    step(); // reads
    return fd ? std::move(*fd) : Fd{};
  }
  void step(int timeout_ms = 5000) { EXPECT_TRUE(session_.run_once(timeout_ms).has_value()); }

  // NOLINTBEGIN(*-non-private-member-variables-in-classes)
  std::vector<ConnId> hellos_;
  Received requests_;
  std::vector<ConnId> closed_;
  std::optional<tp::v1::Error> refuse_; // on_hello's answer
  tp::adapters::ManualClock clock_{1'000};
  Session session_{
      *this,
      clock_,
      {.engine_version = "1.2.3",
       .engine_instance = 7,
       .limits = {.capacity = std::size_t{64} << 10U, .tick_limit = std::size_t{16} << 10U}}};
  // NOLINTEND(*-non-private-member-variables-in-classes)
};

TEST_F(SessionTest, HelloIsAcknowledgedWithTheEngineInstance) {
  const Fd strategy = open(Listener::strategy, hello(tp::v1::ROLE_STRATEGY));
  Fd control = open(Listener::control, hello(tp::v1::ROLE_OPERATOR));
  expect_ack(read_envelope(strategy), tp::v1::ERROR_CODE_UNSPECIFIED);
  expect_ack(read_envelope(control), tp::v1::ERROR_CODE_UNSPECIFIED);
  write_all(control, request(5));
  step();
  EXPECT_EQ(requests_, (Received{{2, 5}}));
  control = Fd{};
  step();
  EXPECT_EQ(closed_, std::vector<ConnId>{2});
  Session no_instance{*this, clock_, {.engine_version = "1.2.3"}}; // engine_instance 0
  EXPECT_EQ(no_instance.listen(dir()).error(), std::errc::invalid_argument);
}

TEST_F(SessionTest, RefusedHelloIsAnsweredThenClosed) {
  refuse_.emplace().set_code(tp::v1::ERROR_CODE_NOT_STARTED);
  for (const std::uint32_t major : {0U, 2U, 1U}) { // the handler refuses the compatible one
    const Fd client = open(Listener::strategy, hello(tp::v1::ROLE_STRATEGY, major));
    expect_ack(read_envelope(client), major == 1 ? tp::v1::ERROR_CODE_NOT_STARTED
                                                 : tp::v1::ERROR_CODE_PROTOCOL_INCOMPATIBLE);
    EXPECT_TRUE(at_eof(client));
  }
  EXPECT_EQ(hellos_, std::vector<ConnId>{3}); // only a compatible Hello reaches the handler
  EXPECT_TRUE(closed_.empty());               // none was accepted
}

TEST_F(SessionTest, FirstFrameMustBeHello) {
  const Fd client = open(Listener::strategy, request(4));
  const tp::v1::Envelope reply = read_envelope(client);
  EXPECT_EQ(reply.correlation_id(), 4U);
  EXPECT_EQ(reply.error().code(), tp::v1::ERROR_CODE_INVALID_ARGUMENT);
  EXPECT_TRUE(at_eof(client));
  EXPECT_TRUE(requests_.empty());
}

// The next frame from fd is an error with this correlation id and code.
void expect_error(const Fd &fd, std::uint64_t correlation_id, tp::v1::ErrorCode code) {
  const tp::v1::Envelope reply = read_envelope(fd);
  EXPECT_EQ(reply.correlation_id(), correlation_id);
  EXPECT_EQ(reply.error().code(), code);
}

// Never waits: true while fd is open with nothing to read.
[[nodiscard]] bool idle(const Fd &fd) {
  char byte = 0;
  return ::recv(fd.get(), &byte, 1, MSG_DONTWAIT) < 0;
}

TEST_F(SessionTest, NoHelloWithinFiveSecondsCloses) {
  auto client = unix_connect(dir() + "/strategy.sock");
  ASSERT_TRUE(client.has_value());
  step(); // accepts
  ASSERT_TRUE(clock_.advance(4'999'999'999).has_value());
  step(-1); // no timeout, yet wakes for the deadline: about 1 ms on the manual clock
  EXPECT_TRUE(idle(*client));
  ASSERT_TRUE(clock_.advance(1).has_value());
  const auto start = std::chrono::steady_clock::now();
  step(-1); // does not wait: the deadline is due
  EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::milliseconds{2500});
  expect_error(*client, 0, tp::v1::ERROR_CODE_INVALID_ARGUMENT);
  EXPECT_TRUE(at_eof(*client));
}

TEST_F(SessionTest, HelloOfTheWrongRoleOrIdsIsRefused) {
  using Edit = void (*)(tp::v1::Hello &);
  for (const auto &[listener, role, edit] :
       std::array<std::tuple<Listener, tp::v1::Role, Edit>, 6>{{
           {Listener::control, tp::v1::ROLE_STRATEGY,
            [](tp::v1::Hello &h) { h.clear_strategy_id(), h.clear_deployment_id(); }},
           {Listener::strategy, tp::v1::ROLE_OPERATOR,
            [](tp::v1::Hello &h) { h.set_strategy_id("s1"), h.set_deployment_id("d1"); }},
           {Listener::strategy, tp::v1::ROLE_STRATEGY,
            [](tp::v1::Hello &h) { h.set_strategy_id("operator"); }},
           {Listener::strategy, tp::v1::ROLE_STRATEGY,
            [](tp::v1::Hello &h) { h.set_strategy_id("a b"); }},
           {Listener::strategy, tp::v1::ROLE_STRATEGY,
            [](tp::v1::Hello &h) { h.clear_deployment_id(); }},
           {Listener::control, tp::v1::ROLE_OPERATOR,
            [](tp::v1::Hello &h) { h.set_deployment_id("d1"); }},
       }}) {
    const Fd client = open(listener, hello(role, 1, edit));
    expect_ack(read_envelope(client), tp::v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_TRUE(at_eof(client));
  }
  EXPECT_TRUE(hellos_.empty());
}

// A framed Envelope with this correlation id and the body that body sets.
[[nodiscard]] std::string framed(std::uint64_t correlation_id, void (*body)(tp::v1::Envelope &)) {
  tp::v1::Envelope envelope;
  envelope.set_correlation_id(correlation_id);
  body(envelope);
  return frame(envelope.SerializeAsString());
}

void get_order(tp::v1::Envelope &envelope) { envelope.mutable_get_order(); }

TEST_F(SessionTest, OnlyRequestsOfTheSocketsRoleAreDispatched) {
  const Fd client =
      open(Listener::strategy,
           hello(tp::v1::ROLE_STRATEGY) + request(3) + framed(4, get_order) +
               framed(5, [](tp::v1::Envelope &e) { e.mutable_order_result(); }) +
               framed(6, [](tp::v1::Envelope & /*e*/) {}) + hello(tp::v1::ROLE_STRATEGY));
  const Fd control = open(Listener::control, hello(tp::v1::ROLE_OPERATOR) + framed(7, get_order));
  expect_ack(read_envelope(client), tp::v1::ERROR_CODE_UNSPECIFIED);
  // EngineStatus (operator only), OrderResult (engine only), no body, a second Hello
  for (const std::uint64_t correlation_id : {3U, 5U, 6U, 1U}) {
    expect_error(client, correlation_id, tp::v1::ERROR_CODE_INVALID_ARGUMENT);
  }
  expect_ack(read_envelope(control), tp::v1::ERROR_CODE_UNSPECIFIED);
  expect_error(control, 7, tp::v1::ERROR_CODE_INVALID_ARGUMENT); // GetOrder: strategies only
  EXPECT_EQ(requests_, (Received{{1, 4}}));
  EXPECT_TRUE(idle(client));
}

// Each closes after an error frame; the connections whose Hello was accepted get on_closed.
TEST_F(SessionTest, ProtocolViolationsClose) {
  tp::v1::Envelope zero; // a Hello with correlation 0
  ASSERT_TRUE(zero.ParseFromString(hello(tp::v1::ROLE_OPERATOR).substr(frame_header_size)));
  zero.clear_correlation_id();
  const std::string ok = hello(tp::v1::ROLE_OPERATOR);
  for (const auto &[bytes, correlation_id] : std::array<std::pair<std::string, std::uint64_t>, 4>{{
           {frame(zero.SerializeAsString()), 0},
           {ok + request(0), 0},                                // reserved for bus events
           {ok + request(5) + request(5) + request(6), 5},      // 5 awaits its reply
           {ok + request(1) + hello(tp::v1::ROLE_OPERATOR), 1}, // even in a refused body
       }}) {
    const Fd client = open(Listener::control, bytes);
    if (bytes.starts_with(ok)) {
      expect_ack(read_envelope(client), tp::v1::ERROR_CODE_UNSPECIFIED);
    }
    expect_error(client, correlation_id, tp::v1::ERROR_CODE_INVALID_ARGUMENT);
    EXPECT_TRUE(at_eof(client));
  }
  EXPECT_EQ(hellos_.size(), 3U);
  EXPECT_EQ(requests_, (Received{{3, 5}, {4, 1}})); // nothing after a violation
  EXPECT_EQ(closed_.size(), 3U);
}

TEST_F(SessionTest, RepliesInAnyOrderEachExactlyOnce) {
  const Fd client = open(Listener::control, hello(tp::v1::ROLE_OPERATOR) + request(5) + request(6));
  expect_ack(read_envelope(client), tp::v1::ERROR_CODE_UNSPECIFIED);
  EXPECT_EQ(requests_, (Received{{1, 5}, {1, 6}}));
  tp::v1::Envelope result;
  result.set_seq(9);
  result.mutable_engine_status_result();
  session_.reply(1, result, 6);
  session_.reply(1, result, 5);
  session_.reply(1, result, 5); // a second reply, and one to an unknown id, are dropped
  session_.reply(1, result, 9);
  write_all(client, request(5)); // answered, so 5 may be used again
  step();
  const tp::v1::Envelope first = read_envelope(client);
  EXPECT_EQ(first.correlation_id(), 6U);
  EXPECT_EQ(first.seq(), 0U); // only bus events carry seq
  EXPECT_EQ(read_envelope(client).correlation_id(), 5U);
  EXPECT_EQ(requests_.size(), 3U);
  EXPECT_TRUE(idle(client)); // no other reply
}

TEST_F(SessionTest, BusyBeforeAcceptance) {
  std::string bytes = hello(tp::v1::ROLE_OPERATOR);
  for (std::uint64_t i = 1; i <= 65; ++i) {
    bytes += request(100 + i);
  }
  const Fd client = open(Listener::control, bytes);
  expect_ack(read_envelope(client), tp::v1::ERROR_CODE_UNSPECIFIED);
  EXPECT_EQ(requests_.size(), 64U);
  expect_error(client, 165, tp::v1::ERROR_CODE_BUSY);
  session_.reply(1, tp::v1::Envelope{}, 101);
  write_all(client, request(166)); // one in flight less, so it is accepted
  step();
  EXPECT_EQ(read_envelope(client).correlation_id(), 101U);
  EXPECT_EQ(requests_.back(), (std::pair{ConnId{1}, std::uint64_t{166}}));
}

// Reads ticks with correlation 0 and seq 1, 2, ... from fd and returns their count; after is the
// frame that follows them.
std::uint64_t read_ticks(const Fd &fd, tp::v1::Envelope &after) {
  std::uint64_t count = 0;
  for (after = read_envelope(fd);
       after.has_tick() && after.seq() == count + 1 && after.correlation_id() == 0;
       after = read_envelope(fd)) {
    ++count;
  }
  return count;
}

TEST_F(SessionTest, TickBurstGetsTicksDropped) {
  const Fd strategy = open(Listener::strategy, hello(tp::v1::ROLE_STRATEGY));
  const Fd control = open(Listener::control, hello(tp::v1::ROLE_OPERATOR));
  const auto no_hello = unix_connect(dir() + "/strategy.sock");
  ASSERT_TRUE(no_hello.has_value());
  step(0); // accepts it
  expect_ack(read_envelope(strategy), tp::v1::ERROR_CODE_UNSPECIFIED);
  expect_ack(read_envelope(control), tp::v1::ERROR_CODE_UNSPECIFIED);
  tp::v1::Envelope tick;
  tick.set_correlation_id(4); // cleared: bus events carry correlation 0
  tick.mutable_tick()->mutable_instrument()->set_value("NSE:INFY");
  constexpr std::uint64_t ticks = 2000; // about 40 KiB, so above the 16 KiB tick limit
  for (std::uint64_t i = 0; i < ticks; ++i) {
    session_.broadcast(FrameClass::tick, tick);
  }
  step(0); // writes the queued ticks, then queues TicksDropped
  step(0); // writes it
  tp::v1::Envelope event;
  const std::uint64_t sent = read_ticks(strategy, event);
  EXPECT_GT(sent, 0U);
  EXPECT_EQ(event.ticks_dropped().count(), ticks - sent);
  EXPECT_EQ(event.seq(), ticks + 1); // the gap of the dropped ticks, then the marker's own seq
  session_.publish(1, FrameClass::tick, tick);
  step(0);
  const tp::v1::Envelope again = read_envelope(strategy);
  EXPECT_TRUE(again.has_tick()); // no second marker
  EXPECT_EQ(again.seq(), ticks + 2);
  EXPECT_TRUE(idle(control));   // bus events go to strategies only,
  EXPECT_TRUE(idle(*no_hello)); // once their Hello is accepted
  EXPECT_TRUE(closed_.empty());
}

TEST_F(SessionTest, ExecutionEventOverflowCloses) {
  const std::string small = dir() + "/small"; // a Session whose 4 KiB buffer any socket takes
  ASSERT_TRUE(std::filesystem::create_directory(small));
  Session session{*this,
                  clock_,
                  {.engine_version = "1.2.3",
                   .engine_instance = 7,
                   .limits = {.capacity = std::size_t{4} << 10U, .tick_limit = 1U << 10U}}};
  ASSERT_TRUE(session.listen(small).has_value());
  auto client = unix_connect(small + "/strategy.sock");
  ASSERT_TRUE(client.has_value());
  write_all(*client, hello(tp::v1::ROLE_STRATEGY));
  for (int i = 0; i < 2; ++i) { // accepts, reads
    ASSERT_TRUE(session.run_once(5000).has_value());
  }
  expect_ack(read_envelope(*client), tp::v1::ERROR_CODE_UNSPECIFIED);
  tp::v1::Envelope event;
  event.mutable_order_event()->mutable_order()->set_request_key(std::string(1200, 'k'));
  for (int i = 0; i < 5; ++i) { // the 4 KiB buffer takes 3; the 4th closes
    session.publish(1, FrameClass::execution, event);
  }
  ASSERT_TRUE(session.run_once(0).has_value());
  EXPECT_EQ(closed_, std::vector<ConnId>{1});
  const Frames frames = decode(read_exactly(*client, std::size_t{1} << 20U)); // up to the end
  ASSERT_EQ(frames.size(), 3U);
  tp::v1::Envelope last;
  ASSERT_TRUE(last.ParseFromString(frames.back()));
  EXPECT_EQ(last.seq(), 3U);
}

TEST_F(SessionTest, TooLargeTickIsDroppedButTooLargeEventCloses) {
  const Fd client = open(Listener::strategy, hello(tp::v1::ROLE_STRATEGY));
  expect_ack(read_envelope(client), tp::v1::ERROR_CODE_UNSPECIFIED);
  tp::v1::Envelope big;
  big.mutable_tick()->mutable_instrument()->set_value(std::string(max_frame_payload, 'x'));
  session_.publish(1, FrameClass::tick, big);
  step(0); // queues TicksDropped
  step(0); // writes it
  const tp::v1::Envelope marker = read_envelope(client);
  EXPECT_EQ(marker.ticks_dropped().count(), 1U);
  EXPECT_EQ(marker.seq(), 2U);
  EXPECT_TRUE(closed_.empty());
  big.mutable_order_event()->mutable_order()->set_request_key(std::string(max_frame_payload, 'k'));
  session_.publish(1, FrameClass::execution, big);
  step(0);
  EXPECT_EQ(closed_, std::vector<ConnId>{1});
  EXPECT_TRUE(at_eof(client));
}

// A full socket and a full buffer: TicksDropped waits until it fits, then counts every drop.
TEST_F(SessionTest, TicksDroppedWaitsUntilTheMarkerFits) {
  const std::string big = dir() + "/big"; // a Session whose 1 MiB buffer ticks may fill
  ASSERT_TRUE(std::filesystem::create_directory(big));
  Session session{
      *this,
      clock_,
      {.engine_version = "1.2.3",
       .engine_instance = 7,
       .limits = {.capacity = std::size_t{1} << 20U, .tick_limit = std::size_t{1} << 20U}}};
  ASSERT_TRUE(session.listen(big).has_value());
  auto client = unix_connect(big + "/strategy.sock");
  ASSERT_TRUE(client.has_value());
  write_all(*client, hello(tp::v1::ROLE_STRATEGY));
  for (int i = 0; i < 2; ++i) { // accepts, reads
    ASSERT_TRUE(session.run_once(5000).has_value());
  }
  expect_ack(read_envelope(*client), tp::v1::ERROR_CODE_UNSPECIFIED);
  tp::v1::Envelope event;
  event.mutable_order_event()->mutable_order()->set_request_key(
      std::string(std::size_t{8} << 10U, 'k'));
  for (int i = 0; i < 100; ++i) { // about 800 KiB, more than the socket takes
    session.publish(1, FrameClass::execution, event);
  }
  ASSERT_TRUE(session.run_once(0).has_value()); // fills the socket
  tp::v1::Envelope tick;
  tick.mutable_tick(); // smaller than the marker, so a full buffer has no room for it
  constexpr std::uint64_t ticks = 100'000;
  for (std::uint64_t i = 0; i < ticks; ++i) { // the first fill the buffer, the rest are dropped
    session.publish(1, FrameClass::tick, tick);
  }
  ASSERT_TRUE(session.run_once(0).has_value()); // no room for the marker: kept, no close
  session.publish(1, FrameClass::tick, tick);   // dropped too, so one marker counts them all
  FrameDecoder decoder;
  Frames frames;
  tp::v1::Envelope last;
  for (int i = 0; i < 1000 && !last.has_ticks_dropped(); ++i) {
    ASSERT_TRUE(session.run_once(0).has_value());
    std::string got;
    drain(*client, got);
    ASSERT_TRUE(decoder.feed(got, frames).has_value());
    ASSERT_TRUE(frames.empty() || last.ParseFromString(frames.back()));
  }
  const auto received = std::ranges::count_if(frames, [](const std::string &frame) {
    tp::v1::Envelope envelope;
    return envelope.ParseFromString(frame) && envelope.has_tick();
  });
  EXPECT_EQ(last.ticks_dropped().count(), ticks + 1 - static_cast<std::uint64_t>(received));
  EXPECT_EQ(last.seq(), 100 + ticks + 2);
  ASSERT_TRUE(session.run_once(0).has_value());
  EXPECT_TRUE(idle(*client)); // the only marker
  EXPECT_TRUE(closed_.empty());
}

} // namespace
