#pragma once

#include <compare>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace tp::domain {

// Longest request key, strategy id, deployment id or instrument id.
inline constexpr std::size_t kMaxIdLength = 64;

// Grammar [A-Za-z0-9._:-]{1,64}, shared by request keys (ADR-0005) and strategy and deployment
// ids (ADR-0007). ASCII only; checks characters and length, not reserved names.
[[nodiscard]] bool is_valid_id(std::string_view text) noexcept;

// A request key that matches is_valid_id. Keys are compared byte for byte.
class RequestKey {
public:
  [[nodiscard]] static std::optional<RequestKey> parse(std::string_view text);

  [[nodiscard]] std::string_view value() const noexcept { return value_; }

  friend auto operator<=>(const RequestKey &, const RequestKey &) = default;

private:
  explicit RequestKey(std::string_view text) : value_(text) {}

  std::string value_;
};

} // namespace tp::domain
