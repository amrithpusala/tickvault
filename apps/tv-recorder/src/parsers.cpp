// Venue frame parsers (simdjson on-demand, error codes only; see docs/feeds.md for formats).

#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/recorder/feed.hpp"
#include "tv/recorder/time.hpp"

#include <simdjson.h>

#include <cstdint>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace tv {
namespace {

namespace od = simdjson::ondemand;

std::unexpected<ParseError> fail(std::string what) {
  return std::unexpected(ParseError{.message = std::move(what)});
}

std::unexpected<ParseError> fail(std::string_view what, simdjson::error_code ec) {
  return fail(std::string(what) + ": " + simdjson::error_message(ec));
}

std::string_view trim_json_ws(std::string_view s) noexcept {
  const auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
  while (!s.empty() && ws(s.back())) {
    s.remove_suffix(1);
  }
  while (!s.empty() && ws(s.front())) {
    s.remove_prefix(1);
  }
  return s;
}

std::expected<std::int64_t, ParseError> fixed_from(std::string_view text, std::string_view what) {
  const auto v = parse_fixed(trim_json_ws(text));
  if (!v) {
    return fail(std::string(what) + " '" + std::string(text) +
                "': " + std::string(to_string(v.error())));
  }
  if (*v < 0) {
    return fail(std::string(what) + " is negative: " + std::string(text));
  }
  return *v;
}

std::expected<Symbol, ParseError> symbol_from(std::string_view s) {
  auto sym = Symbol::make(s);
  if (!sym) {
    return fail("invalid symbol '" + std::string(s) + "'");
  }
  return *sym;
}

// Owns the parser and a padded copy of each frame (simdjson reads past the end).
class Json {
 public:
  simdjson::simdjson_result<od::document> iterate(std::string_view frame) {
    buf_.resize(frame.size() + simdjson::SIMDJSON_PADDING);
    std::memcpy(buf_.data(), frame.data(), frame.size());
    return parser_.iterate(buf_.data(), frame.size(), buf_.size());
  }

 private:
  std::string buf_;
  od::parser parser_;
};

// Optional string field; nullopt if missing or not a string.
std::optional<std::string_view> opt_string(od::object& o, std::string_view key) {
  std::string_view v;
  if (o[key].get_string().get(v) != simdjson::SUCCESS) {
    return std::nullopt;
  }
  return v;
}

// ----------------------------------------------------------------------------------------------
// Kraken WebSocket v2
// ----------------------------------------------------------------------------------------------

class KrakenParser final : public FeedParser {
 public:
  std::expected<ParsedFrame, ParseError> parse(std::string_view frame) override {
    od::document doc;
    if (const auto ec = json_.iterate(frame).get(doc); ec != simdjson::SUCCESS) {
      return fail("kraken: invalid JSON", ec);
    }
    od::object root;
    if (const auto ec = doc.get_object().get(root); ec != simdjson::SUCCESS) {
      return fail("kraken: frame is not an object", ec);
    }
    ParsedFrame out;

    if (const auto method = opt_string(root, "method")) {
      if (*method == "pong") {
        out.items.emplace_back(Heartbeat{});
        return out;
      }
      bool success = false;
      if (root["success"].get_bool().get(success) != simdjson::SUCCESS || !success) {
        const auto err = opt_string(root, "error");
        out.items.emplace_back(VenueError{.message = std::string(err.value_or("request failed"))});
        return out;
      }
      std::string channel;
      od::object result;
      if (root["result"].get_object().get(result) == simdjson::SUCCESS) {
        channel = std::string(opt_string(result, "channel").value_or(""));
      }
      out.items.emplace_back(SubscribeAck{.channel = std::move(channel)});
      return out;
    }

    const auto channel = opt_string(root, "channel");
    if (!channel) {
      return out;
    }
    if (*channel == "heartbeat") {
      out.items.emplace_back(Heartbeat{});
    } else if (*channel == "instrument") {
      if (auto r = parse_instrument(root, out); !r) {
        return std::unexpected(r.error());
      }
    } else if (*channel == "book") {
      if (auto r = parse_book(root, out); !r) {
        return std::unexpected(r.error());
      }
    }
    return out;
  }

