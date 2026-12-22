#include "tv/format/flat_book.hpp"

#include "tv/book/order_book.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

namespace {

using tv::fmt::FlatBook;

struct Op {
  tv::Side side = tv::Side::kBid;
  std::int64_t price = 0;
  std::int64_t size = 0;
  std::uint8_t flags = 0;
};

rc::Gen<std::vector<Op>> ops_gen() {
  // A narrow price range forces updates, deletes and re-inserts of the same levels, and a
  // wide one exercises the binary-search path.
  return rc::gen::container<std::vector<Op>>(rc::gen::exec([] {
    const bool wide = *rc::gen::arbitrary<bool>();
    Op op;
    op.side = *rc::gen::element(tv::Side::kBid, tv::Side::kAsk);
    op.price = wide ? *rc::gen::inRange<std::int64_t>(-1'000'000, 1'000'000)
                    : *rc::gen::inRange<std::int64_t>(0, 40);
    op.size =
        *rc::gen::oneOf(rc::gen::just(std::int64_t{0}), rc::gen::inRange<std::int64_t>(-5, 1'000));
    op.flags = *rc::gen::weightedOneOf<std::uint8_t>(
        {{30, rc::gen::just(std::uint8_t{0})},
         {1, rc::gen::just(
                 static_cast<std::uint8_t>(tv::flags::kSnapshot | tv::flags::kBatchStart))}});
    return op;
  }));
}

RC_GTEST_PROP(FlatBook, MatchesOrderBook, ()) {
  const auto ops = *ops_gen();
  FlatBook flat;
  tv::OrderBook ref;
  for (const Op& op : ops) {
    flat.apply_event(op.side, op.price, op.size, op.flags);
    if ((op.flags & tv::flags::kSnapshot) != 0) {
      ref.clear();
    }
    ref.apply(op.side, tv::Price{op.price}, tv::Size{op.size});
  }
  RC_ASSERT(flat.valid());
  RC_ASSERT(flat.to_order_book() == ref);
}

// The batch path must equal the one-at-a-time path, from any starting book, including runs
// with snapshot clears in the middle.
RC_GTEST_PROP(FlatBook, ApplyEventsEqualsSequentialApply, ()) {
  const auto before = *ops_gen();
  const auto run = *ops_gen();
  FlatBook seq;
  for (const Op& op : before) {
    seq.apply_event(op.side, op.price, op.size, op.flags);
  }
  FlatBook batch = seq;
  std::vector<tv::fmt::BookUpdate> updates;
  for (const Op& op : run) {
    seq.apply_event(op.side, op.price, op.size, op.flags);
    updates.push_back(tv::fmt::BookUpdate{
        .price = op.price, .size = op.size, .side = op.side, .flags = op.flags});
  }
  batch.apply_events(updates);
  RC_ASSERT(batch.valid());
  RC_ASSERT(batch == seq);
}

// Collapsing runs of events into diffs and applying the diffs together equals applying every
// event in turn, from any starting book.
RC_GTEST_PROP(FlatBook, DiffsEqualSequentialApply, ()) {
  const auto start = *ops_gen();
  FlatBook seq;
  for (const Op& op : start) {
    seq.apply_event(op.side, op.price, op.size, op.flags);
  }
  FlatBook via_diffs = seq;
  const auto n_runs = *rc::gen::inRange<std::size_t>(0, 20);
  std::vector<tv::fmt::BookDiff> diffs(n_runs);
  for (auto& d : diffs) {
    std::vector<tv::fmt::BookUpdate> updates;
    for (const Op& op : *ops_gen()) {
      // Diffs never contain a snapshot clear.
      seq.apply_event(op.side, op.price, op.size, 0);
      updates.push_back(
          tv::fmt::BookUpdate{.price = op.price, .size = op.size, .side = op.side, .flags = 0});
    }
    tv::fmt::collapse(updates, d);
  }
  via_diffs.apply_diffs(diffs);
  RC_ASSERT(via_diffs.valid());
  RC_ASSERT(via_diffs == seq);
  // Again on the same book (its scratch buffers now hold the first call's data), with diffs
  // that touch at most one side.
  std::vector<tv::fmt::BookDiff> more(*rc::gen::inRange<std::size_t>(0, 4));
  const auto only = *rc::gen::element(tv::Side::kBid, tv::Side::kAsk);
  for (auto& d : more) {
    std::vector<tv::fmt::BookUpdate> updates;
    for (const Op& op : *ops_gen()) {
      seq.apply_event(only, op.price, op.size, 0);
      updates.push_back(
          tv::fmt::BookUpdate{.price = op.price, .size = op.size, .side = only, .flags = 0});
    }
    tv::fmt::collapse(updates, d);
  }
  via_diffs.apply_diffs(more);
  RC_ASSERT(via_diffs.valid());
  RC_ASSERT(via_diffs == seq);
}

TEST(FlatBook, BestLevelsAreAtIndexZero) {
  FlatBook b;
  b.apply(tv::Side::kBid, 100, 1);
  b.apply(tv::Side::kBid, 102, 2);
  b.apply(tv::Side::kBid, 101, 3);
  b.apply(tv::Side::kAsk, 105, 4);
  b.apply(tv::Side::kAsk, 103, 5);
  ASSERT_EQ(b.bid_count(), 3U);
  EXPECT_EQ(b.bid(0).price, 102);
  EXPECT_EQ(b.bid(2).price, 100);
  EXPECT_EQ(b.ask(0).price, 103);
  b.apply(tv::Side::kBid, 102, 0);
  EXPECT_EQ(b.bid(0).price, 101);
  EXPECT_TRUE(b.valid());
}

TEST(FlatBook, DeepInsertUsesBinarySearch) {
  FlatBook b;
  for (std::int64_t p = 0; p < 100; p += 2) {
    b.apply(tv::Side::kAsk, p, 1);
  }
  b.apply(tv::Side::kAsk, 91, 7);  // deep: worse than the 8 best asks
  b.apply(tv::Side::kAsk, 90, 0);  // deep delete
  b.apply(tv::Side::kAsk, 3, 9);   // near the top
  EXPECT_TRUE(b.valid());
  EXPECT_EQ(b.ask_count(), 51U);
  EXPECT_EQ(b.ask(0).price, 0);
  EXPECT_EQ(b.ask(2).price, 3);
}

}  // namespace
