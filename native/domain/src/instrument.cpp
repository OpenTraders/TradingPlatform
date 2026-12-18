#include "tp/domain/instrument.hpp"

#include "tp/domain/ids.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string_view>

namespace tp::domain {

namespace {

bool is_upper(char c) noexcept { return c >= 'A' && c <= 'Z'; }

bool is_symbol_char(char c) noexcept {
  return is_upper(c) || (c >= '0' && c <= '9') || std::string_view{"&._-"}.contains(c);
}

} // namespace

std::optional<InstrumentId> InstrumentId::parse(std::string_view text) {
  if (text.size() > kMaxIdLength) {
    return std::nullopt;
  }
  const std::size_t colon = text.find(':');
  if (colon == std::string_view::npos) {
    return std::nullopt;
  }
  const std::string_view exchange = text.substr(0, colon);
  const std::string_view symbol = text.substr(colon + 1);
  if (exchange.empty() || symbol.empty() || !std::ranges::all_of(exchange, is_upper) ||
      !std::ranges::all_of(symbol, is_symbol_char)) {
    return std::nullopt;
  }
  return InstrumentId(text);
}

} // namespace tp::domain
