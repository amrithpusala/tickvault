#include "tv/recorder/book_tracker.hpp"

#include "tv/book/sequence.hpp"
#include "tv/core/event.hpp"
#include "tv/recorder/feed.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <variant>
#include <vector>

#ifndef TV_FIXTURE_DIR
#error "TV_FIXTURE_DIR must point at apps/tv-recorder/tests/fixtures"
#endif

namespace tv {
namespace {

std::vector<std::string> fixture_lines(const std::string& name) {
  std::ifstream in(std::filesystem::path(TV_FIXTURE_DIR) / name);
  EXPECT_TRUE(in.good()) << name;
  std::vector<std::string> lines;
  for (std::string line; std::getline(in, line);) {
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return lines;
}

Symbol sym(const char* s) {
  return Symbol::make(s).value();
}

Level lv(Side side, const char* price, const char* size) {
  return Level{
      .side = side, .price = Price::parse(price).value(), .size = Size::parse(size).value()};
}

// Replay every captured Kraken frame: every checksum must verify.
TEST(BookTrackerFixtures, KrakenChecksumsAllVerify) {
  auto parser = make_parser(Exchange::kKraken);
  BookTracker tracker(
      TrackerConfig{.exchange = Exchange::kKraken, .symbol = sym("BTC/USD"), .depth = 10});
  for (const auto& line : fixture_lines("kraken_instrument.jsonl")) {
    const ParsedFrame frame = parser->parse(line).value();
    for (const auto& item : frame.items) {
      if (const auto* info = std::get_if<InstrumentInfo>(&item);
          info != nullptr && info->symbol == tracker.config().symbol) {
        tracker.set_precision(info->price_decimals, info->qty_decimals);
      }
    }
  }
  ASSERT_TRUE(tracker.has_precision());

  std::size_t verified = 0;
  std::size_t books = 0;
  std::vector<BookEvent> events;
  for (const auto& line : fixture_lines("kraken_book_btcusd.jsonl")) {
    const auto frame = parser->parse(line);
    ASSERT_TRUE(frame.has_value()) << frame.error().message;
    for (const auto& item : frame->items) {
      if (const auto* m = std::get_if<BookMessage>(&item)) {
        ++books;
        const auto r = tracker.apply(*m, 0, events);
        ASSERT_TRUE(r.has_value()) << to_string(r.error()) << "\n" << line;
        if (r->checksum_verified) {
          ++verified;
        }
      }
    }
  }
  EXPECT_GT(books, 10U);
  EXPECT_EQ(verified, books);
  EXPECT_EQ(tracker.book().bids().size(), 10U);
  EXPECT_EQ(tracker.book().asks().size(), 10U);
}

// The event stream alone must rebuild the tracker's book (truncation deletes included).
TEST(BookTrackerFixtures, KrakenEventsReproduceBook) {
  auto parser = make_parser(Exchange::kKraken);
  BookTracker tracker(
      TrackerConfig{.exchange = Exchange::kKraken, .symbol = sym("BTC/USD"), .depth = 10});
  tracker.set_precision(1, 8);
  std::vector<BookEvent> events;
  for (const auto& line : fixture_lines("kraken_book_btcusd.jsonl")) {
    const ParsedFrame frame = parser->parse(line).value();
    for (const auto& item : frame.items) {
      if (const auto* m = std::get_if<BookMessage>(&item)) {
        ASSERT_TRUE(tracker.apply(*m, 0, events));
      }
    }
  }
  OrderBook replay;
  for (const BookEvent& ev : events) {
    if ((ev.flags & flags::kSnapshot) != 0 && (ev.flags & flags::kBatchStart) != 0) {
      replay.clear();
    }
    replay.apply(ev.side, ev.price, ev.size);
  }
  EXPECT_EQ(replay, tracker.book());
}

TEST(BookTrackerFixtures, OkxSequenceHasNoGaps) {
  auto parser = make_parser(Exchange::kOkx);
  BookTracker tracker(TrackerConfig{.exchange = Exchange::kOkx, .symbol = sym("BTC-USDT")});
  std::vector<BookEvent> events;
  std::size_t books = 0;
  for (const auto& line : fixture_lines("okx_books_btcusdt.jsonl")) {
    const ParsedFrame frame = parser->parse(line).value();
    for (const auto& item : frame.items) {
      if (const auto* m = std::get_if<BookMessage>(&item)) {
        ++books;
        ASSERT_TRUE(tracker.apply(*m, 0, events)) << line.substr(0, 200);
      }
    }
  }
  EXPECT_GT(books, 10U);
  const auto best_bid = tracker.book().best_bid();
  const auto best_ask = tracker.book().best_ask();
  ASSERT_TRUE(best_bid && best_ask);
  EXPECT_LT(best_bid->first, best_ask->first);
}

TEST(BookTrackerFixtures, CoinbaseConnectionSequenceAndBooks) {
  auto parser = make_parser(Exchange::kCoinbase);
  std::map<std::string, BookTracker> trackers;
  for (const char* s : {"BTC-USD", "ETH-USD"}) {
    trackers.emplace(s,
                     BookTracker(TrackerConfig{.exchange = Exchange::kCoinbase, .symbol = sym(s)}));
  }
  CounterSeq conn;
  std::vector<BookEvent> events;
  for (const auto& line : fixture_lines("coinbase_level2.jsonl")) {
    const auto frame = parser->parse(line);
    ASSERT_TRUE(frame.has_value()) << frame.error().message;
    ASSERT_TRUE(frame->conn_seq.has_value());
    ASSERT_TRUE(conn.check(*frame->conn_seq)) << "gap at " << *frame->conn_seq;
    for (const auto& item : frame->items) {
      if (const auto* m = std::get_if<BookMessage>(&item)) {
        ASSERT_TRUE(trackers.at(std::string(m->symbol.view())).apply(*m, 0, events));
      }
    }
  }
  for (const auto& [name, t] : trackers) {
    ASSERT_TRUE(t.book().best_bid() && t.book().best_ask()) << name;
    EXPECT_LT(t.book().best_bid()->first, t.book().best_ask()->first) << name;
  }
}

TEST(BookTracker, ChecksumMismatchDetected) {
  BookTracker t(
      TrackerConfig{.exchange = Exchange::kKraken, .symbol = sym("BTC/USD"), .depth = 10});
  t.set_precision(1, 8);
  std::vector<BookEvent> out;
  const BookMessage snap{
      .symbol = sym("BTC/USD"),
      .snapshot = true,
      .exchange_ts_ns = 1,
      .seq = SeqChecksum{0},
      .levels = {lv(Side::kBid, "100.0", "1.00000000"), lv(Side::kAsk, "101.0", "2.00000000")}};
  const auto r = t.apply(snap, 5, out);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().kind, IntegrityError::Kind::kChecksumMismatch);
  EXPECT_EQ(out.size(), 2U);  // events are still recorded
}

TEST(BookTracker, KrakenNeedsPrecision) {
  BookTracker t(
      TrackerConfig{.exchange = Exchange::kKraken, .symbol = sym("BTC/USD"), .depth = 10});
  std::vector<BookEvent> out;
  const BookMessage snap{.symbol = sym("BTC/USD"), .snapshot = true, .seq = SeqChecksum{1}};
  EXPECT_EQ(t.apply(snap, 0, out).error().kind, IntegrityError::Kind::kNoPrecision);
}

TEST(BookTracker, OkxGapRejectedWithoutTouchingBook) {
  BookTracker t(TrackerConfig{.exchange = Exchange::kOkx, .symbol = sym("BTC-USDT")});
  std::vector<BookEvent> out;
  ASSERT_TRUE(t.apply(BookMessage{.symbol = sym("BTC-USDT"),
                                  .snapshot = true,
                                  .seq = SeqLinked{.prev = -1, .cur = 10},
                                  .levels = {lv(Side::kBid, "1", "1")}},
                      0, out));
  const OrderBook before = t.book();
  const auto r = t.apply(BookMessage{.symbol = sym("BTC-USDT"),
                                     .seq = SeqLinked{.prev = 11, .cur = 12},
                                     .levels = {lv(Side::kBid, "2", "1")}},
                         0, out);
  ASSERT_FALSE(r.has_value());
  EXPECT_EQ(r.error().kind, IntegrityError::Kind::kSequenceGap);
  EXPECT_EQ(t.book(), before);
  EXPECT_EQ(out.size(), 1U);
}

TEST(BookTracker, UpdateBeforeSnapshotAndWrongSymbol) {
  BookTracker t(TrackerConfig{.exchange = Exchange::kCoinbase, .symbol = sym("BTC-USD")});
  std::vector<BookEvent> out;
  EXPECT_EQ(t.apply(BookMessage{.symbol = sym("BTC-USD")}, 0, out).error().kind,
            IntegrityError::Kind::kNoSnapshot);
  EXPECT_EQ(t.apply(BookMessage{.symbol = sym("ETH-USD"), .snapshot = true}, 0, out).error().kind,
            IntegrityError::Kind::kWrongSymbol);
}

TEST(BookTracker, FlagsAndTruncationDeletes) {
  BookTracker t(
      TrackerConfig{.exchange = Exchange::kCoinbase, .symbol = sym("BTC-USD"), .depth = 2});
  std::vector<BookEvent> out;
  ASSERT_TRUE(t.apply(BookMessage{.symbol = sym("BTC-USD"),
                                  .snapshot = true,
                                  .levels = {lv(Side::kBid, "3", "1"), lv(Side::kBid, "2", "1"),
                                             lv(Side::kBid, "1", "1")}},
                      7, out));
  // Three levels sent, depth 2: the worst bid is deleted by truncation.
  ASSERT_EQ(out.size(), 4U);
  EXPECT_EQ(out[0].flags, flags::kSnapshot | flags::kBatchStart);
  EXPECT_EQ(out[1].flags, flags::kSnapshot);
  EXPECT_EQ(out[3].flags, flags::kSnapshot | flags::kBatchEnd);
  EXPECT_EQ(out[3].price, Price::parse("1").value());
  EXPECT_TRUE(out[3].size.is_zero());
  EXPECT_EQ(out[3].recv_ts_ns, 7);
  EXPECT_EQ(t.book().bids().size(), 2U);

  out.clear();
  ASSERT_TRUE(
      t.apply(BookMessage{.symbol = sym("BTC-USD"), .levels = {lv(Side::kAsk, "5", "1")}}, 8, out));
  ASSERT_EQ(out.size(), 1U);
  EXPECT_EQ(out[0].flags, flags::kBatchStart | flags::kBatchEnd);

  t.reset();
  EXPECT_TRUE(t.book().empty());
}

}  // namespace
}  // namespace tv
