#pragma once

// The engine's socket server (ADR-0005 "Sockets and framing"): one thread, driven one poll() step
// at a time. It moves Envelopes only; the Hello handshake, roles and flow-control rules are the
// session layer's, on top of on_open/on_frame/send/close.

#include "tp/ipc/fd.hpp"
#include "tp/ipc/framing.hpp"
#include "tp/ipc/outbound_queue.hpp"
#include "tp/v1/session.pb.h"

#include <cstdint>
#include <expected>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace tp::ipc {

// The socket a connection arrived on; it fixes the connection's role (ADR-0005).
enum class Listener : std::uint8_t { strategy, control };

// Connection ids start at 1 and are never reused by a Server.
using ConnId = std::uint64_t;

// Called only from run_once, never re-entrantly; must not call run_once or throw (frames already
// decoded would be lost). Every opened connection gets on_open, then any on_frame calls, then
// exactly one on_close, also after Server::close, unless the Server is destroyed first.
class Handler {
public:
  Handler() = default;
  Handler(const Handler &) = delete;
  Handler &operator=(const Handler &) = delete;
  Handler(Handler &&) = delete;
  Handler &operator=(Handler &&) = delete;
  virtual ~Handler() = default;

  virtual void on_open(ConnId conn, Listener listener) = 0;
  virtual void on_frame(ConnId conn, const tp::v1::Envelope &envelope) = 0;
  virtual void on_close(ConnId conn) = 0;
};

class Server {
public:
  // Listens on <runtime_dir>/strategy.sock (mode 0660) and <runtime_dir>/control.sock (0600).
  // A stale socket file fails with EADDRINUSE: removing it is the caller's job, under the
  // engine's lock (phase-2 plan risk R5). The files are left behind when the Server goes away.
  [[nodiscard]] static std::expected<Server, std::error_code>
  listen(std::string_view runtime_dir, Handler &handler, OutboundLimits limits = {});

  // One poll() step, waiting at most timeout_ms (-1: no limit) for any socket to be ready:
  // delivers on_close for earlier close() calls, accepts, reads and delivers whole frames, writes
  // queued frames, then delivers on_close for connections closed in this step. A frame over the
  // cap or a payload that is not an Envelope gets an INVALID_ARGUMENT error frame, then close
  // (ADR-0005); end of stream (even inside a frame: a peer's half-close is a full close) or a read
  // or write error just closes.
  // A failing accept pauses the listeners for one step of at most 100 ms. EINTR returns early with
  // success; any other poll error is returned.
  [[nodiscard]] std::expected<void, std::error_code> run_once(int timeout_ms);

  // Queues envelope for conn; it is written by run_once. A conn that is unknown or already
  // closed is ignored: the frame has nowhere to go. A QueueError is the caller's to act on.
  [[nodiscard]] std::expected<void, QueueError> send(ConnId conn, FrameClass cls,
                                                     const tp::v1::Envelope &envelope);
  // Writes what the socket takes now of conn's queued frames (never waits) and closes it. The
  // handler's on_close follows at the end of the current run_once, or for a call outside run_once
  // at the start of the next one. Unknown conns are ignored. Frames the socket does not take are
  // lost: the client reconnects and takes a Snapshot (ADR-0005).
  void close(ConnId conn);
  // Ticks dropped from conn's queue and not yet taken (see OutboundQueue); 0 for unknown conns.
  [[nodiscard]] std::uint64_t ticks_dropped(ConnId conn) const;
  void take_ticks_dropped(ConnId conn);

  [[nodiscard]] std::size_t connection_count() const noexcept { return conns_.size(); }

private:
  struct Connection {
    Fd fd;
    FrameDecoder decoder;
    OutboundQueue out;
  };

  Server(Fd strategy, Fd control, Handler &handler, OutboundLimits limits);
  void accept_all(Listener listener, int listen_fd);
  void read(ConnId conn);
  void reject(ConnId conn, std::string_view why); // error frame, then close (ADR-0005)
  void deliver_closed();

  Fd strategy_;
  Fd control_;
  Handler *handler_;
  OutboundLimits limits_;
  ConnId next_id_ = 1;
  bool accept_paused_ = false; // the last accept failed: skip the listeners for one step
  std::map<ConnId, Connection> conns_;
  std::vector<ConnId> closed_; // on_close still to be delivered
  std::string read_buf_;       // one recv's bytes, reused
};

} // namespace tp::ipc
