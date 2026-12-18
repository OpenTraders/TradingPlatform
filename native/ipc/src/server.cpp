#include "tp/ipc/server.hpp"

#include "tp/ipc/fd.hpp"
#include "tp/ipc/framing.hpp"
#include "tp/ipc/outbound_queue.hpp"
#include "tp/ipc/socket.hpp"
#include "tp/v1/common.pb.h"
#include "tp/v1/session.pb.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <sys/poll.h>
#include <sys/socket.h>
#include <system_error>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace tp::ipc {

namespace {

constexpr int listen_backlog = 64;
constexpr std::size_t read_chunk = std::size_t{64} << 10U;
constexpr int accept_retry_ms = 100;

} // namespace

Server::Server(Fd strategy, Fd control, Handler &handler, OutboundLimits limits)
    : strategy_(std::move(strategy)), control_(std::move(control)), handler_(&handler),
      limits_(limits), read_buf_(read_chunk, '\0') {}

std::expected<Server, std::error_code> Server::listen(std::string_view runtime_dir,
                                                      Handler &handler, OutboundLimits limits) {
  const std::string strategy_path = std::string{runtime_dir} + "/strategy.sock";
  auto strategy = unix_listen(strategy_path, listen_backlog, 0660);
  if (!strategy) {
    return std::unexpected(strategy.error());
  }
  auto control = unix_listen(std::string{runtime_dir} + "/control.sock", listen_backlog, 0600);
  if (!control) {
    ::unlink(strategy_path.c_str()); // the file just bound, as unix_listen does on failure
    return std::unexpected(control.error());
  }
  return Server{std::move(*strategy), std::move(*control), handler, limits};
}

std::expected<void, std::error_code> Server::run_once(int timeout_ms) {
  deliver_closed(); // for close() calls made outside run_once
  // A paused accept skips the listeners for this one step, which waits at most accept_retry_ms:
  // a lasting accept failure then costs one failed accept per step, never a spin or a hang.
  const bool paused = std::exchange(accept_paused_, false);
  if (paused && (timeout_ms < 0 || timeout_ms > accept_retry_ms)) {
    timeout_ms = accept_retry_ms;
  }
  const auto accept_events = static_cast<short>(paused ? 0 : POLLIN);
  std::vector<pollfd> fds{{.fd = strategy_.get(), .events = accept_events, .revents = 0},
                          {.fd = control_.get(), .events = accept_events, .revents = 0}};
  std::vector<ConnId> ids; // ids[i] is the connection of fds[i + 2]
  for (const auto &[id, conn] : conns_) {
    const auto events = static_cast<short>(conn.out.empty() ? POLLIN : POLLIN | POLLOUT);
    fds.push_back({.fd = conn.fd.get(), .events = events, .revents = 0});
    ids.push_back(id);
  }
  const int ready = ::poll(fds.data(), fds.size(), timeout_ms);
  if (ready < 0 && errno != EINTR) {
    return std::unexpected(std::error_code{errno, std::system_category()});
  }
  for (std::size_t i = 0; ready > 0 && i < ids.size(); ++i) {
    if ((fds[i + 2].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
      read(ids[i]);
    }
  }
  if (ready > 0 && (fds[0].revents & POLLIN) != 0) {
    accept_all(Listener::strategy, strategy_.get());
  }
  if (ready > 0 && (fds[1].revents & POLLIN) != 0) {
    accept_all(Listener::control, control_.get());
  }
  // Replies queued by the handler in this step go out now, without waiting for another poll.
  std::vector<ConnId> broken;
  for (auto &[id, conn] : conns_) {
    if (!conn.out.empty() && !conn.out.flush(conn.fd.get())) {
      broken.push_back(id);
    }
  }
  for (const ConnId id : broken) {
    close(id);
  }
  deliver_closed();
  return {};
}

void Server::deliver_closed() {
  while (!closed_.empty()) { // on_close may close other connections
    for (const ConnId id : std::exchange(closed_, {})) {
      handler_->on_close(id);
    }
  }
}

std::expected<void, QueueError> Server::send(ConnId conn, FrameClass cls,
                                             const tp::v1::Envelope &envelope) {
  const auto it = conns_.find(conn);
  if (it == conns_.end()) {
    return {};
  }
  return it->second.out.push(cls, envelope.SerializeAsString());
}

void Server::close(ConnId conn) {
  const auto it = conns_.find(conn);
  if (it == conns_.end()) {
    return;
  }
  // Best effort: the connection goes anyway.
  std::ignore = it->second.out.flush(it->second.fd.get());
  closed_.push_back(conn); // may throw, so before the erase
  conns_.erase(it);
}

std::uint64_t Server::ticks_dropped(ConnId conn) const {
  const auto it = conns_.find(conn);
  return it == conns_.end() ? 0 : it->second.out.ticks_dropped();
}

void Server::take_ticks_dropped(ConnId conn) {
  if (const auto it = conns_.find(conn); it != conns_.end()) {
    std::ignore = it->second.out.take_ticks_dropped();
  }
}

void Server::accept_all(Listener listener, int listen_fd) {
  while (true) {
    auto fd = unix_accept(listen_fd);
    if (!fd) {
      const int error = fd.error().value();
      if (error == ECONNABORTED || error == EINTR) {
        continue;
      }
      // Any other failure (out of fds or memory, ...) leaves the listener readable: pause it
      // rather than spin. EAGAIN: nothing left to accept.
      if (error != EAGAIN) {
        accept_paused_ = true;
      }
      return;
    }
    const ConnId id = next_id_++;
    conns_.emplace(id,
                   Connection{.fd = std::move(*fd), .decoder = {}, .out = OutboundQueue{limits_}});
    handler_->on_open(id, listener);
  }
}

// One recv per step keeps one busy peer from starving the others.
void Server::read(ConnId conn) {
  const auto it = conns_.find(conn);
  if (it == conns_.end()) { // closed earlier in this step
    return;
  }
  const ssize_t got = ::recv(it->second.fd.get(), read_buf_.data(), read_buf_.size(), MSG_DONTWAIT);
  if (got < 0 && (errno == EINTR || errno == EAGAIN)) {
    return;
  }
  if (got <= 0) { // end of stream (even inside a frame; no half-close) or a broken connection
    close(conn);
    return;
  }
  std::vector<std::string> frames;
  const auto fed = it->second.decoder.feed(
      std::string_view{read_buf_}.substr(0, static_cast<std::size_t>(got)), frames);
  tp::v1::Envelope envelope;
  for (const std::string &payload : frames) {
    if (!conns_.contains(conn)) { // stop if it was closed meanwhile
      return;
    }
    if (!envelope.ParseFromString(payload)) {
      reject(conn, "unparsable envelope");
      return;
    }
    handler_->on_frame(conn, envelope);
  }
  if (!fed) {
    reject(conn, "frame " + std::string{to_string(fed.error())});
  }
}

void Server::reject(ConnId conn, std::string_view why) {
  tp::v1::Envelope envelope;
  auto &error = *envelope.mutable_error();
  error.set_code(tp::v1::ERROR_CODE_INVALID_ARGUMENT);
  error.set_message(std::string{why});
  // A full queue loses it: the connection is closing anyway.
  std::ignore = send(conn, FrameClass::execution, envelope);
  close(conn);
}

} // namespace tp::ipc
