#include "query.hpp"

#include "event_gen.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/reconstruct.hpp"
#include "tv/testing/rapidcheck.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

namespace {

void write_tvc(const std::filesystem::path& p, tv::Exchange ex,
               const std::vector<tv::BookEvent>& evs, std::uint32_t rows = 4) {
  auto w = tv::fmt::Writer::create(p, ex, tv::fmt::testing::test_symbol(),
                                   tv::fmt::WriterOptions{.rows_per_group = rows});
  ASSERT_TRUE(w.has_value());
  for (const auto& ev : evs) {
    ASSERT_TRUE(w->append(ev).has_value());
  }
  ASSERT_TRUE(w->finish().has_value());
}

tv::BookEvent level(std::int64_t ts, tv::Side side, const char* price, const char* size,
                    std::uint8_t fl = tv::flags::kBatchStart | tv::flags::kBatchEnd) {
  return tv::BookEvent{.exchange = tv::Exchange::kKraken,
                       .symbol = tv::fmt::testing::test_symbol(),
                       .exchange_ts_ns = ts,
                       .recv_ts_ns = ts,
                       .side = side,
                       .price = tv::Price::parse(price).value(),
                       .size = tv::Size::parse(size).value(),
                       .flags = fl,
                       .seq = tv::SeqNone{}};
}

// A small book: bids 99, 98, 97 and asks 101, 102 at t=10; the ask at 101 is removed at t=20.
std::vector<tv::BookEvent> small_book() {
  using tv::Side;
  constexpr std::uint8_t kSnapStart = tv::flags::kSnapshot | tv::flags::kBatchStart;
  return {level(10, Side::kBid, "99", "1", kSnapStart),
          level(10, Side::kBid, "98", "2", tv::flags::kSnapshot),
          level(10, Side::kBid, "97", "4", tv::flags::kSnapshot),
          level(10, Side::kAsk, "101", "0.5", tv::flags::kSnapshot),
          level(10, Side::kAsk, "102", "3", tv::flags::kSnapshot | tv::flags::kBatchEnd),
          level(20, Side::kAsk, "101", "0"),
          level(30, Side::kAsk, "100.5", "7")};
}

std::string query(const std::filesystem::path& p, const std::string& what,
                  std::map<std::string, std::string> opts) {
  auto r = tv::col::run_query({.what = what, .pos = {p.string()}, .opts = std::move(opts)});
  EXPECT_TRUE(r.has_value()) << r.error();
  return r.value_or("");
}

TEST(Query, FormatHalf) {
  EXPECT_EQ(tv::col::format_half(10'000'000'000, 10'200'000'000), "101");
  EXPECT_EQ(tv::col::format_half(10'000'000'000, 10'000'000'001), "100.000000005");
  EXPECT_EQ(tv::col::format_half(1, 2), "0.000000015");
  EXPECT_EQ(tv::col::format_half(9'000'000'000, 9'100'000'000), "90.5");
}

TEST(Query, FormatRatio) {
  EXPECT_EQ(tv::col::format_ratio(300'000'000, 3), "1.000000000000");
  EXPECT_EQ(tv::col::format_ratio(100'000'000, 3), "0.333333333333");
  EXPECT_EQ(tv::col::format_ratio(1, 2), "0.000000005000");
}

TEST(Query, BookMidSpreadVolume) {
  const tv::testing::TempDir dir;
  const auto p = dir.path() / "f.tvc";
  write_tvc(p, tv::Exchange::kKraken, small_book());

  const auto book = query(p, "book", {{"--at", "15"}, {"--depth", "2"}});
  EXPECT_NE(book.find(R"("bids": [["99", "1"], ["98", "2"]])"), std::string::npos) << book;
  EXPECT_NE(book.find(R"("asks": [["101", "0.5"], ["102", "3"]])"), std::string::npos) << book;
  EXPECT_NE(book.find(R"("bid_levels": 3)"), std::string::npos) << book;

  // Before the first event the book is empty.
  EXPECT_NE(query(p, "mid", {{"--at", "9"}}).find(R"("mid": null)"), std::string::npos);
  // t=20 removes the 101 ask: mid (99 + 102) / 2.
  EXPECT_NE(query(p, "mid", {{"--at", "20"}}).find(R"("mid": "100.5", "spread": "3")"),
            std::string::npos);

  const auto spread = query(p, "spread", {{"--from", "10"}, {"--to", "30"}, {"--step", "10"}});
  // Spreads 2, 3, 1.5: mean 6.5 / 3.
  EXPECT_NE(spread.find(R"("n": 3, "mean_spread": "2.166666666666")"), std::string::npos) << spread;
  EXPECT_NE(spread.find(R"("min_spread": "1.5", "min_spread_at": 30)"), std::string::npos);
  EXPECT_NE(spread.find(R"("max_spread": "3", "max_spread_at": 20)"), std::string::npos);

  const auto vol = query(p, "volume", {{"--at", "15"}, {"--levels", "2"}});
  EXPECT_NE(vol.find(R"("bid_volume": "3", "ask_volume": "3.5", "total_volume": "6.5")"),
            std::string::npos)
      << vol;
  // Mid 100 at t=15. 200 bps: bids >= 98, asks <= 102.
  const auto bps = query(p, "volume", {{"--at", "15"}, {"--bps", "200"}});
  EXPECT_NE(bps.find(R"("bid_volume": "3", "ask_volume": "3.5")"), std::string::npos) << bps;
  const auto bps1 = query(p, "volume", {{"--at", "15"}, {"--bps", "199"}});
  EXPECT_NE(bps1.find(R"("bid_volume": "1", "ask_volume": "0.5")"), std::string::npos) << bps1;
}

TEST(Query, UsageErrors) {
  const tv::testing::TempDir dir;
  const auto p = dir.path() / "f.tvc";
  write_tvc(p, tv::Exchange::kKraken, small_book());
  for (const auto& [what, opts] :
       std::vector<std::pair<std::string, std::map<std::string, std::string>>>{
           {"book", {}},
           {"volume", {{"--at", "1"}}},
           {"volume", {{"--at", "1"}, {"--levels", "1"}, {"--bps", "1"}}},
           {"spread", {{"--from", "2"}, {"--to", "1"}, {"--step", "1"}}},
           {"nope", {}}}) {
    auto r = tv::col::run_query({.what = what, .pos = {p.string()}, .opts = opts});
    ASSERT_FALSE(r.has_value()) << what;
    EXPECT_TRUE(r.error().starts_with("usage:")) << r.error();
  }
}

// The replay agrees with book_at, the snapshot path, at random times.
RC_GTEST_PROP(Query, ReplayMatchesBookAt, ()) {
  const auto ex = *rc::gen::elementOf(tv::kAllExchanges);
  const auto events = *tv::fmt::testing::realistic_stream(ex);
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  {
    auto w = tv::fmt::Writer::create(
        path, ex, tv::fmt::testing::test_symbol(),
        tv::fmt::WriterOptions{.rows_per_group = *rc::gen::inRange<std::uint32_t>(1, 40),
                               .keyframe_rows = *rc::gen::inRange<std::uint32_t>(1, 150)});
    RC_ASSERT(w.has_value());
    for (const auto& ev : events) {
      RC_ASSERT(w->append(ev).has_value());
    }
    RC_ASSERT(w->finish().has_value());
  }
  std::vector<std::int64_t> times = {std::numeric_limits<std::int64_t>::min()};
  for (int k = 0; k < 20 && !events.empty(); ++k) {
    const auto& ev = *rc::gen::elementOf(events);
    times.push_back(ev.recv_ts_ns + *rc::gen::inRange<std::int64_t>(-1, 2));
  }
  std::ranges::sort(times);
  auto r = tv::fmt::Reader::open(path);
  RC_ASSERT(r.has_value());
  tv::fmt::Reconstructor rec(*r);
  tv::fmt::FlatBook got;
  bool ok = true;
  const auto e = tv::col::replay_at(path, times, [&](std::size_t i, const tv::OrderBook& book) {
    ok = ok && rec.book_at(times[i], got).has_value() && got.to_order_book() == book;
  });
  RC_ASSERT(e.has_value());
  RC_ASSERT(ok);
}

}  // namespace
