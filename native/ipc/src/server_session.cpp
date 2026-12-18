#include "tp/ipc/server_session.hpp"

#include "tp/adapters/clock.hpp"
#include "tp/domain/ids.hpp"
#include "tp/domain/protocol_compat.hpp"
#include "tp/ipc/outbound_queue.hpp"
#include "tp/ipc/server.hpp"
#include "tp/v1/common.pb.h"
#include "tp/v1/session.pb.h"

#include <algorithm>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace tp::ipc {

namespace {

using tp::v1::Envelope;

constexpr std::int64_t ns_per_ms = 1'000'000;

// Requests by role (ADR-0005: the socket fixes the role). Anything else (no body, a second Hello,
// a body only the engine sends) is no request at all.
[[nodiscard]] bool may_send(Listener listener, Envelope::BodyCase body) {
  switch (body) {
  case Envelope::kSubmitOrder:
  case Envelope::kModifyOrder:
  case Envelope::kCancelOrder:
  case Envelope::kGetOrder:
  case Envelope::kSubscribe:
  case Envelope::kSnapshotRequest:
    return listener == Listener::strategy;
  case Envelope::kEngineStatusRequest:
  case Envelope::kStartAlgo:
  case Envelope::kStopAlgo:
  case Envelope::kSquareOff:
  case Envelope::kFakeInject:
    return listener == Listener::control;
  default:
    return false;
  }
}

[[nodiscard]] tp::v1::Error error_of(tp::v1::ErrorCode code, std::string_view why) {
  tp::v1::Error error;
  error.set_code(code);
  error.set_message(std::string{why});
  return error;
}

[[nodiscard]] Envelope error_frame(std::uint64_t correlation_id, std::string_view why,
                                   tp::v1::ErrorCode code = tp::v1::ERROR_CODE_INVALID_ARGUMENT) {
  Envelope envelope;
  envelope.set_correlation_id(correlation_id);
  *envelope.mutable_error() = error_of(code, why);
  return envelope;
}

// The protocol checks of a Hello (session.proto, ADR-0005, ADR-0007), in that order.
[[nodiscard]] std::optional<tp::v1::Error> check_hello(Listener listener,
                                                       const tp::v1::Hello &hello) {
  const auto &version = hello.protocol_version();
  if (!tp::domain::check_compat(tp::domain::kProtocolVersion,
                                {.major = version.major(), .minor = version.minor()})
           .compatible) {
    return error_of(tp::v1::ERROR_CODE_PROTOCOL_INCOMPATIBLE, "protocol major differs or is 0");
  }
  const bool strategy = listener == Listener::strategy;
  if (hello.role() != (strategy ? tp::v1::ROLE_STRATEGY : tp::v1::ROLE_OPERATOR)) {
    return error_of(tp::v1::ERROR_CODE_INVALID_ARGUMENT, "role does not match the socket");
  }
  const bool ids_ok = strategy ? tp::domain::is_valid_id(hello.strategy_id()) &&
                                     tp::domain::is_valid_id(hello.deployment_id()) &&
                                     hello.strategy_id() != "operator"
                               : !hello.has_strategy_id() && !hello.has_deployment_id();
  if (!ids_ok) {
    return error_of(tp::v1::ERROR_CODE_INVALID_ARGUMENT, "bad strategy_id or deployment_id");
  }
  return std::nullopt;
}

} // namespace

