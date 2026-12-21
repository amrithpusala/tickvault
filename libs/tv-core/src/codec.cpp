#include "tv/core/codec.hpp"

#include "tv/core/event.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace tv {
namespace {

template <typename T>
void put_le(std::vector<std::uint8_t>& out, T value) {
  using U = std::make_unsigned_t<T>;
  auto u = static_cast<U>(value);
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    out.push_back(static_cast<std::uint8_t>(u & 0xFFU));
    u = static_cast<U>(u >> 8U);
  }
}

class Reader {
 public:
  explicit Reader(std::span<const std::uint8_t> bytes) noexcept : rest_(bytes) {}

  std::expected<std::span<const std::uint8_t>, DecodeError> take(std::size_t n) noexcept {
    if (rest_.size() < n) {
      return std::unexpected(DecodeError::kTruncated);
    }
    const auto head = rest_.first(n);
    rest_ = rest_.subspan(n);
    return head;
  }

  template <typename T>
  std::expected<T, DecodeError> le() noexcept {
    using U = std::make_unsigned_t<T>;
    return take(sizeof(T)).transform([](std::span<const std::uint8_t> b) {
      // Accumulate in u64 so narrow types never promote to signed int.
      std::uint64_t acc = 0;
      for (std::size_t i = sizeof(T); i-- > 0;) {
        acc = (acc << 8U) | std::uint64_t{b[i]};
      }
      return static_cast<T>(static_cast<U>(acc));
    });
  }

  [[nodiscard]] std::size_t remaining() const noexcept { return rest_.size(); }

 private:
  std::span<const std::uint8_t> rest_;
};

}  // namespace

std::string_view to_string(DecodeError e) noexcept {
  switch (e) {
    case DecodeError::kTruncated:
      return "record truncated";
    case DecodeError::kVersion:
      return "unsupported codec version";
    case DecodeError::kExchange:
      return "unknown exchange code";
    case DecodeError::kSide:
      return "unknown side code";
    case DecodeError::kFlags:
      return "unknown flag bits";
    case DecodeError::kSymbol:
      return "invalid symbol bytes";
    case DecodeError::kSeqTag:
      return "unknown seq tag";
    case DecodeError::kTrailing:
      return "trailing bytes after record";
  }
  return "unknown decode error";
}

void encode(const BookEvent& ev, std::vector<std::uint8_t>& out) {
  out.reserve(out.size() + kMaxEncodedLen);
  out.push_back(kCodecVersion);
  out.push_back(static_cast<std::uint8_t>(ev.exchange));
  out.push_back(static_cast<std::uint8_t>(ev.side));
  out.push_back(ev.flags);
  const std::string_view sym = ev.symbol.view();
  out.push_back(static_cast<std::uint8_t>(sym.size()));
  out.insert(out.end(), sym.begin(), sym.end());
  put_le(out, ev.exchange_ts_ns);
  put_le(out, ev.recv_ts_ns);
  put_le(out, ev.price.raw);
  put_le(out, ev.size.raw);
  std::visit(
      [&out](const auto& s) {
        using S = std::decay_t<decltype(s)>;
        if constexpr (std::is_same_v<S, SeqNone>) {
          out.push_back(0);
        } else if constexpr (std::is_same_v<S, SeqChecksum>) {
          out.push_back(1);
          put_le(out, s.crc);
        } else if constexpr (std::is_same_v<S, SeqCounter>) {
          out.push_back(2);
          put_le(out, s.n);
        } else {
          static_assert(std::is_same_v<S, SeqLinked>);
          out.push_back(3);
          put_le(out, s.prev);
          put_le(out, s.cur);
        }
      },
      ev.seq);
}

std::expected<BookEvent, DecodeError> decode(std::span<const std::uint8_t> bytes) noexcept {
  Reader r(bytes);
  BookEvent ev;

  auto version = r.le<std::uint8_t>();
  if (!version) {
    return std::unexpected(version.error());
  }
  if (*version != kCodecVersion) {
    return std::unexpected(DecodeError::kVersion);
  }

  auto ex = r.le<std::uint8_t>();
  if (!ex) {
    return std::unexpected(ex.error());
  }
  const auto exchange = exchange_from_u8(*ex);
  if (!exchange) {
    return std::unexpected(DecodeError::kExchange);
  }
  ev.exchange = *exchange;

  auto sd = r.le<std::uint8_t>();
  if (!sd) {
    return std::unexpected(sd.error());
  }
  const auto side = side_from_u8(*sd);
  if (!side) {
    return std::unexpected(DecodeError::kSide);
  }
  ev.side = *side;

  auto fl = r.le<std::uint8_t>();
  if (!fl) {
    return std::unexpected(fl.error());
  }
  if ((*fl & static_cast<std::uint8_t>(~flags::kAll)) != 0) {
    return std::unexpected(DecodeError::kFlags);
  }
  ev.flags = *fl;

  auto sym_len = r.le<std::uint8_t>();
  if (!sym_len) {
    return std::unexpected(sym_len.error());
  }
  auto sym_bytes = r.take(*sym_len);
  if (!sym_bytes) {
    return std::unexpected(sym_bytes.error());
  }
  const auto symbol = Symbol::make(std::string_view(
      reinterpret_cast<const char*>(sym_bytes->data()),  // NOLINT(*-reinterpret-cast)
      sym_bytes->size()));
  if (!symbol) {
    return std::unexpected(DecodeError::kSymbol);
  }
  ev.symbol = *symbol;

  const std::array<std::int64_t*, 4> fields = {&ev.exchange_ts_ns, &ev.recv_ts_ns, &ev.price.raw,
                                               &ev.size.raw};
  for (std::int64_t* field : fields) {
    auto v = r.le<std::int64_t>();
    if (!v) {
      return std::unexpected(v.error());
    }
    *field = *v;
  }

  auto tag = r.le<std::uint8_t>();
  if (!tag) {
    return std::unexpected(tag.error());
  }
  switch (*tag) {
    case 0:
      ev.seq = SeqNone{};
      break;
    case 1: {
      auto crc = r.le<std::uint32_t>();
      if (!crc) {
        return std::unexpected(crc.error());
      }
      ev.seq = SeqChecksum{*crc};
      break;
    }
    case 2: {
      auto n = r.le<std::uint64_t>();
      if (!n) {
        return std::unexpected(n.error());
      }
      ev.seq = SeqCounter{*n};
      break;
    }
    case 3: {
      auto prev = r.le<std::int64_t>();
      auto cur = prev ? r.le<std::int64_t>() : prev;
      if (!cur) {
        return std::unexpected(cur.error());
      }
      ev.seq = SeqLinked{*prev, *cur};
      break;
    }
    default:
      return std::unexpected(DecodeError::kSeqTag);
  }

  if (r.remaining() != 0) {
    return std::unexpected(DecodeError::kTrailing);
  }
  return ev;
}

}  // namespace tv
