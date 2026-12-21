#include "tv/core/event.hpp"
#include "tv/recorder/metrics.hpp"
#include "tv/recorder/session.hpp"
#include "tv/recorder/venue.hpp"

#include <gtest/gtest.h>
#include <prometheus/counter.h>

#include <deque>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace tv {
namespace {

std::vector<std::string> fixture_lines(const std::string& name) {
  std::ifstream in(std::filesystem::path(TV_FIXTURE_DIR) / name);
  std::vector<std::string> lines;
  for (std::string line; std::getline(in, line);) {
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return lines;
}

TEST(FrameHandler, KrakenSubscribesBookAfterInstrumentThenVerifiesChecksums) {
  Metrics metrics;
  const FeedConfig feed{
      .exchange = Exchange::kKraken, .symbol = Symbol::make("BTC/USD").value(), .depth = 10};
  const FeedMetrics m = metrics.add_feed(feed.exchange, feed.symbol);
  FrameHandler h(feed, venue_spec(feed), nullptr, 0, m);
  std::deque<std::string> outbox;

  for (const auto& line : fixture_lines("kraken_instrument.jsonl")) {
    ASSERT_FALSE(h.on_frame(line, 1, outbox).has_value()) << h.last_error();
  }
  ASSERT_EQ(outbox.size(), 1U);
  EXPECT_NE(outbox.front().find(R"("channel":"book")"), std::string::npos);

  for (const auto& line : fixture_lines("kraken_book_btcusd.jsonl")) {
    ASSERT_FALSE(h.on_frame(line, 2, outbox).has_value()) << h.last_error();
  }
  EXPECT_EQ(outbox.size(), 1U);  // subscribed once
  EXPECT_TRUE(h.live());
  EXPECT_GT(m.checksum_checks->Value(), 10.0);
  EXPECT_DOUBLE_EQ(m.checksum_failures->Value(), 0.0);
  EXPECT_DOUBLE_EQ(m.checksum_checks->Value(), m.book_messages->Value());
}

TEST(FrameHandler, KrakenTamperedChecksumForcesResync) {
  Metrics metrics;
  const FeedConfig feed{
      .exchange = Exchange::kKraken, .symbol = Symbol::make("BTC/USD").value(), .depth = 10};
  const FeedMetrics m = metrics.add_feed(feed.exchange, feed.symbol);
  FrameHandler h(feed, venue_spec(feed), nullptr, 0, m);
  std::deque<std::string> outbox;
  for (const auto& line : fixture_lines("kraken_instrument.jsonl")) {
    ASSERT_FALSE(h.on_frame(line, 1, outbox).has_value());
  }
  bool resynced = false;
  for (auto line : fixture_lines("kraken_book_btcusd.jsonl")) {
    if (line.contains(R"("channel":"book","type":"update")")) {
      // Corrupt the first fractional digit of the first quantity in the first book update.
      const auto qty = line.find(R"("qty":)");
      ASSERT_NE(qty, std::string::npos);
      const auto digit = line.find('.', qty) + 1;
      line[digit] = line[digit] == '9' ? '8' : '9';
      const auto r = h.on_frame(line, 2, outbox);
      ASSERT_TRUE(r.has_value());
      EXPECT_EQ(*r, EndReason::kResync);
      resynced = true;
      break;
    }
    ASSERT_FALSE(h.on_frame(line, 2, outbox).has_value());
  }
  EXPECT_TRUE(resynced);
  EXPECT_DOUBLE_EQ(m.checksum_failures->Value(), 1.0);
}

TEST(FrameHandler, CoinbaseConnectionGapForcesResync) {
  Metrics metrics;
  const FeedConfig feed{.exchange = Exchange::kCoinbase, .symbol = Symbol::make("BTC-USD").value()};
  const FeedMetrics m = metrics.add_feed(feed.exchange, feed.symbol);
  FrameHandler h(feed, venue_spec(feed), nullptr, 0, m);
  std::deque<std::string> outbox;
  const auto lines = fixture_lines("coinbase_level2.jsonl");
  ASSERT_GT(lines.size(), 10U);
  for (std::size_t i = 0; i < 6; ++i) {
    ASSERT_FALSE(h.on_frame(lines[i], 1, outbox).has_value()) << h.last_error();
  }
  EXPECT_TRUE(h.live());
  // Drop frame 6: frame 7 must be detected as a gap.
  const auto r = h.on_frame(lines[7], 1, outbox);
  ASSERT_TRUE(r.has_value());
  EXPECT_EQ(*r, EndReason::kResync);
  EXPECT_DOUBLE_EQ(m.gaps->Value(), 1.0);
}

TEST(FrameHandler, OkxGapAndVenueError) {
  Metrics metrics;
  const FeedConfig feed{.exchange = Exchange::kOkx, .symbol = Symbol::make("BTC-USDT").value()};
  const FeedMetrics m = metrics.add_feed(feed.exchange, feed.symbol);
  {
    FrameHandler h(feed, venue_spec(feed), nullptr, 0, m);
    std::deque<std::string> outbox;
    const auto lines = fixture_lines("okx_books_btcusdt.jsonl");
    ASSERT_FALSE(h.on_frame(lines[0], 1, outbox).has_value());
    ASSERT_FALSE(h.on_frame(lines[1], 1, outbox).has_value());
    ASSERT_FALSE(h.on_frame(lines[2], 1, outbox).has_value());
    EXPECT_EQ(h.on_frame(lines[4], 1, outbox), EndReason::kResync);  // skipped lines[3]
    EXPECT_DOUBLE_EQ(m.gaps->Value(), 1.0);
  }
  FrameHandler h(feed, venue_spec(feed), nullptr, 0, m);
  std::deque<std::string> outbox;
  EXPECT_EQ(
      h.on_frame(R"({"event":"error","code":"60018","msg":"Wrong URL or channel"})", 1, outbox),
      EndReason::kVenueError);
  EXPECT_EQ(h.on_frame("garbage", 1, outbox), EndReason::kResync);
  EXPECT_DOUBLE_EQ(m.parse_errors->Value(), 1.0);
}

}  // namespace
}  // namespace tv