 private:
  static std::expected<void, ParseError> parse_instrument(od::object& root, ParsedFrame& out) {
    od::object data;
    if (root["data"].get_object().get(data) != simdjson::SUCCESS) {
      return {};
    }
    od::array pairs;
    if (data["pairs"].get_array().get(pairs) != simdjson::SUCCESS) {
      return {};
    }
    for (auto item : pairs) {
      od::object p;
      if (const auto ec = item.get_object().get(p); ec != simdjson::SUCCESS) {
        return fail("kraken instrument: pair is not an object", ec);
      }
      std::string_view sym;
      std::int64_t qty_prec = 0;
      std::int64_t price_prec = 0;
      if (p["symbol"].get_string().get(sym) != simdjson::SUCCESS ||
          p["qty_precision"].get_int64().get(qty_prec) != simdjson::SUCCESS ||
          p["ws_display_price_precision"].get_int64().get(price_prec) != simdjson::SUCCESS) {
        continue;  // not every pair carries every field; we only need ours
      }
      const auto symbol = Symbol::make(sym);
      if (!symbol) {
        continue;
      }
      out.items.emplace_back(InstrumentInfo{.symbol = *symbol,
                                            .price_decimals = static_cast<int>(price_prec),
                                            .qty_decimals = static_cast<int>(qty_prec)});
    }
    return {};
  }

  static std::expected<void, ParseError> parse_levels(od::object& o, std::string_view key,
                                                      Side side, BookMessage& msg) {
    od::array levels;
    if (const auto ec = o[key].get_array().get(levels); ec != simdjson::SUCCESS) {
      return fail("kraken book: missing " + std::string(key), ec);
    }
    for (auto item : levels) {
      od::object lv;
      od::value price;
      od::value qty;
      if (item.get_object().get(lv) != simdjson::SUCCESS ||
          lv["price"].get(price) != simdjson::SUCCESS) {
        return fail("kraken book: bad level");
      }
      // Keep the exact number text: binary floats would lose digits.
      const std::string_view price_text = price.raw_json_token();
      if (lv["qty"].get(qty) != simdjson::SUCCESS) {
        return fail("kraken book: bad level qty");
      }
      const std::string_view qty_text = qty.raw_json_token();
      auto p = fixed_from(price_text, "kraken price");
      if (!p) {
        return std::unexpected(p.error());
      }
      auto q = fixed_from(qty_text, "kraken qty");
      if (!q) {
        return std::unexpected(q.error());
      }
      msg.levels.push_back(Level{.side = side, .price = Price{*p}, .size = Size{*q}});
    }
    return {};
  }

  static std::expected<void, ParseError> parse_book(od::object& root, ParsedFrame& out) {
    std::string_view type;
    if (const auto ec = root["type"].get_string().get(type); ec != simdjson::SUCCESS) {
      return fail("kraken book: missing type", ec);
    }
    od::array data;
    if (const auto ec = root["data"].get_array().get(data); ec != simdjson::SUCCESS) {
      return fail("kraken book: missing data", ec);
    }
    for (auto item : data) {
      od::object o;
      if (const auto ec = item.get_object().get(o); ec != simdjson::SUCCESS) {
        return fail("kraken book: data entry is not an object", ec);
      }
      BookMessage msg;
      msg.snapshot = type == "snapshot";
      std::string_view sym;
      if (const auto ec = o["symbol"].get_string().get(sym); ec != simdjson::SUCCESS) {
        return fail("kraken book: missing symbol", ec);
      }
      auto symbol = symbol_from(sym);
      if (!symbol) {
        return std::unexpected(symbol.error());
      }
      msg.symbol = *symbol;
      if (auto r = parse_levels(o, "bids", Side::kBid, msg); !r) {
        return r;
      }
      if (auto r = parse_levels(o, "asks", Side::kAsk, msg); !r) {
        return r;
      }
      std::uint64_t checksum = 0;
      if (const auto ec = o["checksum"].get_uint64().get(checksum); ec != simdjson::SUCCESS) {
        return fail("kraken book: missing checksum", ec);
      }
      msg.seq = SeqChecksum{static_cast<std::uint32_t>(checksum)};
      std::string_view ts;
      if (const auto ec = o["timestamp"].get_string().get(ts); ec != simdjson::SUCCESS) {
        return fail("kraken book: missing timestamp", ec);
      }
      const auto ns = parse_rfc3339_ns(ts);
      if (!ns) {
        return fail("kraken book: " + std::string(ns.error()));
      }
      msg.exchange_ts_ns = *ns;
      out.items.emplace_back(std::move(msg));
    }
    return {};
  }

