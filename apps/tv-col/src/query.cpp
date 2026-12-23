#include "query.hpp"

#include "load.hpp"
#include "tv/book/order_book.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/format/file.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace tv::col {

namespace fs = std::filesystem;

// 128-bit intermediates for exact fixed-point products. __extension__ keeps -Wpedantic quiet.
__extension__ using i128 = __int128;

std::expected<void, std::string> replay_at(
    const fs::path& file, std::span<const std::int64_t> times,
    const std::function<void(std::size_t, const OrderBook&)>& visit) {
  auto r = fmt::Reader::open(file);
  if (!r) {
    return std::unexpected(r.error().message());
  }
  OrderBook book;
  std::size_t next = 0;
  std::int64_t key = std::numeric_limits<std::int64_t>::min();
  std::vector<BookEvent> events;
  for (std::size_t g = 0; g < r->groups().size() && next < times.size(); ++g) {
    events.clear();
    if (auto e = r->read_events(g, events); !e) {
      return std::unexpected("group " + std::to_string(g) + ": " + e.error().message());
    }
    for (const BookEvent& ev : events) {
      key = std::max(key, ev.recv_ts_ns);
      // Every probe before this event's key sees the book as it is now.
      while (next < times.size() && times[next] < key) {
        visit(next, book);
        ++next;
      }
      if (next == times.size()) {
        break;
      }
      if ((ev.flags & flags::kSnapshot) != 0 && (ev.flags & flags::kBatchStart) != 0) {
        book.clear();
      }
      book.apply(ev.side, ev.price, ev.size);
    }
  }
  for (; next < times.size(); ++next) {
    visit(next, book);
  }
  return {};
}

std::string format_half(std::int64_t a, std::int64_t b) {
  const auto sum = static_cast<i128>(a) + b;
  const auto half = static_cast<std::int64_t>(sum / 2);
  std::string s = format_fixed(half);
  if (sum % 2 == 0) {
    return s;
  }
  // The exact value has a 5 in the ninth decimal place. Inputs here are prices (positive).
  if (!s.contains('.')) {
    s += '.';
  }
  const std::size_t decimals = s.size() - s.find('.') - 1;
  s.append(static_cast<std::size_t>(kScaleDecimals) - decimals, '0');
  s += '5';
  return s;
}

std::string format_ratio(std::int64_t sum, std::int64_t n) {
  constexpr int kExtra = 4;  // 8 + 4 = 12 decimals
  const auto scaled = static_cast<i128>(sum) * 10'000 / n;
  const bool negative = scaled < 0;
  const auto mag = negative ? -scaled : scaled;
  constexpr i128 kDiv = static_cast<i128>(kScale) * 10'000;
  const auto whole = static_cast<std::uint64_t>(mag / kDiv);
  auto frac = static_cast<std::uint64_t>(mag % kDiv);
  std::string digits(static_cast<std::size_t>(kScaleDecimals + kExtra), '0');
  for (char& c : std::views::reverse(digits)) {
    c = static_cast<char>('0' + (frac % 10));
    frac /= 10;
  }
  return std::string(negative ? "-" : "") + std::to_string(whole) + "." + digits;
}

