#pragma once

#include <cstdlib>
#include <filesystem>
#include <gtest/gtest.h>
#include <string>
#include <system_error>

namespace tp::test {

// A fresh directory per test, removed with its contents afterwards. It is made under /tmp rather
// than TMPDIR, which can be too long to leave room for a 107-byte socket path. A fixture that
// overrides SetUp calls TempDirTest::SetUp first and stops if it failed.
class TempDirTest : public ::testing::Test {
protected:
  void SetUp() override {
    // NOLINTNEXTLINE(misc-include-cleaner): glibc declares mkdtemp in <stdlib.h>, via <cstdlib>
    ASSERT_NE(::mkdtemp(dir_.data()), nullptr);
  }
  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove_all(dir_, ignored);
  }

  [[nodiscard]] const std::string &dir() const { return dir_; }

private:
  std::string dir_ = "/tmp/tp_test_XXXXXX";
};

} // namespace tp::test