  Json json_;
};

// ----------------------------------------------------------------------------------------------
// OKX API v5
// ----------------------------------------------------------------------------------------------

class OkxParser final : public FeedParser {
 public:
  std::expected<ParsedFrame, ParseError> parse(std::string_view frame) override {
    ParsedFrame out;
    if (trim_json_ws(frame) == "pong") {
      out.items.emplace_back(Heartbeat{});
      return out;
    }
    od::document doc;
    if (const auto ec = json_.iterate(frame).get(doc); ec != simdjson::SUCCESS) {
      return fail("okx: invalid JSON", ec);
    }
    od::object root;
    if (const auto ec = doc.get_object().get(root); ec != simdjson::SUCCESS) {
      return fail("okx: frame is not an object", ec);
    }

    if (const auto event = opt_string(root, "event")) {
      if (*event == "error") {
        const auto msg = opt_string(root, "msg");
        out.items.emplace_back(VenueError{.message = std::string(msg.value_or("okx error"))});
      } else if (*event == "subscribe") {
        out.items.emplace_back(SubscribeAck{.channel = "books"});
      }
      return out;  // notices and connection-count events carry nothing we need
    }

    od::object arg;
    if (root["arg"].get_object().get(arg) != simdjson::SUCCESS) {
      return out;
    }
    std::string_view channel;
    std::string_view inst_id;
    if (arg["channel"].get_string().get(channel) != simdjson::SUCCESS ||
        arg["instId"].get_string().get(inst_id) != simdjson::SUCCESS || channel != "books") {
      return out;
    }
    auto symbol = symbol_from(inst_id);
    if (!symbol) {
      return std::unexpected(symbol.error());
    }
    std::string_view action;
    if (const auto ec = root["action"].get_string().get(action); ec != simdjson::SUCCESS) {
      return fail("okx books: missing action", ec);
    }
    od::array data;
    if (const auto ec = root["data"].get_array().get(data); ec != simdjson::SUCCESS) {
      return fail("okx books: missing data", ec);
    }
    for (auto item : data) {
      od::object o;
      if (const auto ec = item.get_object().get(o); ec != simdjson::SUCCESS) {
        return fail("okx books: data entry is not an object", ec);
      }
      BookMessage msg;
      msg.symbol = *symbol;
      msg.snapshot = action == "snapshot";
      if (auto r = parse_levels(o, "asks", Side::kAsk, msg); !r) {
        return std::unexpected(r.error());
      }
      if (auto r = parse_levels(o, "bids", Side::kBid, msg); !r) {
        return std::unexpected(r.error());
      }
      std::string_view ts;
      if (const auto ec = o["ts"].get_string().get(ts); ec != simdjson::SUCCESS) {
        return fail("okx books: missing ts", ec);
      }
      std::int64_t ts_ms = 0;
      for (const char c : ts) {
        if (c < '0' || c > '9') {
          return fail("okx books: bad ts");
        }
        ts_ms = (ts_ms * 10) + (c - '0');
      }
      msg.exchange_ts_ns = ts_ms * 1'000'000;
      std::int64_t seq = 0;
      std::int64_t prev = 0;
      if (o["seqId"].get_int64().get(seq) != simdjson::SUCCESS ||
          o["prevSeqId"].get_int64().get(prev) != simdjson::SUCCESS) {
        return fail("okx books: missing seqId/prevSeqId");
      }
      msg.seq = SeqLinked{.prev = prev, .cur = seq};
      out.items.emplace_back(std::move(msg));
    }
    return out;
  }

 private:
  // Levels are [price, size, "0" (deprecated), order_count], all strings.
  static std::expected<void, ParseError> parse_levels(od::object& o, std::string_view key,
                                                      Side side, BookMessage& msg) {
    od::array levels;
    if (const auto ec = o[key].get_array().get(levels); ec != simdjson::SUCCESS) {
      return fail("okx books: missing " + std::string(key), ec);
    }
    for (auto item : levels) {
      od::array lv;
      if (item.get_array().get(lv) != simdjson::SUCCESS) {
        return fail("okx books: level is not an array");
      }
      std::string_view price;
      std::string_view size;
      auto it = lv.begin();
      if (it.error() != simdjson::SUCCESS || (*it).get_string().get(price) != simdjson::SUCCESS) {
        return fail("okx books: bad level price");
      }
      ++it;
      if ((*it).get_string().get(size) != simdjson::SUCCESS) {
        return fail("okx books: bad level size");
      }
      auto p = fixed_from(price, "okx price");
      if (!p) {
        return std::unexpected(p.error());
      }
      auto s = fixed_from(size, "okx size");
      if (!s) {
        return std::unexpected(s.error());
      }
      msg.levels.push_back(Level{.side = side, .price = Price{*p}, .size = Size{*s}});
    }
    return {};
  }