namespace {

std::string quote(std::string_view s) {
  return "\"" + std::string(s) + "\"";
}

std::string level_list(const auto& side, std::size_t depth) {
  std::string out = "[";
  std::size_t i = 0;
  for (const auto& [price, size] : side) {
    if (i == depth) {
      break;
    }
    out += (i == 0 ? "[" : ", [") + quote(price.to_string()) + ", " + quote(size.to_string()) + "]";
    ++i;
  }
  return out + "]";
}

std::int64_t need_i64(const QueryArgs& q, const std::string& k) {
  const auto it = q.opts.find(k);
  if (it == q.opts.end()) {
    throw std::invalid_argument(k + " is required");
  }
  return std::stoll(it->second);
}

std::optional<std::int64_t> opt_i64(const QueryArgs& q, const std::string& k) {
  const auto it = q.opts.find(k);
  return it == q.opts.end() ? std::nullopt : std::optional(std::stoll(it->second));
}

std::string feed_header(const fmt::Reader& r) {
  return "\"exchange\": " + quote(to_string(r.exchange())) +
         ", \"symbol\": " + quote(r.symbol().view());
}

struct Top {
  std::optional<OrderBook::Level> bid;
  std::optional<OrderBook::Level> ask;
};

std::string top_fields(const Top& t) {
  if (!t.bid || !t.ask) {
    return "\"best_bid\": " + (t.bid ? quote(t.bid->first.to_string()) : "null") +
           ", \"best_ask\": " + (t.ask ? quote(t.ask->first.to_string()) : "null") +
           R"(, "mid": null, "spread": null)";
  }
  return "\"best_bid\": " + quote(t.bid->first.to_string()) +
         ", \"best_ask\": " + quote(t.ask->first.to_string()) +
         ", \"mid\": " + quote(format_half(t.bid->first.raw, t.ask->first.raw)) +
         ", \"spread\": " + quote(format_fixed(t.ask->first.raw - t.bid->first.raw));
}

std::expected<fmt::Reader, std::string> open_reader(const QueryArgs& q) {
  if (q.pos.size() != 1) {
    return std::unexpected("usage: tv-col query " + q.what + " FILE.tvc ...");
  }
  auto r = fmt::Reader::open(q.pos[0]);
  if (!r) {
    return std::unexpected(q.pos[0] + ": " + r.error().message());
  }
  return std::move(*r);
}

std::expected<std::string, std::string> query_book(const QueryArgs& q, bool top_only) {
  auto r = open_reader(q);
  if (!r) {
    return std::unexpected(r.error());
  }
  const std::int64_t at = need_i64(q, "--at");
  const auto depth = static_cast<std::size_t>(opt_i64(q, "--depth").value_or(10));
  std::string body;
  const std::array<std::int64_t, 1> t = {at};
  auto e = replay_at(q.pos[0], t, [&](std::size_t, const OrderBook& b) {
    body = top_fields({b.best_bid(), b.best_ask()});
    if (!top_only) {
      body += ", \"bid_levels\": " + std::to_string(b.bids().size()) +
              ", \"ask_levels\": " + std::to_string(b.asks().size()) +
              ", \"bids\": " + level_list(b.bids(), depth == 0 ? b.bids().size() : depth) +
              ", \"asks\": " + level_list(b.asks(), depth == 0 ? b.asks().size() : depth);
    }
  });
  if (!e) {
    return std::unexpected(e.error());
  }
  return "{" + feed_header(*r) + ", \"at\": " + std::to_string(at) + ", " + body + "}";
}

std::expected<std::string, std::string> query_spread(const QueryArgs& q) {
  auto r = open_reader(q);
  if (!r) {
    return std::unexpected(r.error());
  }
  const std::int64_t from = need_i64(q, "--from");
  const std::int64_t to = need_i64(q, "--to");
  const std::int64_t step = need_i64(q, "--step");
  if (step <= 0 || to < from || (to - from) / step > 1'000'000) {
    return std::unexpected("usage: need --step > 0, --to >= --from and at most 1e6 samples");
  }
  std::vector<std::int64_t> times;
  for (std::int64_t t = from; t <= to; t += step) {
    times.push_back(t);
  }
  std::string samples = "[";
  std::int64_t n = 0;
  std::int64_t sum = 0;
  std::int64_t lo = std::numeric_limits<std::int64_t>::max();
  std::int64_t hi = std::numeric_limits<std::int64_t>::min();
  std::int64_t lo_at = 0;
  std::int64_t hi_at = 0;
  auto e = replay_at(q.pos[0], times, [&](std::size_t i, const OrderBook& b) {
    const auto bid = b.best_bid();
    const auto ask = b.best_ask();
    samples += (i == 0 ? "{" : ", {") + std::string("\"t\": ") + std::to_string(times[i]) + ", " +
               top_fields({bid, ask}) + "}";
    if (bid && ask) {
      const std::int64_t s = ask->first.raw - bid->first.raw;
      ++n;
      sum += s;
      if (s < lo) {
        lo = s;
        lo_at = times[i];
      }
      if (s > hi) {
        hi = s;
        hi_at = times[i];
      }
    }
  });
  if (!e) {
    return std::unexpected(e.error());
  }
  std::string stats = "\"n\": " + std::to_string(n);
  if (n > 0) {
    stats += ", \"mean_spread\": " + quote(format_ratio(sum, n)) +
             ", \"min_spread\": " + quote(format_fixed(lo)) +
             ", \"min_spread_at\": " + std::to_string(lo_at) +
             ", \"max_spread\": " + quote(format_fixed(hi)) +
             ", \"max_spread_at\": " + std::to_string(hi_at);
  }
  return "{" + feed_header(*r) + ", \"from\": " + std::to_string(from) +
         ", \"to\": " + std::to_string(to) + ", \"step\": " + std::to_string(step) + ", " + stats +
         ", \"samples\": " + samples + "]}";
}

// Sizes on one side: the best `levels` levels, or (with bps) the levels priced within `bps`
// basis points of the mid, inclusive.
template <typename Map>
std::pair<std::int64_t, std::size_t> side_volume(const Map& side, Side s,
                                                 std::optional<std::int64_t> levels,
                                                 std::optional<std::int64_t> bps, i128 mid_x2) {
  std::int64_t vol = 0;
  std::size_t count = 0;
  for (const auto& [price, size] : side) {
    if (levels && std::cmp_equal(count, *levels)) {
      break;
    }
    if (bps) {
      // price within mid * (1 -/+ bps/1e4), in integers: 2e4 * price vs mid_x2 * (1e4 -/+ bps).
      const i128 lhs = static_cast<i128>(price.raw) * 20'000;
      const i128 bound = mid_x2 * (s == Side::kBid ? 10'000 - *bps : 10'000 + *bps);
      if (s == Side::kBid ? lhs < bound : lhs > bound) {
        break;  // sides iterate best first, so every later level is further away
      }
    }
    vol += size.raw;
    ++count;
  }
  return {vol, count};
}

std::expected<std::string, std::string> query_volume(const QueryArgs& q) {
  auto r = open_reader(q);
  if (!r) {
    return std::unexpected(r.error());
  }
  const std::int64_t at = need_i64(q, "--at");
  const auto levels = opt_i64(q, "--levels");
  const auto bps = opt_i64(q, "--bps");
  if (levels.has_value() == bps.has_value() || (levels && *levels <= 0) ||
      (bps && (*bps < 0 || *bps >= 10'000))) {
    return std::unexpected("usage: give exactly one of --levels N (> 0) or --bps B (0-9999)");
  }
  std::string body;
  const std::array<std::int64_t, 1> t = {at};
  auto e = replay_at(q.pos[0], t, [&](std::size_t, const OrderBook& b) {
    const auto bid = b.best_bid();
    const auto ask = b.best_ask();
    if (bps && (!bid || !ask)) {
      body = R"("error": "one side of the book is empty")";
      return;
    }
    const i128 mid_x2 = bid && ask ? static_cast<i128>(bid->first.raw) + ask->first.raw : 0;
    const auto [bv, bn] = side_volume(b.bids(), Side::kBid, levels, bps, mid_x2);
    const auto [av, an] = side_volume(b.asks(), Side::kAsk, levels, bps, mid_x2);
    body = top_fields({bid, ask}) + ", \"bid_volume\": " + quote(format_fixed(bv)) +
           ", \"ask_volume\": " + quote(format_fixed(av)) +
           ", \"total_volume\": " + quote(format_fixed(bv + av)) +
           ", \"bid_levels_counted\": " + std::to_string(bn) +
           ", \"ask_levels_counted\": " + std::to_string(an);
  });
  if (!e) {
    return std::unexpected(e.error());
  }
  return "{" + feed_header(*r) + ", \"at\": " + std::to_string(at) +
         (levels ? ", \"levels\": " + std::to_string(*levels) : "") +
         (bps ? ", \"bps\": " + std::to_string(*bps) : "") + ", " + body + "}";
}

std::expected<std::string, std::string> query_feeds(const QueryArgs& q) {
  const std::vector<fs::path> inputs(q.pos.begin(), q.pos.end());
  std::string out = "{\"feeds\": [";
  bool first = true;
  for (const auto& p : expand_inputs(inputs)) {
    if (input_kind(p) != InputKind::kColumnar) {
      continue;
    }
    auto r = fmt::Reader::open(p);
    if (!r) {
      return std::unexpected(p.string() + ": " + r.error().message());
    }
    std::int64_t lo = std::numeric_limits<std::int64_t>::max();
    std::int64_t hi = std::numeric_limits<std::int64_t>::min();
    for (const auto& g : r->groups()) {
      lo = std::min(lo, g.min_ts);
      hi = std::max(hi, g.max_ts);
    }
    out += std::string(first ? "{" : ", {") + feed_header(*r) + ", \"file\": " + quote(p.string()) +
           ", \"events\": " + std::to_string(r->event_count()) +
           ", \"first_ts\": " + (r->event_count() > 0 ? std::to_string(lo) : "null") +
           ", \"last_ts\": " + (r->event_count() > 0 ? std::to_string(hi) : "null") + "}";
    first = false;
  }
  return out + "]}";
}

}  // namespace

std::expected<std::string, std::string> run_query(const QueryArgs& q) {
  try {
    if (q.what == "book") {
      return query_book(q, false);
    }
    if (q.what == "mid") {
      return query_book(q, true);
    }
    if (q.what == "spread") {
      return query_spread(q);
    }
    if (q.what == "volume") {
      return query_volume(q);
    }
    if (q.what == "feeds") {
      return query_feeds(q);
    }
  } catch (const std::invalid_argument& e) {
    return std::unexpected(std::string("usage: ") + e.what());
  } catch (const std::out_of_range& e) {
    return std::unexpected(std::string("usage: number out of range: ") + e.what());
  }
  return std::unexpected("usage: tv-col query {book|mid|spread|volume|feeds} ...");
}

}  // namespace tv::col
