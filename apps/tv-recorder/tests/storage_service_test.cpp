#include "tv/recorder/storage_service.hpp"

#include "tv/core/codec.hpp"
#include "tv/core/event.hpp"
#include "tv/recorder/raw_block.hpp"
#include "tv/recorder/rotating_writer.hpp"
#include "tv/recorder/segment.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace tv {
namespace {

std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

BookEvent make_event(std::int64_t ts, std::int64_t price) {
  BookEvent ev;
  ev.exchange = Exchange::kOkx;
  ev.symbol = Symbol::make("BTC-USDT").value();
  ev.exchange_ts_ns = ts;
  ev.recv_ts_ns = ts;
  ev.side = Side::kBid;
  ev.price = Price{price};
  ev.size = Size{1};
  ev.seq = SeqLinked{1, 2};
  return ev;
}

TEST(StorageService, PersistsRawFramesAndEvents) {
  const testing::TempDir dir;
  const FeedKey okx{.exchange = Exchange::kOkx, .symbol = Symbol::make("BTC-USDT").value()};
  std::atomic<std::uint64_t> bytes{0};
  std::atomic<int> errors{0};
  const StorageHooks hooks{
      .on_bytes = [&bytes](FeedId, SegmentKind, std::uint64_t n) { bytes += n; },
      .on_error = [&errors](FeedId, SegmentKind, const IoError&) { ++errors; },
      .on_open = {},
  };
  // Hold `now` steady so both writes land in the same hourly segment.
  const std::int64_t t = now_ns();
  {
    StorageService svc(StorageConfig{.root = dir.path()}, {okx}, hooks);
    svc.start();
    ASSERT_TRUE(svc.submit_raw(0, t, R"({"arg":{"channel":"books"}})"));
    ASSERT_TRUE(svc.submit_raw(0, t + 1, "pong"));
    ASSERT_TRUE(svc.submit_events(0, {make_event(t, 100), make_event(t, 101)}));
    EXPECT_FALSE(svc.submit_raw(7, t, "unknown feed"));
    svc.stop();
    EXPECT_FALSE(svc.submit_raw(0, t, "after stop"));
  }
  EXPECT_EQ(errors.load(), 0);
  EXPECT_GT(bytes.load(), 0U);

  const auto raw =
      read_segment(segment_path(dir.path(), SegmentKind::kRaw, okx.exchange, okx.symbol, t));
  ASSERT_TRUE(raw.has_value());
  ASSERT_EQ(raw->records.size(), 1U);
  const auto frames = decode_raw_block(raw->records[0]);
  ASSERT_TRUE(frames.has_value());
  EXPECT_EQ(*frames,
            (std::vector<RawFrame>{{.recv_ts_ns = t, .data = R"({"arg":{"channel":"books"}})"},
                                   {.recv_ts_ns = t + 1, .data = "pong"}}));

  const auto events =
      read_segment(segment_path(dir.path(), SegmentKind::kEvents, okx.exchange, okx.symbol, t));
  ASSERT_TRUE(events.has_value());
  ASSERT_EQ(events->records.size(), 2U);
  EXPECT_EQ(decode(events->records[0]), make_event(t, 100));
  EXPECT_EQ(decode(events->records[1]), make_event(t, 101));
}

TEST(StorageService, RefusesWhenQueueFull) {
  const testing::TempDir dir;
  const FeedKey k{.exchange = Exchange::kKraken, .symbol = Symbol::make("BTC/USD").value()};
  StorageService svc(StorageConfig{.root = dir.path(), .max_queue_bytes = 0}, {k});
  svc.start();
  EXPECT_FALSE(svc.submit_raw(0, now_ns(), "x"));
  svc.stop();
}

}  // namespace
}  // namespace tv
