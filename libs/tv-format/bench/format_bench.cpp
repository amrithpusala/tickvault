// Benchmarks over real recordings: book_at latency (p50/p99/max), full decode and encode
// throughput, per .tvc file under $TV_BENCH_DATA.
//
//   TV_BENCH_DATA=/path/to/tvc tv_format_bench [--benchmark_filter=...]
//
// Latency is timed per call, so the percentiles are of individual reconstructions. The file is
// opened once (a long-lived reader, as a query server would hold) and read through the page
// cache; book_at_cold also opens the file on every call. "full" is every level; "topN" the
// best N per side.

#include "tv/core/event.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/reconstruct.hpp"

#include <benchmark/benchmark.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <random>
#include <string>
#include <system_error>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

std::vector<fs::path> bench_files() {
  std::vector<fs::path> out;
  const char* dir = std::getenv("TV_BENCH_DATA");  // NOLINT(concurrency-mt-unsafe)
  if (dir == nullptr) {
    return out;
  }
  std::error_code ec;
  for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
    if (e.is_regular_file() && e.path().extension() == tv::fmt::kFileExtension) {
      out.push_back(e.path());
    }
  }
  std::ranges::sort(out);
  return out;
}

// "<exchange>/<symbol>" from .../<exchange>/<symbol>/<date>/<HH>.tvc
std::string label(const fs::path& p) {
  const fs::path sym = p.parent_path().parent_path();
  return sym.parent_path().filename().string() + "/" + sym.filename().string();
}

void report_percentiles(benchmark::State& state, std::vector<double>& ns) {
  if (ns.empty()) {
    return;
  }
  std::ranges::sort(ns);
  const auto at = [&](double q) {
    return ns[std::min(ns.size() - 1,
                       static_cast<std::size_t>(q * static_cast<double>(ns.size())))];
  };
  state.counters["p50_us"] = at(0.50) / 1e3;
  state.counters["p99_us"] = at(0.99) / 1e3;
  state.counters["max_us"] = ns.back() / 1e3;
  state.counters["calls"] = static_cast<double>(ns.size());
}

void book_at(benchmark::State& state, const fs::path& p, bool cold, std::size_t depth) {
  auto reader = tv::fmt::Reader::open(p);
  if (!reader || reader->groups().empty()) {
    state.SkipWithError("cannot open file");
    return;
  }
  const auto groups = reader->groups();
  const std::int64_t lo = groups.front().start_key;
  const std::int64_t hi = groups.back().end_key;
  std::mt19937_64 rng(7);  // NOLINT(cert-msc32-c,cert-msc51-cpp,bugprone-random-generator-seed)
  std::uniform_int_distribution<std::int64_t> pick(lo, hi);
  tv::fmt::Reconstructor rec(*reader);
  tv::fmt::FlatBook book;
  std::vector<double> ns;
  std::size_t levels = 0;
  std::size_t diffs = 0;
  for (auto _ : state) {
    const std::int64_t t = pick(rng);
    const auto start = Clock::now();
    if (cold) {
      auto r = tv::fmt::Reader::open(p);
      tv::fmt::Reconstructor once(*r);
      const auto info = once.book_at(t, book, depth);
      diffs += info ? info->diffs_applied : 0;
    } else {
      const auto info = rec.book_at(t, book, depth);
      diffs += info ? info->diffs_applied : 0;
    }
    ns.push_back(std::chrono::duration<double, std::nano>(Clock::now() - start).count());
    levels += book.bid_count() + book.ask_count();
  }
  report_percentiles(state, ns);
  state.counters["avg_diffs"] =
      static_cast<double>(diffs) / static_cast<double>(std::max<std::size_t>(1, ns.size()));
  state.counters["avg_levels"] =
      static_cast<double>(levels) / static_cast<double>(std::max<std::size_t>(1, ns.size()));
}

