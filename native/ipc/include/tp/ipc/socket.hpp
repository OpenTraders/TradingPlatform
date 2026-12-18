#pragma once

#include "tp/ipc/fd.hpp"

#include <cstddef>
#include <expected>
#include <string_view>
#include <sys/types.h>
#include <system_error>

namespace tp::ipc {

// Linux sun_path holds at most 107 bytes plus the terminator (ADR-0005).
inline constexpr std::size_t max_socket_path = 107;

// Non-blocking, close-on-exec SOCK_STREAM Unix sockets. A path that is empty or contains NUL is
// refused with std::errc::invalid_argument, and one longer than max_socket_path with
// std::errc::filename_too_long; it is never truncated.
//
// unix_listen binds, sets the file to mode (ADR-0005: control.sock 0600, strategy.sock 0660) and
// only then listens, so nobody can connect before the mode is set. If chmod or listen fails, it
// removes the file it just bound. It never removes a stale socket file (bind then fails with
// EADDRINUSE): the phase-2 plan's risk R5 allows that only while the engine's flock is held,
// which is the session layer's job.
[[nodiscard]] std::expected<Fd, std::error_code> unix_listen(std::string_view path, int backlog,
                                                             mode_t mode);
// AF_UNIX connect never returns EINPROGRESS, so there is no writability poll: it completes, or
// fails with EAGAIN when the listener's backlog is full, or ENOENT/ECONNREFUSED when nobody
// listens.
[[nodiscard]] std::expected<Fd, std::error_code> unix_connect(std::string_view path);
// The accepted connection is non-blocking and close-on-exec; EAGAIN when none is pending.
[[nodiscard]] std::expected<Fd, std::error_code> unix_accept(int listen_fd);

} // namespace tp::ipc
