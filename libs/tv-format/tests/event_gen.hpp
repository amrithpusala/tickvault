// RapidCheck generators for event streams of one feed, shared by the tv-format tests.
#pragma once

#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/testing/rapidcheck.hpp"

#include <cstdint>
#include <vector>

namespace tv::fmt::testing {

inline const Symbol& test_symbol() {
  static const Symbol s = Symbol::make("BTC/USD").value();
  return s;
}

// Messages like a recorder produces: batches sharing timestamps and seq, flagged start/end,
// occasionally a snapshot, prices clustered on a tick grid. Timestamps mostly increase but can
// step back (wall clock).
inline rc::Gen<std::vector<BookEvent>> realistic_stream(Exchange ex) {
  return rc::gen::exec([ex] {
    std::vector<BookEvent> out;
    const auto batches = *rc::gen::inRange<std::size_t>(0, 60);
    std::int64_t ts = 1'766'000'000'000'000'000;
    std::int64_t mid = *rc::gen::inRange<std::int64_t>(1, 1'000'000) * 1'000'000;
    std::uint64_t counter = *rc::gen::arbitrary<std::uint32_t>();
    std::int64_t seq_cur = *rc::gen::inRange<std::int64_t>(0, 1'000'000);
    for (std::size_t b = 0; b < batches; ++b) {
      ts += *rc::gen::weightedOneOf<std::int64_t>(
          {{20, rc::gen::inRange<std::int64_t>(0, 200'000'000)},
           {1, rc::gen::inRange<std::int64_t>(-5'000'000, 0)}});
      const bool snapshot = b == 0 || *rc::gen::weightedOneOf<bool>(
                                          {{15, rc::gen::just(false)}, {1, rc::gen::just(true)}});
      const auto n = *rc::gen::inRange<std::size_t>(1, snapshot ? 40 : 8);
      const std::int64_t ets = ts - *rc::gen::inRange<std::int64_t>(0, 50'000'000);
      Seq seq = SeqNone{};
      switch (ex) {
        case Exchange::kKraken:
          seq = SeqChecksum{*rc::gen::arbitrary<std::uint32_t>()};
          break;
        case Exchange::kOkx: {
          const std::int64_t prev = snapshot ? -1 : seq_cur;
          seq_cur += *rc::gen::inRange<std::int64_t>(1, 100);
          seq = SeqLinked{.prev = prev, .cur = seq_cur};
          break;
        }
        case Exchange::kCoinbase:
          seq = *rc::gen::arbitrary<bool>() ? Seq{SeqCounter{++counter}} : Seq{SeqNone{}};
          break;
      }
      mid += *rc::gen::inRange<std::int64_t>(-3, 4) * 1'000'000;
      for (std::size_t i = 0; i < n; ++i) {
        BookEvent ev;
        ev.exchange = ex;
        ev.symbol = test_symbol();
        ev.exchange_ts_ns = ets;
        ev.recv_ts_ns = ts;
        ev.side = *rc::gen::element(Side::kBid, Side::kAsk);
        const std::int64_t off = *rc::gen::inRange<std::int64_t>(1, 60) * 1'000'000;
        ev.price = Price{ev.side == Side::kBid ? mid - off : mid + off};
        ev.size = Size{*rc::gen::weightedOneOf<std::int64_t>(
            {{2, rc::gen::just(std::int64_t{0})},
             {3, rc::gen::inRange<std::int64_t>(1, 10'000'000'000)}})};
        ev.flags = static_cast<std::uint8_t>((snapshot ? flags::kSnapshot : 0U) |
                                             (i == 0 ? flags::kBatchStart : 0U) |
                                             (i + 1 == n ? flags::kBatchEnd : 0U));
        ev.seq = seq;
        out.push_back(ev);
      }
    }
    return out;
  });
}

// Arbitrary field values (one exchange and symbol): exercises wrapping and odd flags.
inline rc::Gen<std::vector<BookEvent>> arbitrary_stream(Exchange ex) {
  return rc::gen::container<std::vector<BookEvent>>(rc::gen::exec([ex] {
    BookEvent ev;
    ev.exchange = ex;
    ev.symbol = test_symbol();
    ev.exchange_ts_ns = *rc::gen::arbitrary<std::int64_t>();
    ev.recv_ts_ns = *rc::gen::arbitrary<std::int64_t>();
    ev.side = *rc::gen::element(Side::kBid, Side::kAsk);
    ev.price = Price{*rc::gen::arbitrary<std::int64_t>()};
    ev.size = Size{*rc::gen::arbitrary<std::int64_t>()};
    ev.flags = *rc::gen::inRange<std::uint8_t>(0, flags::kAll + 1);
    ev.seq = *rc::gen::oneOf(rc::gen::just(Seq{SeqNone{}}),
                             rc::gen::map(rc::gen::arbitrary<std::uint32_t>(),
                                          [](std::uint32_t c) { return Seq{SeqChecksum{c}}; }),
                             rc::gen::map(rc::gen::arbitrary<std::uint64_t>(),
                                          [](std::uint64_t n) { return Seq{SeqCounter{n}}; }),
                             rc::gen::map(rc::gen::pair(rc::gen::arbitrary<std::int64_t>(),
                                                        rc::gen::arbitrary<std::int64_t>()),
                                          [](const std::pair<std::int64_t, std::int64_t>& p) {
                                            return Seq{SeqLinked{.prev = p.first, .cur = p.second}};
                                          }));
    return ev;
  }));
}

}  // namespace tv::fmt::testing
