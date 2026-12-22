#include "tv/format/reconstruct.hpp"

#include "event_gen.hpp"
#include "tv/core/event.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/testing/rapidcheck.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace {

using tv::BookEvent;
using tv::fmt::FlatBook;

// The definition, applied naively: every event whose running-max recv_ts is <= t.
std::pair<FlatBook, std::uint64_t> naive_book_at(const std::vector<BookEvent>& events,
                                                 std::int64_t t) {
  FlatBook b;
  std::int64_t running = std::numeric_limits<std::int64_t>::min();
  std::uint64_t n = 0;
  for (const BookEvent& ev : events) {
    running = std::max(running, ev.recv_ts_ns);
    if (running > t) {
      break;
    }
    b.apply_event(ev.side, ev.price.raw, ev.size.raw, ev.flags);
    ++n;
  }
  return {b, n};
}

RC_GTEST_PROP(Reconstruct, MatchesNaiveReplay, ()) {
  const auto ex = *rc::gen::elementOf(tv::kAllExchanges);
  const auto events = *tv::fmt::testing::realistic_stream(ex);
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  {
    auto w = tv::fmt::Writer::create(
        path, ex, tv::fmt::testing::test_symbol(),
        tv::fmt::WriterOptions{.rows_per_group = *rc::gen::inRange<std::uint32_t>(1, 40),
                               .snapshot_depth = *rc::gen::inRange<std::uint32_t>(1, 10),
                               .keyframe_rows = *rc::gen::inRange<std::uint32_t>(1, 150)});
    RC_ASSERT(w.has_value());
    for (const BookEvent& ev : events) {
      RC_ASSERT(w->append(ev).has_value());
    }
    RC_ASSERT(w->finish().has_value());
  }
  auto r = tv::fmt::Reader::open(path);
  RC_ASSERT(r.has_value());
  tv::fmt::Reconstructor rec(*r);

  // Probe at, just before and just after event times, plus the extremes.
  std::vector<std::int64_t> probes = {std::numeric_limits<std::int64_t>::min(),
                                      std::numeric_limits<std::int64_t>::max()};
  for (int k = 0; k < 20 && !events.empty(); ++k) {
    const auto& ev = *rc::gen::elementOf(events);
    probes.push_back(ev.recv_ts_ns + *rc::gen::inRange<std::int64_t>(-1, 2));
  }
  FlatBook got;
  for (const std::int64_t t : probes) {
    // Full depth, and a depth that sometimes fits in the top-of-book snapshot and sometimes
    // forces the keyframe path.
    for (const std::size_t depth : {std::size_t{0}, *rc::gen::inRange<std::size_t>(1, 15)}) {
      const auto info = rec.book_at(t, got, depth);
      RC_ASSERT(info.has_value());
      auto [want, n] = naive_book_at(events, t);
      if (depth > 0) {
        want.truncate(depth);
      }
      RC_ASSERT(got == want);
      RC_ASSERT(info->events_applied == n);
    }
  }
}

TEST(Reconstruct, EmptyFileGivesEmptyBook) {
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  auto w = tv::fmt::Writer::create(path, tv::Exchange::kKraken, tv::fmt::testing::test_symbol());
  ASSERT_TRUE(w.has_value());
  ASSERT_TRUE(w->finish().has_value());
  auto r = tv::fmt::Reader::open(path);
  ASSERT_TRUE(r.has_value());
  tv::fmt::Reconstructor rec(*r);
  FlatBook b;
  b.apply(tv::Side::kBid, 1, 1);
  const auto info = rec.book_at(0, b);
  ASSERT_TRUE(info.has_value());
  EXPECT_FALSE(info->group.has_value());
  EXPECT_TRUE(b.empty());
}

}  // namespace
