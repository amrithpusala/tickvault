#include "tv/format/column.hpp"

#include "tv/format/block.hpp"
#include "tv/format/varint.hpp"
#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <span>
#include <utility>
#include <vector>

namespace {

using tv::fmt::ByteReader;
using tv::fmt::ColumnError;
using tv::fmt::IntContext;
using tv::fmt::IntEncoding;

constexpr std::array kEncodings = {IntEncoding::kPlain, IntEncoding::kDelta,
                                   IntEncoding::kDeltaOfDelta, IntEncoding::kDeltaByKey};

// Values that mix extremes with realistic clustered data, so wrapping and scaling both run.
rc::Gen<std::vector<std::int64_t>> values_gen() {
  return rc::gen::oneOf(
      rc::gen::arbitrary<std::vector<std::int64_t>>(),
      rc::gen::container<std::vector<std::int64_t>>(rc::gen::element(
          std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::max(),
          std::int64_t{0}, std::int64_t{-1}, std::int64_t{1})),
      rc::gen::map(rc::gen::pair(rc::gen::inRange<std::int64_t>(1, 1'000'000),
                                 rc::gen::container<std::vector<std::int64_t>>(
                                     rc::gen::inRange<std::int64_t>(-50, 50))),
                   [](const std::pair<std::int64_t, std::vector<std::int64_t>>& p) {
                     // A tick-quantized walk, like a price or timestamp column.
                     std::vector<std::int64_t> v;
                     std::int64_t x = 1'700'000'000'000'000'000;
                     for (const std::int64_t step : p.second) {
                       x += step * p.first;
                       v.push_back(x);
                     }
                     return v;
                   }));
}

struct Encoded {
  std::vector<std::uint8_t> bytes;
  std::vector<std::uint8_t> keys;
  std::vector<std::int64_t> reference;
};

TEST(Varint, ZigzagExtremes) {
  for (const std::int64_t v :
       {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}, std::int64_t{0},
        std::int64_t{1}, std::numeric_limits<std::int64_t>::max()}) {
    EXPECT_EQ(tv::fmt::unzigzag(tv::fmt::zigzag(v)), v);
  }
  EXPECT_EQ(tv::fmt::zigzag(0), 0U);
  EXPECT_EQ(tv::fmt::zigzag(-1), 1U);
  EXPECT_EQ(tv::fmt::zigzag(1), 2U);
}

RC_GTEST_PROP(Varint, RoundTrips, (std::uint64_t u, std::int64_t s, std::uint32_t f)) {
  std::vector<std::uint8_t> out;
  tv::fmt::put_varint(out, u);
  tv::fmt::put_svarint(out, s);
  tv::fmt::put_fixed(out, f);
  ByteReader r(out);
  RC_ASSERT(r.varint().value() == u);
  RC_ASSERT(r.svarint().value() == s);
  RC_ASSERT(r.fixed<std::uint32_t>().value() == f);
  RC_ASSERT(r.done());
}

TEST(Varint, RejectsOverlongAndTruncated) {
  // 11 continuation bytes never terminate within a u64.
  const std::vector<std::uint8_t> overlong(11, 0xFF);
  EXPECT_FALSE(ByteReader(overlong).varint().has_value());
  // 10th byte with more than the top bit set overflows.
  std::vector<std::uint8_t> overflow(9, 0xFF);
  overflow.push_back(0x02);
  EXPECT_FALSE(ByteReader(overflow).varint().has_value());
  const std::vector<std::uint8_t> truncated = {0x80};
  EXPECT_FALSE(ByteReader(truncated).varint().has_value());
}

RC_GTEST_PROP(IntColumn, RoundTripsEveryEncoding, ()) {
  const auto values = *values_gen();
  const auto enc = *rc::gen::elementOf(kEncodings);
  const bool relative = *rc::gen::arbitrary<bool>();
  const bool stream = *rc::gen::arbitrary<bool>();
  Encoded e;
  e.keys = *rc::gen::container<std::vector<std::uint8_t>>(values.size(),
                                                          rc::gen::inRange<std::uint8_t>(0, 2));
  e.reference = *rc::gen::container<std::vector<std::int64_t>>(values.size(),
                                                               rc::gen::arbitrary<std::int64_t>());
  const IntContext ctx{.keys = e.keys, .reference = e.reference};
  tv::fmt::encode_ints(values, enc, relative, ctx, e.bytes, stream);
  RC_ASSERT(tv::fmt::peek_encoding(e.bytes) == enc);
  RC_ASSERT(tv::fmt::peek_stream(e.bytes) == stream);

  std::vector<std::int64_t> back;
  const auto r = tv::fmt::decode_ints(e.bytes, values.size(), ctx, back);
  RC_ASSERT(r.has_value());
  RC_ASSERT(back == values);
}

RC_GTEST_PROP(IntColumn, TruncationIsAnErrorNotACrash, ()) {
  const auto values = *rc::gen::nonEmpty(values_gen());
  const auto enc =
      *rc::gen::element(IntEncoding::kPlain, IntEncoding::kDelta, IntEncoding::kDeltaOfDelta);
  std::vector<std::uint8_t> bytes;
  tv::fmt::encode_ints(values, enc, false, {}, bytes, *rc::gen::arbitrary<bool>());
  const auto cut = *rc::gen::inRange<std::size_t>(0, bytes.size());
  std::vector<std::int64_t> back;
  const auto r = tv::fmt::decode_ints(std::span(bytes).first(cut), values.size(), {}, back);
  RC_ASSERT(!r.has_value());
}

