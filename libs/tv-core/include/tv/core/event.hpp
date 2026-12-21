// The normalized order book event every feed is converted into.
#pragma once

#include "tv/core/fixed.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace tv {

// Venue the event came from. The value is part of the on-disk encoding.
enum class Exchange : std::uint8_t {
  kKraken = 1,
  kOkx = 2,
  kCoinbase = 3,
};

inline constexpr std::array<Exchange, 3> kAllExchanges = {Exchange::kKraken, Exchange::kOkx,
                                                          Exchange::kCoinbase};

std::string_view to_string(Exchange e) noexcept;
std::optional<Exchange> exchange_from_u8(std::uint8_t v) noexcept;
std::optional<Exchange> exchange_from_name(std::string_view name) noexcept;

// Book side. The value is part of the on-disk encoding.
enum class Side : std::uint8_t {
  kBid = 0,
  kAsk = 1,
};

std::optional<Side> side_from_u8(std::uint8_t v) noexcept;

// Venue-native instrument symbol ("BTC/USD", "BTC-USDT"), stored inline so BookEvent is
// trivially copyable and allocation free.
class Symbol {
 public:
  static constexpr std::size_t kMaxLen = 16;

  Symbol() = default;

  // 1-16 bytes of [A-Za-z0-9-/_]; nullopt otherwise.
  static std::optional<Symbol> make(std::string_view s) noexcept;

  [[nodiscard]] std::string_view view() const noexcept { return {bytes_.data(), len_}; }
  [[nodiscard]] std::size_t size() const noexcept { return len_; }
  // Filesystem- and label-safe form: "BTC/USD" -> "BTC-USD".
  [[nodiscard]] std::string file_safe() const;

  friend bool operator==(const Symbol& a, const Symbol& b) noexcept { return a.view() == b.view(); }
  friend auto operator<=>(const Symbol& a, const Symbol& b) noexcept {
    return a.view() <=> b.view();
  }

 private:
  std::array<char, kMaxLen> bytes_{};
  std::uint8_t len_ = 0;
};

// Integrity information the venue attached to the message an event came from.
struct SeqNone {
  friend bool operator==(const SeqNone&, const SeqNone&) = default;
};
// Kraken: CRC32 of the top 10 levels after applying the whole message.
struct SeqChecksum {
  std::uint32_t crc = 0;
  friend bool operator==(const SeqChecksum&, const SeqChecksum&) = default;
};
// Coinbase: per-connection message counter, must increase by exactly 1.
struct SeqCounter {
  std::uint64_t n = 0;
  friend bool operator==(const SeqCounter&, const SeqCounter&) = default;
};
// OKX: prevSeqId must equal the previous message's seqId.
struct SeqLinked {
  std::int64_t prev = 0;
  std::int64_t cur = 0;
  friend bool operator==(const SeqLinked&, const SeqLinked&) = default;
};
using Seq = std::variant<SeqNone, SeqChecksum, SeqCounter, SeqLinked>;

// Bit flags on a BookEvent.
namespace flags {
// Event is a level of a full snapshot. The first snapshot event of a batch replaces the book.
inline constexpr std::uint8_t kSnapshot = 1U << 0U;
// Last event of one exchange message. Integrity checks apply after it.
inline constexpr std::uint8_t kBatchEnd = 1U << 1U;
// First event of one exchange message.
inline constexpr std::uint8_t kBatchStart = 1U << 2U;
inline constexpr std::uint8_t kAll = 0b111;  // kSnapshot | kBatchEnd | kBatchStart
}  // namespace flags

// One price-level change, normalized across venues.
struct BookEvent {
  Exchange exchange = Exchange::kKraken;
  Symbol symbol;
  std::int64_t exchange_ts_ns = 0;  // venue timestamp, ns since the Unix epoch
  std::int64_t recv_ts_ns = 0;      // local frame receive time, ns since the Unix epoch
  Side side = Side::kBid;
  Price price;
  Size size;  // absolute size now resting at price; zero removes the level
  std::uint8_t flags = 0;
  Seq seq = SeqNone{};

  friend bool operator==(const BookEvent&, const BookEvent&) = default;
};

}  // namespace tv
