#include "tp/domain/ids.hpp"

#include <algorithm>
#include <optional>
#include <string_view>

namespace tp::domain {

namespace {

bool is_id_char(char c) noexcept {
  const bool alnum = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
  return alnum || std::string_view{"._:-"}.contains(c);
}

} // namespace

bool is_valid_id(std::string_view text) noexcept {
  return !text.empty() && text.size() <= kMaxIdLength && std::ranges::all_of(text, is_id_char);
}

std::optional<RequestKey> RequestKey::parse(std::string_view text) {
  if (!is_valid_id(text)) {
    return std::nullopt;
  }
  return RequestKey(text);
}

} // namespace tp::domain
