#include "tv/recorder/venue.hpp"

#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <random>

namespace tv {
namespace {

using std::chrono::milliseconds;

TEST(VenueSpec, Kraken) {
  const auto v = venue_spec(FeedConfig{
      .exchange = Exchange::kKraken, .symbol = Symbol::make("BTC/USD").value(), .depth = 100});
  EXPECT_EQ(v.host, "ws.kraken.com");
  EXPECT_EQ(v.target, "/v2");
  ASSERT_EQ(v.subscribe.size(), 1U);
  EXPECT_NE(v.subscribe[0].find(R"("channel":"instrument")"), std::string::npos);
  ASSERT_TRUE(v.deferred_subscribe.has_value());
  EXPECT_EQ(
      *v.deferred_subscribe,
      R"({"method":"subscribe","params":{"channel":"book","symbol":["BTC/USD"],"depth":100,"snapshot":true},"req_id":2})");
  EXPECT_EQ(v.tracked_depth, 100U);
}

TEST(VenueSpec, Okx) {
  const auto v = venue_spec(
      FeedConfig{.exchange = Exchange::kOkx, .symbol = Symbol::make("ETH-USDT").value()});
  EXPECT_EQ(v.host, "ws.okx.com");
  EXPECT_EQ(v.port, "443");
  EXPECT_EQ(v.target, "/ws/v5/public");
  ASSERT_EQ(v.subscribe.size(), 1U);
  EXPECT_EQ(v.subscribe[0],
            R"({"id":"1","op":"subscribe","args":[{"channel":"books","instId":"ETH-USDT"}]})");
  EXPECT_EQ(v.ping_text, "ping");
  EXPECT_EQ(v.tracked_depth, 0U);
}

TEST(VenueSpec, Coinbase) {
  const auto v = venue_spec(
      FeedConfig{.exchange = Exchange::kCoinbase, .symbol = Symbol::make("BTC-USD").value()});
  EXPECT_EQ(v.host, "advanced-trade-ws.coinbase.com");
  ASSERT_EQ(v.subscribe.size(), 2U);
  EXPECT_EQ(v.subscribe[0],
            R"({"type":"subscribe","channel":"heartbeats","product_ids":["BTC-USD"]})");
  EXPECT_EQ(v.subscribe[1], R"({"type":"subscribe","channel":"level2","product_ids":["BTC-USD"]})");
  EXPECT_FALSE(v.ping_text.has_value());
}

TEST(Backoff, GrowsThenCaps) {
  // Deterministic seed on purpose: the test must be reproducible.
  // NOLINTNEXTLINE(*-random-generator-seed,cert-msc32-c,cert-msc51-cpp)
  std::mt19937_64 rng(42);
  for (std::uint32_t attempt = 0; attempt < 40; ++attempt) {
    const auto d = backoff_delay(attempt, milliseconds{500}, milliseconds{30'000}, rng);
    EXPECT_GE(d.count(), 0);
    const std::uint64_t ceiling = std::uint64_t{500} << std::min(attempt, 20U);
    EXPECT_LE(d.count(), std::min<std::int64_t>(static_cast<std::int64_t>(ceiling), 30'000));
  }
}

RC_GTEST_PROP(BackoffProp, AlwaysWithinBounds, (std::uint32_t attempt, std::uint64_t seed)) {
  std::mt19937_64 rng(seed);
  const auto d = backoff_delay(attempt, milliseconds{500}, milliseconds{30'000}, rng);
  RC_ASSERT(d.count() >= 0);
  RC_ASSERT(d.count() <= 30'000);
}

}  // namespace
}  // namespace tv
