// Per-venue connection details and subscription messages (verified in docs/feeds.md).
#pragma once

#include "tv/core/event.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

namespace tv {

struct FeedConfig {
  Exchange exchange = Exchange::kKraken;
  Symbol symbol;
  // Kraken subscription depth (10, 25, 100, 500, 1000). Ignored by other venues.
  std::size_t depth = 100;
};

struct VenueSpec {
  std::string host;
  std::string port = "443";
  std::string target;
  // Sent right after the websocket handshake.
  std::vector<std::string> subscribe;
  // Kraken: book subscription, sent once the instrument precision has arrived.
  std::optional<std::string> deferred_subscribe;
  // Application-level ping, if the venue wants one.
  std::optional<std::string> ping_text;
  std::chrono::seconds ping_interval{20};
  // Depth the venue maintains for us (BookTracker truncation). 0 = unlimited.
  std::size_t tracked_depth = 0;
};

VenueSpec venue_spec(const FeedConfig& feed);

// Exponential backoff with full jitter: uniform in [0, min(cap, base * 2^attempt)].
std::chrono::milliseconds backoff_delay(std::uint32_t attempt, std::chrono::milliseconds base,
                                        std::chrono::milliseconds cap, std::mt19937_64& rng);

}  // namespace tv
