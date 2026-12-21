#include "tv/core/event.hpp"

#include <gtest/gtest.h>

#include <cstdint>

namespace tv {
namespace {

TEST(Symbol, Validation) {
  const auto s = Symbol::make("BTC/USD");
  ASSERT_TRUE(s.has_value());
  EXPECT_EQ(s->view(), "BTC/USD");
  EXPECT_EQ(s->file_safe(), "BTC-USD");
  EXPECT_FALSE(Symbol::make("").has_value());
  EXPECT_FALSE(Symbol::make("BTC USD").has_value());
  EXPECT_FALSE(Symbol::make("ABCDEFGHIJKLMNOPQ").has_value());
  EXPECT_TRUE(Symbol::make("ABCDEFGHIJKLMNOP").has_value());
}

TEST(Symbol, Equality) {
  EXPECT_EQ(Symbol::make("BTC-USDT"), Symbol::make("BTC-USDT"));
  EXPECT_NE(Symbol::make("BTC-USDT"), Symbol::make("ETH-USDT"));
}

TEST(Exchange, CodesRoundTrip) {
  for (const Exchange e : kAllExchanges) {
    EXPECT_EQ(exchange_from_u8(static_cast<std::uint8_t>(e)), e);
    EXPECT_EQ(exchange_from_name(to_string(e)), e);
  }
  EXPECT_EQ(exchange_from_name("KRAKEN"), Exchange::kKraken);
  EXPECT_FALSE(exchange_from_u8(0).has_value());
  EXPECT_FALSE(exchange_from_name("binance").has_value());
}

TEST(Side, Codes) {
  EXPECT_EQ(side_from_u8(0), Side::kBid);
  EXPECT_EQ(side_from_u8(1), Side::kAsk);
  EXPECT_FALSE(side_from_u8(2).has_value());
}

}  // namespace
}  // namespace tv
