#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace tp::adapters::fake {

// Replaces the file at path with contents atomically: writes path + ".tmp" in the same directory,
// fsyncs it, renames it over path and fsyncs the directory. A crash leaves the old file or the new
// one, never a mix; a .tmp left by a crash is overwritten by the next write. Error: what failed.
[[nodiscard]] std::expected<void, std::string> write_file_atomically(const std::string &path,
                                                                     std::string_view contents);

// The file's contents, or none if it does not exist.
[[nodiscard]] std::expected<std::optional<std::string>, std::string>
read_file(const std::string &path);

} // namespace tp::adapters::fake
