// make_seeds OUT_DIR: small valid inputs for each fuzz target, in OUT_DIR/<target>/.
//
// Seeds start the fuzzers from real formats: encoded events of every seq kind, a segment of
// event records, .tvc files with full snapshots, diffs and several groups, and int columns in
// every encoding (varint and stream bodies, plain and relative).
#include "tv/core/codec.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/format/column.hpp"
#include "tv/format/file.hpp"
#include "tv/recorder/segment.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

void write_bytes(const fs::path& p, const std::vector<std::uint8_t>& b) {
  std::ofstream o(p, std::ios::binary | std::ios::trunc);
  o.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

// A recorder-like stream: a snapshot message, then small update messages.
std::vector<tv::BookEvent> stream(tv::Exchange ex, int messages) {
  const auto sym = tv::Symbol::make(ex == tv::Exchange::kKraken ? "BTC/USD" : "BTC-USD").value();
  std::vector<tv::BookEvent> out;
  std::int64_t ts = 1'797'816'400'000'000'000;
  std::uint64_t counter = 1;
  std::int64_t seq = 100;
  for (int m = 0; m < messages; ++m) {
    const bool snap = m == 0 || m == messages / 2;
    const int n = snap ? 12 : 1 + (m % 4);
    ts += m % 7 == 6 ? -1'000 : 37'000'000;  // the clock sometimes steps back
    for (int i = 0; i < n; ++i) {
      tv::Seq s = tv::SeqNone{};
      if (ex == tv::Exchange::kKraken) {
        s = tv::SeqChecksum{static_cast<std::uint32_t>(m * 7919)};
      } else if (ex == tv::Exchange::kCoinbase) {
        s = tv::SeqCounter{counter};
      } else {
        s = tv::SeqLinked{.prev = seq, .cur = seq + 1};
      }
      const auto side = i % 2 == 0 ? tv::Side::kBid : tv::Side::kAsk;
      const std::int64_t off = (1 + i / 2 + m % 3) * 1'000'000;
      std::uint8_t fl = snap ? tv::flags::kSnapshot : 0;
      fl |= i == 0 ? tv::flags::kBatchStart : 0;
      fl |= i == n - 1 ? tv::flags::kBatchEnd : 0;
      out.push_back(tv::BookEvent{
          .exchange = ex,
          .symbol = sym,
          .exchange_ts_ns = ts - 5'000'000,
          .recv_ts_ns = ts,
          .side = side,
          .price = tv::Price{4'500'000'000'000 + (side == tv::Side::kBid ? -off : off)},
          .size = tv::Size{(!snap && i == 0) ? 0 : (i + 1) * 12'345'678},
          .flags = fl,
          .seq = s});
    }
    ++counter;
    ++seq;
  }
  return out;
}

int fail(const std::string& what) {
  static_cast<void>(std::fprintf(stderr, "make_seeds: %s\n", what.c_str()));
  return 1;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2) {
    return fail("usage: make_seeds OUT_DIR");
  }
  const fs::path root = argv[1];
  for (const char* t : {"fuzz_codec", "fuzz_segment", "fuzz_tvc", "fuzz_column"}) {
    fs::create_directories(root / t);
  }
  int n = 0;
  for (const tv::Exchange ex : tv::kAllExchanges) {
    const auto evs = stream(ex, 40);
    // Codec: a few single events.
    for (std::size_t i = 0; i < evs.size(); i += 17) {
      std::vector<std::uint8_t> b;
      tv::encode(evs[i], b);
      write_bytes(root / "fuzz_codec" / ("ev" + std::to_string(n++)), b);
    }
    // Segment: an events segment with the whole stream.
    const auto seg = root / "fuzz_segment" / (std::string(tv::to_string(ex)) + ".seg");
    fs::remove(seg);
    {
      auto w = tv::SegmentWriter::open(seg, tv::SegmentKind::kEvents);
      if (!w) {
        return fail("segment open");
      }
      for (const auto& ev : evs) {
        std::vector<std::uint8_t> b;
        tv::encode(ev, b);
        if (!w->append(b)) {
          return fail("segment append");
        }
      }
      if (!w->close()) {
        return fail("segment close");
      }
    }
    // .tvc: small groups so there are several groups, keyframes and diffs.
    for (const std::uint32_t rows : {8U, 32U}) {
      const auto p =
          root / "fuzz_tvc" / (std::string(tv::to_string(ex)) + std::to_string(rows) + ".tvc");
      auto w = tv::fmt::Writer::create(
          p, ex, evs.front().symbol,
          tv::fmt::WriterOptions{.rows_per_group = rows, .keyframe_rows = rows * 4});
      if (!w) {
        return fail("tvc create");
      }
      for (const auto& ev : evs) {
        if (!w->append(ev)) {
          return fail("tvc append");
        }
      }
      if (!w->finish()) {
        return fail("tvc finish");
      }
    }
  }
  // Columns: [count][opts][encoded] for every encoding, body and relative mode.
  std::vector<std::int64_t> values;
  std::vector<std::uint8_t> keys;
  std::vector<std::int64_t> reference;
  for (int i = 0; i < 40; ++i) {
    values.push_back(4'500'000'000'000 + (i * i % 13) * 1'000'000);
    keys.push_back(static_cast<std::uint8_t>(i % 3 == 0));
    reference.push_back(static_cast<std::int64_t>(i) * 1'000'003 - 7);  // as fuzz_column
  }
  for (std::uint8_t e = 0; e < tv::fmt::kIntEncodingCount; ++e) {
    for (const bool relative : {false, true}) {
      for (const bool stream_body : {false, true}) {
        const tv::fmt::IntContext ctx{.keys = keys, .reference = reference};
        std::vector<std::uint8_t> b = {static_cast<std::uint8_t>(values.size()), 3};
        tv::fmt::encode_ints(values, static_cast<tv::fmt::IntEncoding>(e), relative, ctx, b,
                             stream_body);
        write_bytes(root / "fuzz_column" / ("col" + std::to_string(n++)), b);
      }
    }
  }
  return 0;
}
