#include "load.hpp"

#include "tv/core/codec.hpp"
#include "tv/core/event.hpp"
#include "tv/format/file.hpp"
#include "tv/recorder/segment.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>
#include <zstd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace {

std::vector<tv::BookEvent> sample_events() {
  const auto sym = tv::Symbol::make("BTC-USD").value();
  std::vector<tv::BookEvent> evs;
  evs.reserve(50);
  for (int i = 0; i < 50; ++i) {
    evs.push_back(tv::BookEvent{.exchange = tv::Exchange::kCoinbase,
                                .symbol = sym,
                                .exchange_ts_ns = 1000 + i,
                                .recv_ts_ns = 2000 + i,
                                .side = i % 2 == 0 ? tv::Side::kBid : tv::Side::kAsk,
                                .price = tv::Price{100'000'000 + (i * 1'000'000)},
                                .size = tv::Size{i},
                                .flags = tv::flags::kBatchStart | tv::flags::kBatchEnd,
                                .seq = tv::SeqCounter{static_cast<std::uint64_t>(i)}});
  }
  return evs;
}

void write_segment(const std::filesystem::path& p, const std::vector<tv::BookEvent>& evs) {
  auto w = tv::SegmentWriter::open(p, tv::SegmentKind::kEvents);
  ASSERT_TRUE(w.has_value());
  std::vector<std::uint8_t> rec;
  for (const auto& ev : evs) {
    rec.clear();
    tv::encode(ev, rec);
    ASSERT_TRUE(w->append(rec).has_value());
  }
  ASSERT_TRUE(w->close().has_value());
}

void zstd_file(const std::filesystem::path& in, const std::filesystem::path& out) {
  std::ifstream i(in, std::ios::binary);
  const std::vector<char> raw{std::istreambuf_iterator<char>(i), std::istreambuf_iterator<char>()};
  std::vector<char> z(ZSTD_compressBound(raw.size()));
  const std::size_t n = ZSTD_compress(z.data(), z.size(), raw.data(), raw.size(), 3);
  ASSERT_EQ(ZSTD_isError(n), 0U);
  std::ofstream o(out, std::ios::binary);
  o.write(z.data(), static_cast<std::streamsize>(n));
}

TEST(Load, SegmentCompressedSegmentAndColumnarAgree) {
  const tv::testing::TempDir dir;
  const auto evs = sample_events();
  const auto seg = dir.path() / "01.seg";
  write_segment(seg, evs);
  zstd_file(seg, dir.path() / "02.seg.zst");
  {
    auto w =
        tv::fmt::Writer::create(dir.path() / "03.tvc", tv::Exchange::kCoinbase, evs.front().symbol);
    ASSERT_TRUE(w.has_value());
    for (const auto& ev : evs) {
      ASSERT_TRUE(w->append(ev).has_value());
    }
    ASSERT_TRUE(w->finish().has_value());
  }
  for (const char* name : {"01.seg", "02.seg.zst", "03.tvc"}) {
    const auto loaded = tv::col::load_events(dir.path() / name);
    ASSERT_TRUE(loaded.has_value()) << name << ": " << loaded.error();
    EXPECT_EQ(loaded->events, evs) << name;
    EXPECT_GT(loaded->source_bytes, 0U);
  }
  const auto found = tv::col::expand_inputs({dir.path()});
  EXPECT_EQ(found.size(), 3U);
}

TEST(Load, CorruptCompressedSegmentIsAnError) {
  const tv::testing::TempDir dir;
  const auto p = dir.path() / "bad.seg.zst";
  {
    std::ofstream o(p, std::ios::binary);
    o << "definitely not zstd";
  }
  EXPECT_FALSE(tv::col::load_events(p).has_value());
  EXPECT_FALSE(tv::col::load_events(dir.path() / "notes.txt").has_value());
}

TEST(Load, ColumnarPathMirrorsRecorderLayout) {
  EXPECT_EQ(tv::col::columnar_path("/out", "/data/events/kraken/BTC-USD/2026-12-21/01.seg"),
            std::filesystem::path("/out/kraken/BTC-USD/2026-12-21/01.tvc"));
  EXPECT_EQ(tv::col::columnar_path("/out", "/d/events/okx/ETH-USDT/2026-12-21/07.seg.zst"),
            std::filesystem::path("/out/okx/ETH-USDT/2026-12-21/07.tvc"));
}

}  // namespace
