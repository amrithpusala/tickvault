#include "tv/format/scan.hpp"

#include "event_gen.hpp"
#include "tv/core/event.hpp"
#include "tv/format/file.hpp"
#include "tv/testing/rapidcheck.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <numeric>
#include <vector>

namespace {

using tv::BookEvent;
using tv::fmt::GroupColumns;
using tv::fmt::Reader;
using tv::fmt::Writer;
using tv::fmt::WriterOptions;
namespace cols = tv::fmt::cols;

constexpr unsigned kMask = cols::kRecvTs | cols::kPrice | cols::kSize;

void write_file(const std::filesystem::path& p, tv::Exchange ex,
                const std::vector<BookEvent>& events) {
  auto w =
      Writer::create(p, ex, tv::fmt::testing::test_symbol(), WriterOptions{.rows_per_group = 8});
  RC_ASSERT(w.has_value());
  for (const BookEvent& ev : events) {
    RC_ASSERT(w->append(ev).has_value());
  }
  RC_ASSERT(w->finish().has_value());
}

struct Seen {
  std::size_t group = 0;
  std::vector<std::int64_t> recv_ts;
  std::vector<std::int64_t> price;
  std::vector<std::int64_t> size;
  friend bool operator==(const Seen&, const Seen&) = default;
};

// Any thread count visits each requested group exactly once, with the columns a plain
// read_columns returns, and worker indices stay below scan_workers().
RC_GTEST_PROP(Scan, EveryThreadCountMatchesSequentialReads, ()) {
  const auto ex = *rc::gen::elementOf(tv::kAllExchanges);
  const auto events = *tv::fmt::testing::realistic_stream(ex);
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  write_file(path, ex, events);
  auto r = Reader::open(path);
  RC_ASSERT(r.has_value());
  // Any list of groups, in any order (a group listed twice is visited twice).
  std::vector<std::size_t> groups;
  if (!r->groups().empty()) {
    groups = *rc::gen::container<std::vector<std::size_t>>(
        rc::gen::inRange<std::size_t>(0, r->groups().size()));
  }

  std::vector<Seen> want;
  GroupColumns c;
  for (const std::size_t g : groups) {
    RC_ASSERT(r->read_columns(g, kMask, c).has_value());
    want.push_back(Seen{.group = g, .recv_ts = c.recv_ts, .price = c.price, .size = c.size});
  }
  std::ranges::sort(want, {}, &Seen::group);

  const auto threads = *rc::gen::inRange<unsigned>(0, 9);
  const unsigned workers = tv::fmt::scan_workers(groups.size(), threads);
  std::mutex mu;
  std::vector<Seen> got;
  bool worker_ok = true;
  const auto res = tv::fmt::for_each_group(
      *r, groups, kMask, threads, [&](unsigned worker, std::size_t g, const GroupColumns& gc) {
        const std::scoped_lock lock(mu);
        worker_ok = worker_ok && worker < workers;
        got.push_back(Seen{.group = g, .recv_ts = gc.recv_ts, .price = gc.price, .size = gc.size});
      });
  RC_ASSERT(res.has_value());
  RC_ASSERT(worker_ok);
  std::ranges::sort(got, {}, &Seen::group);
  RC_ASSERT(got == want);
}

TEST(Scan, CorruptChunkIsReported) {
  const tv::testing::TempDir dir;
  const auto path = dir.path() / "f.tvc";
  std::vector<BookEvent> events;
  for (int i = 0; i < 200; ++i) {
    BookEvent ev{.exchange = tv::Exchange::kKraken,
                 .symbol = tv::fmt::testing::test_symbol(),
                 .price = tv::Price{.raw = 1000 + (i % 7)},
                 .size = tv::Size{.raw = i}};
    ev.recv_ts_ns = 1'000 + i;
    ev.flags = tv::flags::kBatchStart | tv::flags::kBatchEnd;
    events.push_back(ev);
  }
  {
    auto w = Writer::create(path, tv::Exchange::kKraken, tv::fmt::testing::test_symbol(),
                            WriterOptions{.rows_per_group = 8});
    ASSERT_TRUE(w.has_value());
    for (const BookEvent& ev : events) {
      ASSERT_TRUE(w->append(ev).has_value());
    }
    ASSERT_TRUE(w->finish().has_value());
  }
  std::size_t offset = 0;
  std::vector<std::size_t> groups;
  {
    auto r = Reader::open(path);
    ASSERT_TRUE(r.has_value());
    ASSERT_GT(r->groups().size(), 4U);
    offset = r->groups()[3].chunks[static_cast<std::size_t>(tv::fmt::Chunk::kPrice)].offset;
    groups.resize(r->groups().size());
    std::ranges::iota(groups, std::size_t{0});
  }
  {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(static_cast<std::streamoff>(offset));
    f.put('\x5a');
  }
  auto r = Reader::open(path);
  ASSERT_TRUE(r.has_value());
  for (const unsigned threads : {1U, 4U}) {
    const auto res = tv::fmt::for_each_group(
        *r, groups, kMask, threads,
        [](unsigned /*w*/, std::size_t /*g*/, const GroupColumns& /*c*/) {});
    ASSERT_FALSE(res.has_value());
    EXPECT_EQ(res.error().kind, tv::fmt::FormatError::Kind::kChecksum);
  }
}

}  // namespace
