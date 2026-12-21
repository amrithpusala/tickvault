#include "tv/recorder/metrics.hpp"

#include "tv/core/event.hpp"

#include <gtest/gtest.h>
#include <prometheus/counter.h>
#include <prometheus/registry.h>
#include <prometheus/text_serializer.h>

#include <string>

namespace tv {
namespace {

TEST(Metrics, FeedCountersAreLabeledAndExported) {
  Metrics m;
  const FeedMetrics k = m.add_feed(Exchange::kKraken, Symbol::make("BTC/USD").value());
  const FeedMetrics o = m.add_feed(Exchange::kOkx, Symbol::make("BTC-USDT").value());
  inc(k.frames, 3);
  inc(k.checksum_checks);
  inc(o.gaps);
  inc(k.raw_bytes_written, 100);
  set(o.connected, 1);
  m.update_process(42);

  EXPECT_DOUBLE_EQ(k.frames->Value(), 3.0);
  EXPECT_DOUBLE_EQ(o.frames->Value(), 0.0);

  const std::string text = prometheus::TextSerializer().Serialize(m.registry()->Collect());
  EXPECT_NE(text.find(R"(tv_frames_total{exchange="kraken",symbol="BTC/USD"} 3)"),
            std::string::npos);
  EXPECT_NE(text.find(R"(tv_sequence_gaps_total{exchange="okx",symbol="BTC-USDT"} 1)"),
            std::string::npos);
  EXPECT_NE(
      text.find(R"(tv_bytes_written_total{exchange="kraken",kind="raw",symbol="BTC/USD"} 100)"),
      std::string::npos);
  EXPECT_NE(text.find("tv_storage_queue_bytes 42"), std::string::npos);
  EXPECT_NE(text.find("tv_process_resident_memory_bytes"), std::string::npos);
}

TEST(Metrics, NullHandlesAreSafe) {
  inc(nullptr);
  set(nullptr, 1);
}

TEST(Metrics, RssIsReported) {
  const auto rss = process_rss_bytes();
  ASSERT_TRUE(rss.has_value());
  EXPECT_GT(*rss, 1024U * 1024U);
}

}  // namespace
}  // namespace tv
