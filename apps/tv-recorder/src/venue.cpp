#include "tv/recorder/venue.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <random>
#include <string>

namespace tv {
namespace {

// Symbols are validated to [A-Za-z0-9-/_], so they can be embedded in JSON without escaping.
std::string quoted(const Symbol& s) {
  return "\"" + std::string(s.view()) + "\"";
}

}  // namespace

VenueSpec venue_spec(const FeedConfig& feed) {
  VenueSpec v;
  switch (feed.exchange) {
    case Exchange::kKraken:
      v.host = "ws.kraken.com";
      v.target = "/v2";
      v.subscribe = {
          R"({"method":"subscribe","params":{"channel":"instrument","snapshot":true},"req_id":1})"};
      v.deferred_subscribe = R"({"method":"subscribe","params":{"channel":"book","symbol":[)" +
                             quoted(feed.symbol) + R"(],"depth":)" + std::to_string(feed.depth) +
                             R"(,"snapshot":true},"req_id":2})";
      v.ping_text = R"({"method":"ping"})";
      v.ping_interval = std::chrono::seconds{30};
      v.tracked_depth = feed.depth;
      break;
    case Exchange::kOkx:
      // Port 443: OKX is retiring 8443.
      v.host = "ws.okx.com";
      v.target = "/ws/v5/public";
      v.subscribe = {R"({"id":"1","op":"subscribe","args":[{"channel":"books","instId":)" +
                     quoted(feed.symbol) + "}]}"};
      v.ping_text = "ping";
      v.ping_interval = std::chrono::seconds{20};
      break;
    case Exchange::kCoinbase:
      // One channel per subscribe message; heartbeats keep quiet connections open.
      v.host = "advanced-trade-ws.coinbase.com";
      v.target = "/";
      v.subscribe = {
          R"({"type":"subscribe","channel":"heartbeats","product_ids":[)" + quoted(feed.symbol) +
              "]}",
          R"({"type":"subscribe","channel":"level2","product_ids":[)" + quoted(feed.symbol) + "]}",
      };
      break;
  }
  return v;
}

std::chrono::milliseconds backoff_delay(std::uint32_t attempt, std::chrono::milliseconds base,
                                        std::chrono::milliseconds cap, std::mt19937_64& rng) {
  const std::int64_t cap_ms = std::max<std::int64_t>(cap.count(), 0);
  std::int64_t ceiling = std::max<std::int64_t>(base.count(), 0);
  for (std::uint32_t i = 0; i < attempt && ceiling < cap_ms; ++i) {
    ceiling *= 2;
  }
  ceiling = std::min(ceiling, cap_ms);
  std::uniform_int_distribution<std::int64_t> dist(0, ceiling);
  return std::chrono::milliseconds{dist(rng)};
}

}  // namespace tv
