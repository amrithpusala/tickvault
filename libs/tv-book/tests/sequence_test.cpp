#include "tv/book/sequence.hpp"

#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <cstdint>

namespace tv {
namespace {

TEST(LinkedSeq, OkxDocExample) {
  // OKX docs: snapshot, normal update, keepalive, sequence reset, normal update.
  LinkedSeq s;
  EXPECT_TRUE(s.check(true, -1, 10));
  EXPECT_TRUE(s.check(false, 10, 15));
  EXPECT_TRUE(s.check(false, 15, 15));
  EXPECT_TRUE(s.check(false, 15, 3));
  EXPECT_TRUE(s.check(false, 3, 5));
}

TEST(LinkedSeq, GapDetected) {
  LinkedSeq s;
  ASSERT_TRUE(s.check(true, -1, 10));
  ASSERT_TRUE(s.check(false, 10, 12));
  EXPECT_EQ(s.check(false, 13, 14).error(),
            (SeqGap{.kind = SeqGap::Kind::kLinked, .expected = 12, .got = 13}));
}

TEST(LinkedSeq, UpdateBeforeSnapshotIsGap) {
  LinkedSeq s;
  EXPECT_EQ(s.check(false, 1, 2).error().kind, SeqGap::Kind::kNoSnapshot);
  ASSERT_TRUE(s.check(true, -1, 7));
  s.reset();
  EXPECT_EQ(s.check(false, 7, 8).error().kind, SeqGap::Kind::kNoSnapshot);
}

TEST(LinkedSeq, NewSnapshotRestartsChain) {
  LinkedSeq s;
  ASSERT_TRUE(s.check(true, -1, 10));
  ASSERT_TRUE(s.check(true, -1, 500));
  EXPECT_TRUE(s.check(false, 500, 501));
}

TEST(CounterSeq, Increments) {
  CounterSeq c;
  for (std::uint64_t n = 5; n < 100; ++n) {
    EXPECT_TRUE(c.check(n));
  }
}

TEST(CounterSeq, Gaps) {
  CounterSeq c;
  ASSERT_TRUE(c.check(0));
  ASSERT_TRUE(c.check(1));
  EXPECT_EQ(c.check(3).error(), (SeqGap{.kind = SeqGap::Kind::kCounter, .expected = 2, .got = 3}));
  EXPECT_TRUE(c.check(4));   // follows the new value after a gap
  EXPECT_FALSE(c.check(4));  // repeat
  EXPECT_FALSE(c.check(2));  // backwards
}

// Any chain built by linking each message to the previous one passes; breaking one link fails.
RC_GTEST_PROP(LinkedSeqProp, ChainsLinkAndBreaksAreCaught, ()) {
  const auto ids =
      *rc::gen::container<std::vector<std::int64_t>>(rc::gen::inRange<std::int64_t>(0, 1'000'000));
  LinkedSeq s;
  std::int64_t last = *rc::gen::inRange<std::int64_t>(0, 1'000'000);
  RC_ASSERT(s.check(true, -1, last).has_value());
  for (const std::int64_t id : ids) {
    RC_ASSERT(s.check(false, last, id).has_value());
    last = id;
  }
  RC_ASSERT(!s.check(false, last + 1, last + 2).has_value());
}

}  // namespace
}  // namespace tv
