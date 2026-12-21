#include "tv/book/checksum.hpp"

#include "tv/book/order_book.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"

#include <gtest/gtest.h>

#include <array>
#include <string>
#include <string_view>
#include <utility>

namespace tv {
namespace {

void put(OrderBook& book, Side side, std::string_view price, std::string_view qty) {
  book.apply(side, Price::parse(price).value(), Size::parse(qty).value());
}

// Worked example from Kraken's "Spot Websockets (v2) Book Checksum" guide:
// BTC/USD, price precision 1, qty precision 8, expected checksum 3310070434.
OrderBook kraken_guide_book() {
  constexpr std::array<std::pair<std::string_view, std::string_view>, 10> kBids = {{
      {"45283.5", "0.10000000"},
      {"45283.4", "1.54582015"},
      {"45282.1", "0.10000000"},
      {"45281.0", "0.10000000"},
      {"45280.3", "1.54592586"},
      {"45279.0", "0.07990000"},
      {"45277.6", "0.03310103"},
      {"45277.5", "0.30000000"},
      {"45277.3", "1.54602737"},
      {"45276.6", "0.15445238"},
  }};
  constexpr std::array<std::pair<std::string_view, std::string_view>, 10> kAsks = {{
      {"45285.2", "0.00100000"},
      {"45286.4", "1.54571953"},
      {"45286.6", "1.54571109"},
      {"45289.6", "1.54560911"},
      {"45290.2", "0.15890660"},
      {"45291.8", "1.54553491"},
      {"45294.7", "0.04454749"},
      {"45296.1", "0.35380000"},
      {"45297.5", "0.09945542"},
      {"45299.5", "0.18772827"},
  }};
  OrderBook book;
  for (const auto& [p, q] : kBids) {
    put(book, Side::kBid, p, q);
  }
  for (const auto& [p, q] : kAsks) {
    put(book, Side::kAsk, p, q);
  }
  return book;
}

TEST(KrakenChecksum, GuideExample) {
  EXPECT_EQ(kraken_checksum(kraken_guide_book(), 1, 8), 3'310'070'434U);
}

TEST(KrakenChecksum, GuideInputPrefixes) {
  const std::string input = kraken_checksum_input(kraken_guide_book(), 1, 8).value();
  EXPECT_TRUE(input.starts_with("452852100000"));  // first ask, as shown in the guide
  const auto bids_start = input.find("452835");
  ASSERT_NE(bids_start, std::string::npos);
  EXPECT_TRUE(input.substr(bids_start).starts_with("452835100000004528341545820154"));
}

TEST(KrakenChecksum, OnlyTopTenLevelsCount) {
  OrderBook book = kraken_guide_book();
  const auto base = kraken_checksum(book, 1, 8).value();
  put(book, Side::kBid, "40000.0", "5.00000000");
  put(book, Side::kAsk, "50000.0", "5.00000000");
  EXPECT_EQ(kraken_checksum(book, 1, 8), base);
  put(book, Side::kBid, "45283.5", "0.20000000");
  EXPECT_NE(kraken_checksum(book, 1, 8), base);
}

TEST(KrakenChecksum, DigitsFormatting) {
  OrderBook book;
  put(book, Side::kAsk, "0.5666", "100");
  EXPECT_EQ(kraken_checksum_input(book, 4, 0), "5666100");
  book.clear();
  put(book, Side::kBid, "45281", "0.001");
  EXPECT_EQ(kraken_checksum_input(book, 1, 8), "452810100000");
}

TEST(KrakenChecksum, Errors) {
  OrderBook book;
  put(book, Side::kAsk, "1.25", "1");
  EXPECT_EQ(kraken_checksum(book, 1, 8).error(), ChecksumError::kFinerThanPrecision);
  EXPECT_EQ(kraken_checksum(book, 9, 8).error(), ChecksumError::kPrecision);
  EXPECT_EQ(kraken_checksum(book, -1, 8).error(), ChecksumError::kPrecision);
  EXPECT_TRUE(kraken_checksum(OrderBook{}, 1, 8).has_value());
}

}  // namespace
}  // namespace tv
