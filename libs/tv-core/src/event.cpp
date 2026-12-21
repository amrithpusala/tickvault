#include "tv/core/event.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace tv {

std::string_view to_string(Exchange e) noexcept {
  switch (e) {
    case Exchange::kKraken:
      return "kraken";
    case Exchange::kOkx:
      return "okx";
    case Exchange::kCoinbase:
      return "coinbase";
  }
  return "unknown";
}

std::optional<Exchange> exchange_from_u8(std::uint8_t v) noexcept {
  switch (v) {
    case 1:
      return Exchange::kKraken;
    case 2:
      return Exchange::kOkx;
    case 3:
      return Exchange::kCoinbase;
    default:
      return std::nullopt;
  }
}

std::optional<Exchange> exchange_from_name(std::string_view name) noexcept {
  const auto lower_eq = [](std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) {
      const auto lower = [](char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
      };
      return lower(x) == lower(y);
    });
  };
  for (const Exchange e : kAllExchanges) {
    if (lower_eq(to_string(e), name)) {
      return e;
    }
  }
  return std::nullopt;
}

std::optional<Side> side_from_u8(std::uint8_t v) noexcept {
  switch (v) {
    case 0:
      return Side::kBid;
    case 1:
      return Side::kAsk;
    default:
      return std::nullopt;
  }
}

std::optional<Symbol> Symbol::make(std::string_view s) noexcept {
  if (s.empty() || s.size() > kMaxLen) {
    return std::nullopt;
  }
  const auto valid = [](char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
           c == '/' || c == '_';
  };
  if (!std::ranges::all_of(s, valid)) {
    return std::nullopt;
  }
  Symbol sym;
  std::ranges::copy(s, sym.bytes_.begin());
  sym.len_ = static_cast<std::uint8_t>(s.size());
  return sym;
}

std::string Symbol::file_safe() const {
  std::string out(view());
  std::ranges::replace(out, '/', '-');
  return out;
}

}  // namespace tv