// The steps of book_at timed separately, to see where its latency goes: decoding the keyframe,
// decoding the diffs since, merging them into it, decoding the group's columns, replaying.
void book_at_breakdown(benchmark::State& state, const fs::path& p) {
  auto reader = tv::fmt::Reader::open(p);
  if (!reader || reader->groups().empty()) {
    state.SkipWithError("cannot open file");
    return;
  }
  const auto groups = reader->groups();
  std::mt19937_64 rng(7);  // NOLINT(cert-msc32-c,cert-msc51-cpp,bugprone-random-generator-seed)
  std::uniform_int_distribution<std::int64_t> pick(groups.front().start_key, groups.back().end_key);
  tv::fmt::FlatBook book;
  tv::fmt::GroupColumns cols;
  std::vector<double> key_ns;
  std::vector<double> diff_ns;
  std::vector<double> merge_ns;
  std::vector<tv::fmt::BookDiff> diffs;
  tv::fmt::BookDiff unused_diff;
  tv::fmt::FlatBook unused_book;
  std::size_t diff_levels = 0;
  std::vector<double> cols_ns;
  std::vector<double> replay_ns;
  for (auto _ : state) {
    const std::int64_t t = pick(rng);
    const auto it = std::ranges::upper_bound(groups, t, {}, &tv::fmt::GroupInfo::start_key);
    const auto g = static_cast<std::size_t>(std::distance(groups.begin(), it) - 1);
    const std::size_t k = groups[g].keyframe;
    const auto t0 = Clock::now();
    benchmark::DoNotOptimize(reader->read_snapshot(k, book, unused_diff));
    const auto ta = Clock::now();
    diffs.resize(g - k);
    for (std::size_t h = k + 1; h <= g; ++h) {
      benchmark::DoNotOptimize(reader->read_snapshot(h, unused_book, diffs[h - k - 1]));
    }
    const auto tb = Clock::now();
    for (const auto& d : diffs) {
      diff_levels += d.size();
    }
    book.apply_diffs(diffs);
    const auto t1 = Clock::now();
    benchmark::DoNotOptimize(reader->read_columns(
        g, tv::fmt::cols::kRecvTs | tv::fmt::cols::kPrice | tv::fmt::cols::kSize, cols));
    const auto t2 = Clock::now();
    for (std::size_t i = 0; i < cols.rows && cols.recv_ts[i] <= t; ++i) {
      book.apply_event(cols.side(i), cols.price[i], cols.size[i], cols.flags(i));
    }
    const auto t3 = Clock::now();
    key_ns.push_back(std::chrono::duration<double, std::nano>(ta - t0).count());
    diff_ns.push_back(std::chrono::duration<double, std::nano>(tb - ta).count());
    merge_ns.push_back(std::chrono::duration<double, std::nano>(t1 - tb).count());
    cols_ns.push_back(std::chrono::duration<double, std::nano>(t2 - t1).count());
    replay_ns.push_back(std::chrono::duration<double, std::nano>(t3 - t2).count());
  }
  const auto stat = [&](const char* name, std::vector<double>& v) {
    std::ranges::sort(v);
    state.counters[std::string(name) + "_p50_us"] = v[v.size() / 2] / 1e3;
    state.counters[std::string(name) + "_p99_us"] = v[v.size() * 99 / 100] / 1e3;
  };
  state.counters["avg_diff_levels"] = static_cast<double>(diff_levels) /
                                      static_cast<double>(std::max<std::size_t>(1, key_ns.size()));
  stat("keyframe", key_ns);
  stat("diffs", diff_ns);
  stat("merge", merge_ns);
  stat("columns", cols_ns);
  stat("replay", replay_ns);
}

void decode_all(benchmark::State& state, const fs::path& p) {
  auto reader = tv::fmt::Reader::open(p);
  if (!reader) {
    state.SkipWithError("cannot open file");
    return;
  }
  tv::fmt::GroupColumns cols;
  for (auto _ : state) {
    for (std::size_t g = 0; g < reader->groups().size(); ++g) {
      benchmark::DoNotOptimize(reader->read_columns(g, tv::fmt::cols::kAll, cols));
    }
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(reader->event_count()));
}

void encode_all(benchmark::State& state, const fs::path& p) {
  auto reader = tv::fmt::Reader::open(p);
  if (!reader) {
    state.SkipWithError("cannot open file");
    return;
  }
  std::vector<tv::BookEvent> events;
  for (std::size_t g = 0; g < reader->groups().size(); ++g) {
    static_cast<void>(reader->read_events(g, events));
  }
  const fs::path out = fs::temp_directory_path() / "tv_format_bench_encode.tvc";
  for (auto _ : state) {
    auto w = tv::fmt::Writer::create(out, reader->exchange(), reader->symbol());
    for (const auto& ev : events) {
      benchmark::DoNotOptimize(w->append(ev));
    }
    benchmark::DoNotOptimize(w->finish());
  }
  std::error_code ec;
  fs::remove(out, ec);
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(events.size()));
}

}  // namespace

int main(int argc, char** argv) try {
  const auto files = bench_files();
  for (const auto& f : files) {
    const std::string name = label(f);
    for (const std::size_t depth : {std::size_t{0}, std::size_t{100}, std::size_t{10}}) {
      std::string bench_name = "book_at/";
      bench_name += depth == 0 ? "full" : "top" + std::to_string(depth);
      bench_name += "/" + name;
      benchmark::RegisterBenchmark(bench_name, book_at, f, false, depth)
          ->Iterations(5000)
          ->Unit(benchmark::kMicrosecond);
    }
    benchmark::RegisterBenchmark("book_at_cold/full/" + name, book_at, f, true, std::size_t{0})
        ->Iterations(500)
        ->Unit(benchmark::kMicrosecond);
    benchmark::RegisterBenchmark("book_at_breakdown/" + name, book_at_breakdown, f)
        ->Iterations(1000)
        ->Unit(benchmark::kMicrosecond);
    benchmark::RegisterBenchmark("decode_all/" + name, decode_all, f)
        ->Unit(benchmark::kMillisecond);
    benchmark::RegisterBenchmark("encode_all/" + name, encode_all, f)
        ->Unit(benchmark::kMillisecond);
  }
  benchmark::Initialize(&argc, argv);
  if (files.empty()) {
    static_cast<void>(std::fputs("set TV_BENCH_DATA to a directory of .tvc files\n", stderr));
    return 2;
  }
  benchmark::RunSpecifiedBenchmarks();
  benchmark::Shutdown();
  return 0;
} catch (const std::exception& e) {
  static_cast<void>(std::fputs(e.what(), stderr));
  return 1;
}
