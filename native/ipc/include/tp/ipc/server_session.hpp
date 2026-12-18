#pragma once

// The session rules of ADR-0005 on top of the Server: the Hello handshake, the role fixed by the
// socket, correlation ids echoed in exactly one reply, the in-flight limit, and bus events with a
// per-connection seq and the outbound buffer rules.

#include "tp/adapters/clock.hpp"
#include "tp/ipc/server.hpp"
#include "tp/v1/common.pb.h"
#include "tp/v1/session.pb.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace tp::ipc {

struct SessionConfig {
  std::string engine_version;
  std::uint64_t engine_instance = 0; // random, new at every engine start; listen fails if 0
  std::int64_t hello_timeout_ns = 5'000'000'000; // ADR-0005: Hello within 5 s
  std::size_t max_in_flight = 64;                // ADR-0005: requests in flight, then BUSY
  OutboundLimits limits{};
};

// Called only from Session::run_once, under the same rules as Handler.
class SessionHandler {
public:
  SessionHandler() = default;
  SessionHandler(const SessionHandler &) = delete;
  SessionHandler &operator=(const SessionHandler &) = delete;
  SessionHandler(SessionHandler &&) = delete;
  SessionHandler &operator=(SessionHandler &&) = delete;
  virtual ~SessionHandler() = default;

  // A Hello that passed the protocol checks (compatible version, the socket's role, ids). An
  // Error, with a code other than UNSPECIFIED, refuses it (e.g. NOT_STARTED): HelloAck carries it,
  // then the connection is closed.
  virtual std::optional<tp::v1::Error> on_hello(ConnId conn, const tp::v1::Hello &hello) = 0;
  // A request this connection's role may send, within the in-flight limit; answer it with
  // exactly one Session::reply.
  virtual void on_request(ConnId conn, const tp::v1::Envelope &request) = 0;
  // Exactly once for every connection whose Hello was accepted, unless the Session is destroyed
  // first; later replies are dropped.
  virtual void on_closed(ConnId conn) = 0;
};

class Session final : public Handler {
public:
  Session(SessionHandler &app, tp::adapters::Clock &clock, SessionConfig config)
      : app_(&app), clock_(&clock), config_(std::move(config)) {}

  // Starts the Server (see Server::listen); call once. invalid_argument if engine_instance is 0.
  [[nodiscard]] std::expected<void, std::error_code> listen(std::string_view runtime_dir);
  // One Server::run_once step, waiting no longer than the next Hello deadline; connections
  // without a Hello by their deadline then get an error frame and are closed.
  [[nodiscard]] std::expected<void, std::error_code> run_once(int timeout_ms);

  // Answers the request correlation_id of conn; ignored unless that request awaits its reply, so
  // each request gets exactly one.
  void reply(ConnId conn, tp::v1::Envelope envelope, std::uint64_t correlation_id);
  // Sends a bus event to conn once its Hello is accepted, with correlation 0 and conn's next seq.
  // A tick the outbound buffer cannot take, or above max_frame_payload, is dropped, and a
  // TicksDropped event follows the gap once it fits (queued by a later run_once, so later ticks
  // that fit may come first); any other event that does not fit closes conn, which reconnects and
  // takes a Snapshot.
  void publish(ConnId conn, FrameClass cls, tp::v1::Envelope event);
  // publish to every strategy connection.
  void broadcast(FrameClass cls, const tp::v1::Envelope &event);

private:
  struct Peer {
    Listener listener;
    std::int64_t hello_deadline_ns;
    bool ready = false;                // Hello accepted
    std::set<std::uint64_t> in_flight; // correlation ids awaiting their reply
    std::uint64_t seq = 0;             // of the last bus event sent
    std::uint64_t ticks_too_large = 0; // dropped, above max_frame_payload; added to TicksDropped
  };

  void on_open(ConnId conn, Listener listener) override;
  void on_frame(ConnId conn, const tp::v1::Envelope &envelope) override;
  void on_close(ConnId conn) override;
  void hello(ConnId conn, Peer &peer, const tp::v1::Envelope &envelope);
  void refuse(ConnId conn, const tp::v1::Envelope &last);
  void send(ConnId conn, FrameClass cls, const tp::v1::Envelope &envelope);

  SessionHandler *app_;
  tp::adapters::Clock *clock_;
  SessionConfig config_;
  std::unique_ptr<Server> server_;
  std::map<ConnId, Peer> peers_;
};

} // namespace tp::ipc
