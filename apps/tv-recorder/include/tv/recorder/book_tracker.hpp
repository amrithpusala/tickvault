// Live book for one (exchange, symbol): applies parsed messages, enforces the venue's integrity
// rules and emits the normalized BookEvents.
#pragma once

#include "tv/book/order_book.hpp"
#include "tv/book/sequence.hpp"
#include "tv/core/event.hpp"
#include "tv/recorder/feed.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace tv {

struct TrackerConfig {
  Exchange exchange = Exchange::kKraken;
  Symbol symbol;
  // Levels per side the venue maintains (Kraken subscription depth). 0 = no truncation.
  std::size_t depth = 0;
};

struct IntegrityError {
  enum class Kind : std::uint8_t {
    kChecksumMismatch,
    kSequenceGap,
    kNoSnapshot,     // update arrived before any snapshot
    kNoPrecision,    // Kraken checksum without instrument precision
    kChecksumError,  // book values don't fit the display precision
    kWrongSymbol,
  };
  Kind kind = Kind::kSequenceGap;
  std::string detail;
};

struct ApplyResult {
  bool checksum_verified = false;
};

class BookTracker {
 public:
  explicit BookTracker(TrackerConfig config);

  // Kraken display precision from the instrument channel.
  void set_precision(int price_decimals, int qty_decimals);
  [[nodiscard]] bool has_precision() const noexcept { return precision_.has_value(); }

  // Forget the book and sequence state (before a resync).
  void reset();

  // Apply one message and append its events to `out` (events are emitted even when the
  // integrity check then fails: they are what the venue sent). On error the book is no longer
  // trustworthy; the caller must reset and resubscribe.
  std::expected<ApplyResult, IntegrityError> apply(const BookMessage& msg, std::int64_t recv_ts_ns,
                                                   std::vector<BookEvent>& out);

  [[nodiscard]] const OrderBook& book() const noexcept { return book_; }
  [[nodiscard]] const TrackerConfig& config() const noexcept { return config_; }

 private:
  struct Precision {
    int price = 0;
    int qty = 0;
  };

  TrackerConfig config_;
  OrderBook book_;
  LinkedSeq linked_;
  bool have_snapshot_ = false;
  std::optional<Precision> precision_;
};

std::string to_string(const IntegrityError& e);

}  // namespace tv
