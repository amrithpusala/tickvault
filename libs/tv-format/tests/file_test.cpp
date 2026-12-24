#include "tv/format/file.hpp"

#include "event_gen.hpp"
#include "tv/core/event.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/testing/rapidcheck.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <vector>

namespace {

using tv::BookEvent;
using tv::Exchange;
using tv::fmt::FormatError;
using tv::fmt::Reader;
using tv::fmt::Writer;
using tv::fmt::WriterOptions;
using tv::fmt::testing::test_symbol;

std::vector<std::uint8_t> slurp(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void spit(const std::filesystem::path& p, const std::vector<std::uint8_t>& bytes) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}

void write_file(const std::filesystem::path& p, Exchange ex, const std::vector<BookEvent>& events,
                const WriterOptions& opts) {
  auto w = Writer::create(p, ex, test_symbol(), opts);
  RC_ASSERT(w.has_value());
  for (const BookEvent& ev : events) {
    RC_ASSERT(w->append(ev).has_value());
  }
  RC_ASSERT(w->finish().has_value());
  RC_ASSERT(w->stats().events == events.size());
}

// Every event of every group, failing on the first error.
std::expected<std::vector<BookEvent>, FormatError> read_all(Reader& r) {
  std::vector<BookEvent> out;
  tv::fmt::FlatBook snap;
  for (std::size_t g = 0; g < r.groups().size(); ++g) {
    if (auto e = r.read_events(g, out); !e) {
      return std::unexpected(e.error());
    }
    if (auto e = r.book_before(g, snap); !e) {
      return std::unexpected(e.error());
    }
  }
  return out;
}

void check_round_trip(const std::vector<BookEvent>& events, Exchange ex) {
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  WriterOptions opts;
  opts.rows_per_group = *rc::gen::inRange<std::uint32_t>(1, 64);
  opts.adaptive = *rc::gen::arbitrary<bool>();
  opts.keyframe_rows = *rc::gen::inRange<std::uint32_t>(1, 200);
  write_file(path, ex, events, opts);

  auto r = Reader::open(path);
  RC_ASSERT(r.has_value());
  RC_ASSERT(r->exchange() == ex);
  RC_ASSERT(r->symbol() == test_symbol());
  RC_ASSERT(r->event_count() == events.size());
  const auto back = read_all(*r);
  RC_ASSERT(back.has_value());
  RC_ASSERT(*back == events);

  // Each group's snapshot is the book replayed up to that group, and keys never decrease.
  tv::fmt::FlatBook replay;
  std::size_t next = 0;
  std::int64_t prev_end = std::numeric_limits<std::int64_t>::min();
  for (std::size_t g = 0; g < r->groups().size(); ++g) {
    const auto& info = r->groups()[g];
    RC_ASSERT(info.first_row == next);
    RC_ASSERT(info.start_key >= prev_end);
    prev_end = info.end_key;
    // The book before every group is the replayed book, built from its keyframe and diffs.
    tv::fmt::FlatBook snap;
    RC_ASSERT(r->book_before(g, snap).has_value());
    RC_ASSERT(snap == replay);
    // The keyframe is at or before this group, stores a full book, and is not too far back;
    // every group after it stores a diff.
    RC_ASSERT(info.keyframe <= g);
    tv::fmt::FlatBook full;
    tv::fmt::BookDiff diff;
    const auto kind = r->read_snapshot(g, full, diff);
    RC_ASSERT(kind.has_value());
    RC_ASSERT((*kind == tv::fmt::SnapshotKind::kFull) == (info.keyframe == g));
    if (*kind == tv::fmt::SnapshotKind::kFull) {
      // The writer skips encoding a full book when the diff is smaller than its level count,
      // which holds only because a full snapshot takes at least a byte per level.
      std::vector<std::uint8_t> raw;
      RC_ASSERT(r->read_chunk(g, tv::fmt::Chunk::kSnapshot, raw).has_value());
      RC_ASSERT(raw.size() >= full.bid_count() + full.ask_count());
    }
    RC_ASSERT(info.keyframe == g ||
              info.first_row - r->groups()[info.keyframe].first_row < opts.keyframe_rows);
    // With a tail, the same call also replays the group's leading events (up to the first
    // snapshot message, which a tail must not hold) in one merge.
    const std::size_t m = *rc::gen::inRange<std::size_t>(0, info.rows + 1);
    std::vector<tv::fmt::BookUpdate> tail;
    tv::fmt::FlatBook expected = replay;
    for (std::size_t i = 0; i < m; ++i) {
      const BookEvent& ev = events[next + i];
      if ((ev.flags & tv::flags::kSnapshot) != 0 && (ev.flags & tv::flags::kBatchStart) != 0) {
        break;
      }
      tail.push_back(
          {.price = ev.price.raw, .size = ev.size.raw, .side = ev.side, .flags = ev.flags});
      expected.apply_event(ev.side, ev.price.raw, ev.size.raw, ev.flags);
    }
    tv::fmt::FlatBook with_tail;
    RC_ASSERT(r->book_before(g, with_tail, tail).has_value());
    RC_ASSERT(with_tail == expected);
    for (std::size_t i = 0; i < info.rows; ++i, ++next) {
      const BookEvent& ev = events[next];
      replay.apply_event(ev.side, ev.price.raw, ev.size.raw, ev.flags);
    }
  }
}

RC_GTEST_PROP(File, RealisticStreamsRoundTrip, ()) {
  const auto ex = *rc::gen::elementOf(tv::kAllExchanges);
  check_round_trip(*tv::fmt::testing::realistic_stream(ex), ex);
}

RC_GTEST_PROP(File, ArbitraryStreamsRoundTrip, ()) {
  const auto ex = *rc::gen::elementOf(tv::kAllExchanges);
  check_round_trip(*tv::fmt::testing::arbitrary_stream(ex), ex);
}

// Every byte is covered by a magic, a CRC32C or the footer's own checks, so any flipped byte
// must surface as an error when the file is opened or read. Never a crash, never silent.
RC_GTEST_PROP(File, AnyFlippedByteIsDetected, ()) {
  const auto ex = *rc::gen::elementOf(tv::kAllExchanges);
  const auto events = *tv::fmt::testing::realistic_stream(ex);
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  write_file(path, ex, events, WriterOptions{.rows_per_group = 16});
  auto bytes = slurp(path);
  const auto pos = *rc::gen::inRange<std::size_t>(0, bytes.size());
  bytes[pos] ^= *rc::gen::inRange<std::uint8_t>(1, 255);
  spit(path, bytes);

  auto r = Reader::open(path);
  if (r) {
    RC_ASSERT(!read_all(*r).has_value());
  }
}

RC_GTEST_PROP(File, TruncatedFilesDoNotOpen, ()) {
  const auto events = *tv::fmt::testing::realistic_stream(Exchange::kKraken);
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  write_file(path, Exchange::kKraken, events, WriterOptions{.rows_per_group = 16});
  auto bytes = slurp(path);
  bytes.resize(*rc::gen::inRange<std::size_t>(0, bytes.size()));
  spit(path, bytes);
  RC_ASSERT(!Reader::open(path).has_value());
}

TEST(File, EmptyFileRoundTrips) {
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "empty.tvc";
  auto w = Writer::create(path, Exchange::kOkx, test_symbol());
  ASSERT_TRUE(w.has_value());
  ASSERT_TRUE(w->finish().has_value());
  auto r = Reader::open(path);
  ASSERT_TRUE(r.has_value()) << r.error().message();
  EXPECT_EQ(r->event_count(), 0U);
  EXPECT_TRUE(r->groups().empty());
}

TEST(File, RejectsOtherFeedsAndWritesAfterFinish) {
  const tv::testing::TempDir dir;
  auto w = Writer::create(dir.path() / "f.tvc", Exchange::kKraken, test_symbol());
  ASSERT_TRUE(w.has_value());
  BookEvent ev{.exchange = Exchange::kOkx, .symbol = test_symbol(), .price = {}, .size = {}};
  EXPECT_EQ(w->append(ev).error().kind, FormatError::Kind::kMixedFeed);
  ev.exchange = Exchange::kKraken;
  ev.symbol = tv::Symbol::make("ETH/USD").value();
  EXPECT_EQ(w->append(ev).error().kind, FormatError::Kind::kMixedFeed);
  ASSERT_TRUE(w->finish().has_value());
  EXPECT_EQ(w->finish().error().kind, FormatError::Kind::kClosed);
  ev.symbol = test_symbol();
  EXPECT_EQ(w->append(ev).error().kind, FormatError::Kind::kClosed);
}

TEST(File, UnfinishedWriterLeavesNoFile) {
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  {
    auto w = Writer::create(path, Exchange::kKraken, test_symbol());
    ASSERT_TRUE(w.has_value());
    ASSERT_TRUE(
        w
            ->append(BookEvent{
                .exchange = Exchange::kKraken, .symbol = test_symbol(), .price = {}, .size = {}})
            .has_value());
  }
  EXPECT_TRUE(std::filesystem::is_empty(dir.path()));
}

TEST(File, NotAColumnarFile) {
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "junk.tvc";
  spit(path, std::vector<std::uint8_t>(100, 0x42));
  EXPECT_EQ(Reader::open(path).error().kind, FormatError::Kind::kBadMagic);
  EXPECT_EQ(Reader::open(dir.path() / "missing.tvc").error().kind, FormatError::Kind::kIo);
}

TEST(File, GroupsCloseAtMessageEnds) {
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  auto w =
      Writer::create(path, Exchange::kKraken, test_symbol(), WriterOptions{.rows_per_group = 4});
  ASSERT_TRUE(w.has_value());
  // Messages of 3 events: a group reaches 4 rows mid-message and closes at its end (6 rows).
  for (int m = 0; m < 4; ++m) {
    for (int i = 0; i < 3; ++i) {
      const auto f = static_cast<std::uint8_t>((i == 0 ? tv::flags::kBatchStart : 0U) |
                                               (i == 2 ? tv::flags::kBatchEnd : 0U));
      ASSERT_TRUE(w->append(BookEvent{.exchange = Exchange::kKraken,
                                      .symbol = test_symbol(),
                                      .recv_ts_ns = m,
                                      .price = tv::Price{100 + i},
                                      .size = tv::Size{1},
                                      .flags = f})
                      .has_value());
    }
  }
  ASSERT_TRUE(w->finish().has_value());
  auto r = Reader::open(path);
  ASSERT_TRUE(r.has_value());
  ASSERT_EQ(r->groups().size(), 2U);
  EXPECT_EQ(r->groups()[0].rows, 6U);
  EXPECT_EQ(r->groups()[1].rows, 6U);
  EXPECT_EQ(r->groups()[1].start_key, 2);
}

}  // namespace
