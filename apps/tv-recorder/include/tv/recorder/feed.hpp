// Venue-neutral view of a parsed websocket frame, and the parser interface each venue implements.
#pragma once

#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace tv {

struct Level {
  Side side = Side::kBid;
  Price price;
  Size size;  // absolute; zero deletes
};

// One book snapshot or incremental update for one symbol.
struct BookMessage {
  // Explicit {} keeps GCC's -Wmissing-field-initializers quiet for designated initializers.
  Symbol symbol{};  // NOLINT(readability-redundant-member-init)
  bool snapshot = false;
  std::int64_t exchange_ts_ns = 0;
  Seq seq = SeqNone{};
  std::vector<Level> levels{};  // NOLINT(readability-redundant-member-init)
};

// Kraken `instrument` channel: display precision needed for the book checksum.
struct InstrumentInfo {
  Symbol symbol;
  int price_decimals = 0;
  int qty_decimals = 0;
};

struct SubscribeAck {
  std::string channel;
};

// The venue reported an error (bad subscription, rate limit, ...).
struct VenueError {
  std::string message;
};

struct Heartbeat {};

using FeedItem = std::variant<BookMessage, InstrumentInfo, SubscribeAck, VenueError, Heartbeat>;

struct ParsedFrame {
  // Connection-level counter carried by every frame (Coinbase sequence_num).
  std::optional<std::uint64_t> conn_seq;
  std::vector<FeedItem> items;
};

struct ParseError {
  std::string message;
};

class FeedParser {
 public:
  FeedParser() = default;
  FeedParser(const FeedParser&) = delete;
  FeedParser& operator=(const FeedParser&) = delete;
  FeedParser(FeedParser&&) = delete;
  FeedParser& operator=(FeedParser&&) = delete;
  virtual ~FeedParser() = default;

  // Parse one text frame. Unknown message types parse to no items (venues add new ones).
  virtual std::expected<ParsedFrame, ParseError> parse(std::string_view frame) = 0;
};

std::unique_ptr<FeedParser> make_parser(Exchange exchange);

}  // namespace tv