RC_GTEST_PROP(IntColumn, ArbitraryBytesNeverCrash,
              (const std::vector<std::uint8_t>& bytes, std::uint16_t count)) {
  const std::vector<std::uint8_t> keys(count, 0);
  const std::vector<std::int64_t> ref(count, 0);
  std::vector<std::int64_t> back;
  // Either outcome is fine; reading out of bounds (caught by ASan) is not.
  static_cast<void>(tv::fmt::decode_ints(bytes, count, {.keys = keys, .reference = ref}, back));
}

// Every stream byte length (0-8) at every position relative to the end of the data, so both
// the 8-byte-load fast path and the byte-wise tail decode each length.
TEST(IntColumn, StreamRoundTripsEveryLength) {
  std::mt19937_64 rng(1);  // NOLINT(cert-msc32-c,cert-msc51-cpp,bugprone-random-generator-seed)
  for (unsigned len = 0; len <= 8; ++len) {
    for (const std::size_t n : {std::size_t{1}, std::size_t{2}, std::size_t{9}, std::size_t{300}}) {
      std::vector<std::int64_t> values(n);
      for (std::int64_t& v : values) {
        // A zigzag value of exactly `len` bytes: top byte nonzero.
        std::uint64_t z = 0;
        if (len > 0) {
          const std::uint64_t top = std::uint64_t{1} << (8U * (len - 1));
          const std::uint64_t mask = len == 8 ? ~std::uint64_t{0} : (top << 8U) - 1U;
          z = (rng() & mask) | top;
        }
        v = tv::fmt::unzigzag(z);
      }
      std::vector<std::uint8_t> bytes;
      tv::fmt::encode_ints(values, IntEncoding::kPlain, false, {}, bytes, true);
      std::vector<std::int64_t> back;
      ASSERT_TRUE(tv::fmt::decode_ints(bytes, n, {}, back).has_value()) << len << " " << n;
      ASSERT_EQ(back, values) << "len=" << len << " n=" << n;
    }
  }
}

TEST(IntColumn, ScalesByGcd) {
  // Microsecond timestamps in ns: deltas are multiples of 1000 and encode in one byte each.
  std::vector<std::int64_t> ts;
  ts.reserve(100);
  for (std::int64_t i = 0; i < 100; ++i) {
    ts.push_back(1'766'000'000'000'000'000 + (i * 7000));
  }
  std::vector<std::uint8_t> bytes;
  tv::fmt::encode_ints(ts, IntEncoding::kDelta, false, {}, bytes);
  // header + scale varint + first value (multiple of 1000, ~9 bytes) + 99 one-byte deltas
  EXPECT_LT(bytes.size(), 2U + 2U + 9U + 99U + 1U);
}

TEST(IntColumn, MissingContextIsAnError) {
  const std::vector<std::int64_t> v = {1, 2, 3};
  const std::vector<std::uint8_t> keys = {0, 1, 0};
  std::vector<std::uint8_t> bytes;
  tv::fmt::encode_ints(v, IntEncoding::kDeltaByKey, false, {.keys = keys, .reference = {}}, bytes);
  std::vector<std::int64_t> back;
  EXPECT_EQ(tv::fmt::decode_ints(bytes, v.size(), {}, back).error(), ColumnError::kEncoding);
}

TEST(IntColumn, TrailingBytesAreAnError) {
  const std::vector<std::int64_t> v = {5, 6};
  std::vector<std::uint8_t> bytes;
  tv::fmt::encode_ints(v, IntEncoding::kPlain, false, {}, bytes);
  bytes.push_back(0);
  std::vector<std::int64_t> back;
  EXPECT_EQ(tv::fmt::decode_ints(bytes, v.size(), {}, back).error(), ColumnError::kTrailing);
}

RC_GTEST_PROP(Block, RoundTrips, (const std::vector<std::uint8_t>& raw)) {
  tv::fmt::Compressor c(3);
  tv::fmt::Decompressor d;
  std::vector<std::uint8_t> z;
  RC_ASSERT(c.compress(raw, z).has_value());
  std::vector<std::uint8_t> back;
  RC_ASSERT(d.decompress(z, raw.size(), back).has_value());
  RC_ASSERT(back == raw);
}

TEST(Block, WrongSizeAndGarbageAreErrors) {
  tv::fmt::Compressor c(3);
  tv::fmt::Decompressor d;
  const std::vector<std::uint8_t> raw(1000, 7);
  std::vector<std::uint8_t> z;
  ASSERT_TRUE(c.compress(raw, z).has_value());
  std::vector<std::uint8_t> back;
  EXPECT_EQ(d.decompress(z, raw.size() + 1, back).error(), ColumnError::kSize);
  const std::vector<std::uint8_t> garbage = {1, 2, 3, 4, 5, 6, 7, 8};
  EXPECT_FALSE(d.decompress(garbage, 8, back).has_value());
  EXPECT_EQ(d.decompress(z, tv::fmt::kMaxChunkRawSize + 1, back).error(), ColumnError::kSize);
}

RC_GTEST_PROP(Block, CorruptFramesNeverCrash, (std::size_t pos, std::uint8_t flip)) {
  tv::fmt::Compressor c(3);
  tv::fmt::Decompressor d;
  std::vector<std::uint8_t> raw(4096);
  for (std::size_t i = 0; i < raw.size(); ++i) {
    raw[i] = static_cast<std::uint8_t>((i * 31U) % 251U);
  }
  std::vector<std::uint8_t> z;
  RC_ASSERT(c.compress(raw, z).has_value());
  z[pos % z.size()] ^= static_cast<std::uint8_t>(flip | 1U);
  std::vector<std::uint8_t> back;
  const auto r = d.decompress(z, raw.size(), back);
  // zstd's frame checksum is off, so a flip may decode to different bytes; that is what the
  // per-chunk CRC32C in the file index is for. It must never crash.
  RC_ASSERT(!r.has_value() || back.size() == raw.size());
}

}  // namespace
