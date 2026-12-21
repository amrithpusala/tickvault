#include "tv/recorder/config.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

namespace tv {
namespace {

TEST(Config, DefaultsRecordSixFeeds) {
  const RecorderConfig c = default_config();
  ASSERT_EQ(c.feeds.size(), 6U);
  EXPECT_EQ(c.metrics_listen, "0.0.0.0:9100");
  EXPECT_EQ(c.feeds[0].exchange, Exchange::kKraken);
  EXPECT_EQ(c.feeds[2].symbol.view(), "BTC-USDT");
  EXPECT_EQ(c.feeds[5].symbol.view(), "ETH-USD");
}

TEST(Config, EmptyFileKeepsDefaults) {
  const auto c = parse_config("");
  ASSERT_TRUE(c.has_value()) << c.error();
  EXPECT_EQ(c->feeds.size(), 6U);
}

TEST(Config, OverridesAndFeeds) {
  const auto c = parse_config(R"(
data_dir = "/var/lib/tickvault"
metrics_listen = "127.0.0.1:9200"
log_level = "debug"

[storage]
flush_interval_ms = 500
sync_interval_ms = 2000
max_queue_mb = 64
zstd_level = 5

[[feeds]]
exchange = "kraken"
symbol = "BTC/USD"
depth = 25

[[feeds]]
exchange = "Coinbase"
symbol = "SOL-USD"
)");
  ASSERT_TRUE(c.has_value()) << c.error();
  EXPECT_EQ(c->storage.root, "/var/lib/tickvault");
  EXPECT_EQ(c->metrics_listen, "127.0.0.1:9200");
  EXPECT_EQ(c->storage.flush_interval, std::chrono::milliseconds{500});
  EXPECT_EQ(c->storage.sync_interval, std::chrono::milliseconds{2000});
  EXPECT_EQ(c->storage.max_queue_bytes, 64U * 1024U * 1024U);
  EXPECT_EQ(c->storage.zstd_level, 5);
  ASSERT_EQ(c->feeds.size(), 2U);
  EXPECT_EQ(c->feeds[0].depth, 25U);
  EXPECT_EQ(c->feeds[1].exchange, Exchange::kCoinbase);
}

TEST(Config, RejectsBadInput) {
  EXPECT_FALSE(parse_config("data_dir = ").has_value());
  EXPECT_FALSE(parse_config("[[feeds]]\nexchange = \"binance\"\nsymbol = \"BTCUSDT\"").has_value());
  EXPECT_FALSE(parse_config("[[feeds]]\nexchange = \"kraken\"\nsymbol = \"BTC USD\"").has_value());
  EXPECT_FALSE(parse_config("[[feeds]]\nexchange = \"kraken\"\nsymbol = \"BTC/USD\"\ndepth = 7")
                   .has_value());
  EXPECT_FALSE(parse_config("[[feeds]]\nexchange = \"okx\"").has_value());
  EXPECT_FALSE(parse_config("feeds = []").has_value());
  EXPECT_FALSE(parse_config("[storage]\nzstd_level = 40").has_value());
  EXPECT_FALSE(parse_config("[[feeds]]\nexchange = \"okx\"\nsymbol = \"BTC-USDT\"\n"
                            "[[feeds]]\nexchange = \"okx\"\nsymbol = \"BTC-USDT\"")
                   .has_value());
}

}  // namespace
}  // namespace tv
