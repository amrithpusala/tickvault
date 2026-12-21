#include "tv/recorder/raw_block.hpp"

#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace tv {
namespace {

TEST(RawBlock, RoundTripAndReset) {
  RawBlockBuilder b;
  EXPECT_TRUE(b.empty());
  b.add(1, R"({"channel":"book"})");
  b.add(2, "");
  b.add(3, std::string(5000, 'a'));
  EXPECT_EQ(b.frames(), 3U);
  const auto payload = b.finish();
  ASSERT_TRUE(payload.has_value());
  EXPECT_TRUE(b.empty());
  EXPECT_EQ(b.raw_bytes(), 0U);
  // Highly repetitive input should compress well.
  EXPECT_LT(payload->size(), 300U);

  const auto frames = decode_raw_block(*payload);
  ASSERT_TRUE(frames.has_value());
  ASSERT_EQ(frames->size(), 3U);
  EXPECT_EQ((*frames)[0], (RawFrame{.recv_ts_ns = 1, .data = R"({"channel":"book"})"}));
  EXPECT_EQ((*frames)[1].data, "");
  EXPECT_EQ((*frames)[2].data, std::string(5000, 'a'));
}

TEST(RawBlock, RejectsCorruption) {
  RawBlockBuilder b;
  b.add(42, "hello world");
  const auto good = b.finish().value();

  auto bad = good;
  bad[0] = 9;
  EXPECT_EQ(decode_raw_block(bad).error(), RawBlockError::kVersion);
  bad = good;
  bad[1] = 7;  // frame count no longer matches
  EXPECT_FALSE(decode_raw_block(bad).has_value());
  bad = good;
  bad.pop_back();
  EXPECT_FALSE(decode_raw_block(bad).has_value());
  EXPECT_EQ(decode_raw_block(std::vector<std::uint8_t>{1, 2}).error(), RawBlockError::kMalformed);
}

RC_GTEST_PROP(RawBlockProp, RoundTrip,
              (const std::vector<std::pair<std::int64_t, std::string>>& input)) {
  RawBlockBuilder b;
  std::vector<RawFrame> expected;
  for (const auto& [ts, data] : input) {
    b.add(ts, data);
    expected.push_back(RawFrame{.recv_ts_ns = ts, .data = data});
  }
  const auto payload = b.finish();
  RC_ASSERT(payload.has_value());
  const auto frames = decode_raw_block(*payload);
  RC_ASSERT(frames.has_value());
  RC_ASSERT(*frames == expected);
}

RC_GTEST_PROP(RawBlockProp, ArbitraryBytesNeverCrash, (const std::vector<std::uint8_t>& bytes)) {
  (void)decode_raw_block(bytes);
}

}  // namespace
}  // namespace tv
