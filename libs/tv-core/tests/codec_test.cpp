#include "tv/core/codec.hpp"

#include "tv/core/event.hpp"
#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace rc {

template <>
struct Arbitrary<tv::Symbol> {
  static Gen<tv::Symbol> arbitrary() {
    static const std::string kAlphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-/_";
    return gen::map(
        gen::container<std::string>(*gen::inRange<std::size_t>(1, 17), gen::elementOf(kAlphabet)),
        [](const std::string& s) { return tv::Symbol::make(s).value(); });
  }
};

template <>
struct Arbitrary<tv::Seq> {
  static Gen<tv::Seq> arbitrary() {
    return gen::oneOf(
        gen::just(tv::Seq{tv::SeqNone{}}),
        gen::map(gen::arbitrary<std::uint32_t>(),
                 [](std::uint32_t c) { return tv::Seq{tv::SeqChecksum{c}}; }),
        gen::map(gen::arbitrary<std::uint64_t>(),
                 [](std::uint64_t n) { return tv::Seq{tv::SeqCounter{n}}; }),
        gen::map(gen::pair(gen::arbitrary<std::int64_t>(), gen::arbitrary<std::int64_t>()),
                 [](const std::pair<std::int64_t, std::int64_t>& p) {
                   return tv::Seq{tv::SeqLinked{p.first, p.second}};
                 }));
  }
};

template <>
struct Arbitrary<tv::BookEvent> {
  static Gen<tv::BookEvent> arbitrary() {
    return gen::exec([] {
      tv::BookEvent ev;
      ev.exchange = *gen::elementOf(tv::kAllExchanges);
      ev.symbol = *gen::arbitrary<tv::Symbol>();
      ev.exchange_ts_ns = *gen::arbitrary<std::int64_t>();
      ev.recv_ts_ns = *gen::arbitrary<std::int64_t>();
      ev.side = *gen::element(tv::Side::kBid, tv::Side::kAsk);
      ev.price = tv::Price{*gen::arbitrary<std::int64_t>()};
      ev.size = tv::Size{*gen::arbitrary<std::int64_t>()};
      ev.flags = *gen::inRange<std::uint8_t>(0, tv::flags::kAll + 1);
      ev.seq = *gen::arbitrary<tv::Seq>();
      return ev;
    });
  }
};

}  // namespace rc

namespace tv {
namespace {

std::vector<std::uint8_t> encoded(const BookEvent& ev) {
  std::vector<std::uint8_t> buf;
  encode(ev, buf);
  return buf;
}

TEST(Codec, KnownEventRoundTrip) {
  BookEvent ev;
  ev.exchange = Exchange::kOkx;
  ev.symbol = Symbol::make("BTC-USDT").value();
  ev.exchange_ts_ns = 1'597'026'383'085'000'000;
  ev.recv_ts_ns = 1'597'026'383'090'000'000;
  ev.side = Side::kAsk;
  ev.price = Price::parse("8476.98").value();
  ev.size = Size::parse("415").value();
  ev.flags = flags::kSnapshot | flags::kBatchStart;
  ev.seq = SeqLinked{-1, 123456};

  const auto buf = encoded(ev);
  EXPECT_EQ(buf.size(), 5U + 8U + 32U + 1U + 16U);
  EXPECT_EQ(buf[0], kCodecVersion);
  EXPECT_EQ(decode(buf), ev);
}

TEST(Codec, RejectsBadHeaderFields) {
  BookEvent ev;
  ev.symbol = Symbol::make("ETH/USD").value();
  const auto good = encoded(ev);

  auto bad = good;
  bad[0] = 9;
  EXPECT_EQ(decode(bad).error(), DecodeError::kVersion);
  bad = good;
  bad[1] = 0;
  EXPECT_EQ(decode(bad).error(), DecodeError::kExchange);
  bad = good;
  bad[2] = 7;
  EXPECT_EQ(decode(bad).error(), DecodeError::kSide);
  bad = good;
  bad[3] = 0x80;
  EXPECT_EQ(decode(bad).error(), DecodeError::kFlags);
  bad = good;
  bad[5] = ' ';
  EXPECT_EQ(decode(bad).error(), DecodeError::kSymbol);
  bad = good;
  bad.back() = 4;
  EXPECT_EQ(decode(bad).error(), DecodeError::kSeqTag);
  EXPECT_EQ(decode(std::span<const std::uint8_t>{}).error(), DecodeError::kTruncated);
}

RC_GTEST_PROP(CodecProp, RoundTrip, (const BookEvent& ev)) {
  const auto buf = encoded(ev);
  RC_ASSERT(buf.size() <= kMaxEncodedLen);
  const auto back = decode(buf);
  RC_ASSERT(back.has_value());
  RC_ASSERT(*back == ev);
}

RC_GTEST_PROP(CodecProp, EveryStrictPrefixFails, (const BookEvent& ev)) {
  const auto buf = encoded(ev);
  const std::span<const std::uint8_t> all(buf);
  for (std::size_t n = 0; n < buf.size(); ++n) {
    RC_ASSERT(!decode(all.first(n)).has_value());
  }
}

RC_GTEST_PROP(CodecProp, TrailingBytesRejected, (const BookEvent& ev)) {
  auto buf = encoded(ev);
  const auto extra = *rc::gen::nonEmpty<std::vector<std::uint8_t>>();
  buf.insert(buf.end(), extra.begin(), extra.end());
  const auto r = decode(buf);
  RC_ASSERT(!r.has_value());
  RC_ASSERT(r.error() == DecodeError::kTrailing);
}

RC_GTEST_PROP(CodecProp, ArbitraryBytesNeverCrash, (const std::vector<std::uint8_t>& bytes)) {
  (void)decode(bytes);
}

}  // namespace
}  // namespace tv