  Json json_;
};

// ----------------------------------------------------------------------------------------------
// Coinbase Advanced Trade
// ----------------------------------------------------------------------------------------------

class CoinbaseParser final : public FeedParser {
 public:
  std::expected<ParsedFrame, ParseError> parse(std::string_view frame) override {
    od::document doc;
    if (const auto ec = json_.iterate(frame).get(doc); ec != simdjson::SUCCESS) {
      return fail("coinbase: invalid JSON", ec);
    }
    od::object root;
    if (const auto ec = doc.get_object().get(root); ec != simdjson::SUCCESS) {
      return fail("coinbase: frame is not an object", ec);
    }
    ParsedFrame out;

    if (const auto type = opt_string(root, "type"); type && *type == "error") {
      const auto msg = opt_string(root, "message");
      out.items.emplace_back(VenueError{.message = std::string(msg.value_or("coinbase error"))});
      return out;
    }

    const auto channel = opt_string(root, "channel");
    std::uint64_t seq = 0;
    if (root["sequence_num"].get_uint64().get(seq) == simdjson::SUCCESS) {
      out.conn_seq = seq;
    }
    if (!channel) {
      return out;
    }
    if (*channel == "heartbeats") {
      out.items.emplace_back(Heartbeat{});
    } else if (*channel == "subscriptions") {
      out.items.emplace_back(SubscribeAck{.channel = "subscriptions"});
    } else if (*channel == "l2_data") {
      std::int64_t envelope_ts = 0;
      if (const auto ts = opt_string(root, "timestamp")) {
        envelope_ts = parse_rfc3339_ns(*ts).value_or(0);
      }
      if (auto r = parse_l2(root, envelope_ts, out); !r) {
        return std::unexpected(r.error());
      }
    }
    return out;
  }

 private:
  static std::expected<void, ParseError> parse_l2(od::object& root, std::int64_t envelope_ts,
                                                  ParsedFrame& out) {
    od::array events;
    if (const auto ec = root["events"].get_array().get(events); ec != simdjson::SUCCESS) {
      return fail("coinbase l2: missing events", ec);
    }
    for (auto item : events) {
      od::object ev;
      if (const auto ec = item.get_object().get(ev); ec != simdjson::SUCCESS) {
        return fail("coinbase l2: event is not an object", ec);
      }
      BookMessage msg;
      std::string_view type;
      std::string_view product;
      if (ev["type"].get_string().get(type) != simdjson::SUCCESS ||
          ev["product_id"].get_string().get(product) != simdjson::SUCCESS) {
        return fail("coinbase l2: event missing type or product_id");
      }
      msg.snapshot = type == "snapshot";
      auto symbol = symbol_from(product);
      if (!symbol) {
        return std::unexpected(symbol.error());
      }
      msg.symbol = *symbol;
      msg.exchange_ts_ns = envelope_ts;
      bool have_event_time = false;

      od::array updates;
      if (const auto ec = ev["updates"].get_array().get(updates); ec != simdjson::SUCCESS) {
        return fail("coinbase l2: missing updates", ec);
      }
      for (auto u_item : updates) {
        od::object u;
        std::string_view side;
        std::string_view event_time;
        std::string_view price;
        std::string_view qty;
        if (u_item.get_object().get(u) != simdjson::SUCCESS ||
            u["side"].get_string().get(side) != simdjson::SUCCESS ||
            u["event_time"].get_string().get(event_time) != simdjson::SUCCESS ||
            u["price_level"].get_string().get(price) != simdjson::SUCCESS ||
            u["new_quantity"].get_string().get(qty) != simdjson::SUCCESS) {
          return fail("coinbase l2: malformed update");
        }
        if (!have_event_time) {
          // All updates of one event share the matching-engine time; prefer it to the envelope.
          if (const auto t = parse_rfc3339_ns(event_time); t && *t > 0) {
            msg.exchange_ts_ns = *t;
          }
          have_event_time = true;
        }
        auto p = fixed_from(price, "coinbase price");
        if (!p) {
          return std::unexpected(p.error());
        }
        auto q = fixed_from(qty, "coinbase qty");
        if (!q) {
          return std::unexpected(q.error());
        }
        if (side != "bid" && side != "offer") {
          return fail("coinbase l2: unknown side '" + std::string(side) + "'");
        }
        msg.levels.push_back(Level{
            .side = side == "bid" ? Side::kBid : Side::kAsk, .price = Price{*p}, .size = Size{*q}});
      }
      out.items.emplace_back(std::move(msg));
    }
    return {};
  }

  Json json_;
};

}  // namespace

std::unique_ptr<FeedParser> make_parser(Exchange exchange) {
  switch (exchange) {
    case Exchange::kKraken:
      return std::make_unique<KrakenParser>();
    case Exchange::kOkx:
      return std::make_unique<OkxParser>();
    case Exchange::kCoinbase:
      return std::make_unique<CoinbaseParser>();
  }
  return nullptr;
}

}  // namespace tv
