#include "tp/ipc/socket.hpp"

#include "tp/ipc/fd.hpp"

#include <algorithm>
#include <cerrno>
#include <expected>
#include <iterator>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <system_error>
#include <unistd.h>

namespace tp::ipc {

namespace {

static_assert(max_socket_path == sizeof(sockaddr_un{}.sun_path) - 1);

constexpr socklen_t addr_len = sizeof(sockaddr_un);

std::error_code last_error() noexcept { return {errno, std::system_category()}; }

std::expected<sockaddr_un, std::error_code> make_address(std::string_view path) noexcept {
  if (path.empty() || path.find('\0') != std::string_view::npos) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  }
  if (path.size() > max_socket_path) {
    return std::unexpected(std::make_error_code(std::errc::filename_too_long));
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::ranges::copy(path, std::begin(addr.sun_path));
  return addr;
}

// Opens a socket for path and runs op(fd, addr), which returns an error code (empty on success).
template <typename Op>
std::expected<Fd, std::error_code> open_socket(std::string_view path, const Op &op) {
  const auto addr = make_address(path);
  if (!addr) {
    return std::unexpected(addr.error());
  }
  Fd fd{::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
  if (!fd.valid()) {
    return std::unexpected(last_error());
  }
  if (const std::error_code error = op(fd.get(), *addr)) {
    return std::unexpected(error);
  }
  return fd;
}

const sockaddr *as_sockaddr(const sockaddr_un &addr) noexcept {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the sockets API takes sockaddr
  return reinterpret_cast<const sockaddr *>(&addr);
}

} // namespace

std::expected<Fd, std::error_code> unix_listen(std::string_view path, int backlog, mode_t mode) {
  return open_socket(path, [backlog, mode](int fd, const sockaddr_un &addr) {
    if (::bind(fd, as_sockaddr(addr), addr_len) != 0) {
      return last_error();
    }
    const char *file = std::data(addr.sun_path);
    if (::chmod(file, mode) == 0 && ::listen(fd, backlog) == 0) {
      return std::error_code{};
    }
    const std::error_code error = last_error();
    ::unlink(file); // only the file this call just bound
    return error;
  });
}

std::expected<Fd, std::error_code> unix_connect(std::string_view path) {
  return open_socket(path, [](int fd, const sockaddr_un &addr) {
    return ::connect(fd, as_sockaddr(addr), addr_len) == 0 ? std::error_code{} : last_error();
  });
}

std::expected<Fd, std::error_code> unix_accept(int listen_fd) {
  Fd fd{::accept4(listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC)};
  if (!fd.valid()) {
    return std::unexpected(last_error());
  }
  return fd;
}

} // namespace tp::ipc