std::expected<void, std::error_code> Session::listen(std::string_view runtime_dir) {
  if (config_.engine_instance == 0) { // 0 would read as "no engine instance" in HelloAck
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  auto server = Server::listen(runtime_dir, *this, config_.limits);
  if (!server) {
    return std::unexpected(server.error());
  }
  server_ = std::make_unique<Server>(std::move(*server));
  return {};
}

std::expected<void, std::error_code> Session::run_once(int timeout_ms) {
  std::int64_t now = clock_->now_ns();
  for (const auto &[conn, peer] : peers_) { // wake up for the next Hello deadline
    const std::int64_t left = peer.hello_deadline_ns - now;
    const std::int64_t wait = std::min<std::int64_t>(left <= 0 ? 0 : (left / ns_per_ms) + 1,
                                                     std::numeric_limits<int>::max());
    if (!peer.ready && (timeout_ms < 0 || wait < timeout_ms)) {
      timeout_ms = static_cast<int>(wait);
    }
  }
  auto stepped = server_->run_once(timeout_ms);
  now = clock_->now_ns();
  std::vector<ConnId> late;
  for (const auto &[conn, peer] : peers_) {
    if (!peer.ready && tp::adapters::is_due(peer.hello_deadline_ns, now)) {
      late.push_back(conn);
    }
  }
  for (const ConnId conn : late) {
    refuse(conn, error_frame(0, "no Hello within the Hello timeout"));
  }
  for (auto &[conn, peer] : peers_) { // ADR-0005: TicksDropped as soon as it fits
    const std::uint64_t dropped = server_->ticks_dropped(conn) + peer.ticks_too_large;
    if (dropped == 0) {
      continue;
    }
    Envelope marker;
    marker.set_seq(peer.seq + 1);
    marker.mutable_ticks_dropped()->set_count(dropped);
    if (server_->send(conn, FrameClass::execution, marker)) { // else retried at the next step
      peer.seq = marker.seq();
      server_->take_ticks_dropped(conn);
      peer.ticks_too_large = 0;
    }
  }
  return stepped;
}

void Session::reply(ConnId conn, tp::v1::Envelope envelope, std::uint64_t correlation_id) {
  const auto it = peers_.find(conn);
  if (it == peers_.end() || it->second.in_flight.erase(correlation_id) == 0) {
    return;
  }
  envelope.set_correlation_id(correlation_id);
  envelope.clear_seq(); // only bus events carry seq
  send(conn, FrameClass::execution, envelope);
}

void Session::publish(ConnId conn, FrameClass cls, tp::v1::Envelope event) {
  const auto it = peers_.find(conn);
  if (it == peers_.end() || !it->second.ready) {
    return;
  }
  event.clear_correlation_id();
  event.set_seq(++it->second.seq);
  if (cls == FrameClass::execution) {
    send(conn, cls, event);
  } else if (!server_->send(conn, cls, event)) { // too_large: dropped and counted, never closes
    ++it->second.ticks_too_large;
  }
}

void Session::broadcast(FrameClass cls, const tp::v1::Envelope &event) {
  for (const auto &[conn, peer] : peers_) {
    if (peer.listener == Listener::strategy) { // publish never erases from peers_ (on_close does)
      publish(conn, cls, event);
    }
  }
}

void Session::on_open(ConnId conn, Listener listener) {
  peers_.emplace(conn, Peer{.listener = listener,
                            .hello_deadline_ns = tp::adapters::deadline_after(
                                clock_->now_ns(), config_.hello_timeout_ns),
                            .ready = false,
                            .in_flight = {},
                            .seq = 0,
                            .ticks_too_large = 0});
}

void Session::on_frame(ConnId conn, const tp::v1::Envelope &envelope) {
  const auto it = peers_.find(conn);
  if (it == peers_.end()) { // refused earlier in this step
    return;
  }
  Peer &peer = it->second;
  const std::uint64_t correlation_id = envelope.correlation_id();
  // Correlation 0 (ADR-0005: for bus events) and an id in flight (a reply could not be told
  // apart; none before Hello) are protocol violations: an error frame, then close; the peer stays
  // until on_close, so an accepted one still gets on_closed.
  if (correlation_id == 0 || peer.in_flight.contains(correlation_id)) {
    send(conn, FrameClass::execution,
         error_frame(correlation_id, correlation_id == 0
                                         ? "correlation id 0 is for bus events"
                                         : "correlation id already awaits a reply"));
    server_->close(conn);
  } else if (!peer.ready && envelope.has_hello()) {
    hello(conn, peer, envelope);
  } else if (!peer.ready) {
    refuse(conn, error_frame(correlation_id, "the first frame must be Hello"));
  } else if (!may_send(peer.listener, envelope.body_case())) {
    send(conn, FrameClass::execution,
         error_frame(correlation_id, "not a request this socket may send"));
  } else if (peer.in_flight.size() >= config_.max_in_flight) { // BUSY before acceptance
    send(conn, FrameClass::execution,
         error_frame(correlation_id, "too many requests in flight", tp::v1::ERROR_CODE_BUSY));
  } else {
    peer.in_flight.insert(correlation_id);
    app_->on_request(conn, envelope);
  }
}

void Session::on_close(ConnId conn) {
  const auto peer = peers_.extract(conn); // empty if refused: the handler never saw it
  if (peer && peer.mapped().ready) {
    app_->on_closed(conn);
  }
}

void Session::hello(ConnId conn, Peer &peer, const tp::v1::Envelope &envelope) {
  Envelope reply;
  reply.set_correlation_id(envelope.correlation_id());
  auto &ack = *reply.mutable_hello_ack();
  ack.set_engine_version(config_.engine_version);
  ack.mutable_protocol_version()->set_major(tp::domain::kProtocolVersion.major);
  ack.mutable_protocol_version()->set_minor(tp::domain::kProtocolVersion.minor);
  auto error = check_hello(peer.listener, envelope.hello());
  if (!error) {
    error = app_->on_hello(conn, envelope.hello());
  }
  if (error) {
    *ack.mutable_error() = *std::move(error);
    refuse(conn, reply);
    return;
  }
  ack.set_engine_instance(config_.engine_instance);
  peer.ready = true; // first, so a close in send reaches on_closed
  send(conn, FrameClass::execution, reply);
}

// For a connection without an accepted Hello: last, then close (ADR-0005).
void Session::refuse(ConnId conn, const tp::v1::Envelope &last) {
  send(conn, FrameClass::execution, last);
  server_->close(conn);
  peers_.erase(conn);
}

// ADR-0005: execution frames are never dropped, so one the buffer cannot take closes conn.
void Session::send(ConnId conn, FrameClass cls, const tp::v1::Envelope &envelope) {
  if (!server_->send(conn, cls, envelope)) {
    server_->close(conn);
  }
}

} // namespace tp::ipc
