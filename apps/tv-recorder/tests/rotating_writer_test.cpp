#include "tv/recorder/rotating_writer.hpp"

#include "tv/core/event.hpp"
#include "tv/recorder/segment.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace tv {
namespace {

using Bytes = std::vector<std::uint8_t>;

// 2026-12-20T19:30:00Z
constexpr std::int64_t kT0 = 1'797'795'000LL * 1'000'000'000LL;
constexpr std::int64_t kHour = 3'600LL * 1'000'000'000LL;

Bytes bytes_of(const std::string& s) {
  return {s.begin(), s.end()};
}

TEST(SegmentPath, Layout) {
  const auto sym = Symbol::make("BTC/USD").value();
  EXPECT_EQ(segment_path("/data", SegmentKind::kRaw, Exchange::kKraken, sym, kT0),
            std::filesystem::path("/data/raw/kraken/BTC-USD/2026-12-20/19.seg"));
  EXPECT_EQ(segment_path("/data", SegmentKind::kEvents, Exchange::kOkx, sym, 0),
            std::filesystem::path("/data/events/okx/BTC-USD/1970-01-01/00.seg"));
  EXPECT_EQ(segment_path("/d", SegmentKind::kRaw, Exchange::kCoinbase, sym, kT0 + (5 * kHour)),
            std::filesystem::path("/d/raw/coinbase/BTC-USD/2026-12-21/00.seg"));
}

TEST(RotatingWriter, RotatesHourlyAndResumesSameHour) {
  const testing::TempDir dir;
  const auto sym = Symbol::make("ETH-USD").value();
  std::vector<std::filesystem::path> opened;
  const auto on_open = [&opened](const std::filesystem::path& p, const RecoveryInfo&) {
    opened.push_back(p);
  };
  {
    RotatingWriter w(dir.path(), SegmentKind::kEvents, Exchange::kCoinbase, sym, on_open);
    ASSERT_TRUE(w.append(kT0, bytes_of("a")));
    ASSERT_TRUE(w.append(kT0 + 1, bytes_of("b")));
    ASSERT_TRUE(w.append(kT0 + kHour, bytes_of("c")));  // next hour
    ASSERT_TRUE(w.close());
  }
  ASSERT_EQ(opened.size(), 2U);
  EXPECT_EQ(read_segment(opened[0])->records, (std::vector<Bytes>{bytes_of("a"), bytes_of("b")}));
  EXPECT_EQ(read_segment(opened[1])->records, (std::vector<Bytes>{bytes_of("c")}));

  // A restart within the same hour appends to the existing segment.
  RotatingWriter again(dir.path(), SegmentKind::kEvents, Exchange::kCoinbase, sym, on_open);
  ASSERT_TRUE(again.append(kT0 + kHour + 5, bytes_of("d")));
  ASSERT_TRUE(again.close());
  EXPECT_EQ(opened.back(), opened[1]);
  EXPECT_EQ(read_segment(opened[1])->records, (std::vector<Bytes>{bytes_of("c"), bytes_of("d")}));
}

}  // namespace
}  // namespace tv
