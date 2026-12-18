#include "test_util.hpp"
#include "tp/ipc/fd.hpp"
#include "tp/ipc/socket.hpp"
#include "tp/testing/temp_dir.hpp"

#include <cstddef>
#include <expected>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace {

using namespace tp::ipc;
using namespace tp::ipc::test;

using Result = std::expected<Fd, std::error_code>;

constexpr mode_t owner_only = 0600;

// The Fd of a result; an invalid Fd, and a test failure, when it holds an error.
[[nodiscard]] Fd take(Result result, std::string_view what) {
  if (!result) {
    ADD_FAILURE() << what << ": " << result.error().message();
    return Fd{};
  }
  return std::move(*result);
}

[[nodiscard]] bool nonblocking_cloexec(const Fd &fd) {
  const int status = ::fcntl(fd.get(), F_GETFL); // NOLINT(cppcoreguidelines-pro-type-vararg)
  const int flags = ::fcntl(fd.get(), F_GETFD);  // NOLINT(cppcoreguidelines-pro-type-vararg)
  return status >= 0 && flags >= 0 && (status & O_NONBLOCK) != 0 && (flags & FD_CLOEXEC) != 0;
}

struct Connection {
  Fd listener;
  Fd client;
  Fd server;
};

// Each test gets its own directory (see TempDirTest).
class UnixSocket : public tp::test::TempDirTest {
protected:
  // A path in the test directory padded with 'a' to exactly size bytes.
  [[nodiscard]] std::string path_of_size(std::size_t size) const {
    std::string path = dir() + "/s";
    path.resize(size, 'a');
    return path;
  }

  // Listens at path, connects and accepts; an fd that could not be opened is left invalid.
  [[nodiscard]] static Connection open_connection(const std::string &path) {
    Connection conn;
    conn.listener = take(unix_listen(path, 4, owner_only), "listen");
    conn.client = take(unix_connect(path), "connect");
    if (conn.client.valid()) { // without a client, a blocking listener would hang in accept
      conn.server = take(unix_accept(conn.listener.get()), "accept");
    }
    return conn;
  }
};

TEST_F(UnixSocket, InvalidPathsAreRefused) {
  for (const std::string_view bad :
       {std::string_view{}, std::string_view{"a\0b", 3}, std::string_view{"\0abc", 4}}) {
    EXPECT_EQ(unix_listen(bad, 1, owner_only).error_or(std::error_code{}),
              std::errc::invalid_argument);
    EXPECT_EQ(unix_connect(bad).error_or(std::error_code{}), std::errc::invalid_argument);
  }
  const std::string too_long = path_of_size(108);
  EXPECT_EQ(unix_listen(too_long, 1, owner_only).error_or(std::error_code{}),
            std::errc::filename_too_long);
  EXPECT_EQ(unix_connect(too_long).error_or(std::error_code{}), std::errc::filename_too_long);
}

TEST_F(UnixSocket, LongestPathWorksAndIsNeverTruncated) {
  const std::string longest = path_of_size(107);
  const Connection conn = open_connection(longest);
  EXPECT_TRUE(conn.server.valid());
  // Truncated to 107 bytes, this path would reach the listener above.
  EXPECT_EQ(unix_connect(longest + "a").error_or(std::error_code{}), std::errc::filename_too_long);
}

TEST_F(UnixSocket, ListenSetsTheModeWhateverTheUmask) {
  for (const mode_t mode : {mode_t{0600}, mode_t{0660}}) {
    const std::string path = dir() + "/mode" + std::to_string(mode) + ".sock";
    const mode_t old_umask = ::umask(0); // the file would otherwise be created 0777
    const Fd listener = take(unix_listen(path, 1, mode), "listen");
    ::umask(old_umask);
    struct stat info{};
    ASSERT_EQ(::stat(path.c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 0777U, mode);
  }
}

TEST_F(UnixSocket, AllFdsAreNonBlockingAndCloseOnExec) {
  const Connection conn = open_connection(dir() + "/flags.sock");
  EXPECT_TRUE(nonblocking_cloexec(conn.client));
  // An accepted fd does not inherit the listener's flags, so accept4 must set them.
  EXPECT_TRUE(nonblocking_cloexec(conn.server));
  ASSERT_TRUE(nonblocking_cloexec(conn.listener)); // else the accept below would block
  EXPECT_EQ(unix_accept(conn.listener.get()).error_or(std::error_code{}),
            std::errc::resource_unavailable_try_again);
}

TEST_F(UnixSocket, ConnectToAFullBacklogIsEagain) {
  const std::string path = dir() + "/full.sock";
  const Fd listener = take(unix_listen(path, 0, owner_only), "listen");
  const Fd first = take(unix_connect(path), "first connect");
  ASSERT_TRUE(nonblocking_cloexec(first)); // else the connect below could block
  EXPECT_EQ(unix_connect(path).error_or(std::error_code{}),
            std::errc::resource_unavailable_try_again);
}

TEST_F(UnixSocket, FrameRoundTrip) {
  const Connection conn = open_connection(dir() + "/frame.sock");
  const std::string bytes = frame("hello");
  ASSERT_EQ(::write(conn.client.get(), bytes.data(), bytes.size()),
            static_cast<ssize_t>(bytes.size()));
  EXPECT_EQ(decode(read_exactly(conn.server, bytes.size())), Frames{"hello"});
}

TEST_F(UnixSocket, ConnectToAMissingPathIsEnoent) {
  EXPECT_EQ(unix_connect(dir() + "/missing.sock").error_or(std::error_code{}),
            std::errc::no_such_file_or_directory);
}

TEST_F(UnixSocket, StaleSocketFileRefusesAndIsNotReplaced) {
  const std::string stale = dir() + "/stale.sock";
  {
    const Fd listener = take(unix_listen(stale, 1, owner_only), "listen");
  }
  EXPECT_EQ(unix_connect(stale).error_or(std::error_code{}), std::errc::connection_refused);
  EXPECT_EQ(unix_listen(stale, 1, owner_only).error_or(std::error_code{}),
            std::errc::address_in_use);
}

} // namespace
