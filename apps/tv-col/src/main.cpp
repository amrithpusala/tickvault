// tv-col: convert recorded event segments to the columnar format and check the result.
//
//   tv-col convert [--rows N] [--keyframe-rows N] [--body stream|varint|smallest]
//                  [--level L] [--fixed] --out DIR INPUT...
//       .seg / .seg.zst (files or directories) -> DIR/<exchange>/<symbol>/<date>/<HH>.tvc.
//       Every file is read back and compared event by event; any difference fails the run.
//   tv-col verify [--kraken-precision SYMBOL=P:Q]... [--probes N] [--chain] FILE.tvc...
//       Replays each file: Kraken CRC32 after every message, OKX seqId/prevSeqId links,
//       the book before every row group (keyframe + diffs), and book_at() at N random times (at
//       full depth and at depths 10 and 100) against the replay.
//   tv-col scan [--repeat N] [--threads N] FILE.tvc T0 T1   (threads 0: one per CPU)
//       count, sum(size), min(price), max(price) of events with T0 <= recv_ts <= T1, timed.
//   tv-col export-flat INPUT OUT.bin
//       Fixed 56-byte rows for the Python baseline (layout: FLAT in eval/eval.py).
//   tv-col info FILE.tvc...
//       Bytes per chunk kind and the encoding each int chunk chose.
//   tv-col query book FILE.tvc --at T [--depth N]      (depth 0: every level; default 10)
//   tv-col query mid FILE.tvc --at T
//   tv-col query spread FILE.tvc --from T0 --to T1 --step S
//   tv-col query volume FILE.tvc --at T (--levels N | --bps B)
//   tv-col query feeds DIR|FILE.tvc...
//       Ground truth by full replay through tv::OrderBook (query.hpp), as one JSON line.
//       Times are ns since the Unix epoch; prices and sizes are exact decimal strings.
//
// Exit status: 0 ok, 1 a check failed, 2 usage error.

#include "load.hpp"
#include "query.hpp"
#include "tv/book/checksum.hpp"
#include "tv/book/order_book.hpp"
#include "tv/book/sequence.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/format/column.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/reconstruct.hpp"
#include "tv/format/scan.hpp"
#include "tv/format/varint.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

void out(const std::string& s) {
  static_cast<void>(std::fputs(s.c_str(), stdout));
}
void err(const std::string& s) {
  static_cast<void>(std::fputs(s.c_str(), stderr));
}

double seconds_since(Clock::time_point t0) {
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

std::string fixed2(double v) {
  std::array<char, 64> buf{};
  static_cast<void>(std::snprintf(buf.data(), buf.size(), "%.2f", v));
  return buf.data();
}

// Minimal argument parsing: --name value options, the rest positional.
struct Args {
  std::multimap<std::string, std::string> opts;
  std::vector<std::string> flags;
  std::vector<std::string> pos;

  [[nodiscard]] std::optional<std::string> get(const std::string& k) const {
    const auto it = opts.find(k);
    return it == opts.end() ? std::nullopt : std::optional(it->second);
  }
  [[nodiscard]] bool has(const std::string& f) const {
    return std::ranges::find(flags, f) != flags.end();
  }
};

Args parse_args(std::span<char*> argv, const std::vector<std::string>& valued) {
  Args a;
  for (std::size_t i = 0; i < argv.size(); ++i) {
    const std::string s = argv[i];
    if (s.starts_with("--")) {
      if (std::ranges::find(valued, s) != valued.end()) {
        if (i + 1 >= argv.size()) {
          throw std::invalid_argument(s + " needs a value");
        }
        a.opts.emplace(s, argv[++i]);
      } else {
        a.flags.push_back(s);
      }
    } else {
      a.pos.push_back(s);
    }
  }
  return a;
}

int cmd_convert(const Args& a) {
  const auto out_dir = a.get("--out");
  if (!out_dir || a.pos.empty()) {
    err("usage: tv-col convert [--rows N] [--keyframe-rows N] [--body stream|varint|smallest] "
        "[--level L] [--fixed] --out DIR INPUT...\n");
    return 2;
  }
  tv::fmt::WriterOptions opts;
  if (const auto v = a.get("--rows")) {
    opts.rows_per_group = static_cast<std::uint32_t>(std::stoul(*v));
  }
  if (const auto v = a.get("--keyframe-rows")) {
    opts.keyframe_rows = static_cast<std::uint32_t>(std::stoul(*v));
  }
  if (const auto v = a.get("--body")) {
    using B = tv::fmt::WriterOptions::Body;
    if (*v == "varint") {
      opts.body = B::kVarint;
    } else if (*v == "stream") {
      opts.body = B::kStream;
    } else if (*v == "smallest") {
      opts.body = B::kSmallest;
    } else {
      err("--body must be stream, varint or smallest\n");
      return 2;
    }
  }
  if (const auto v = a.get("--level")) {
    opts.zstd_level = std::stoi(*v);
  }
  opts.adaptive = !a.has("--fixed");

  const std::vector<fs::path> inputs(a.pos.begin(), a.pos.end());
  int status = 0;
  std::uint64_t total_in = 0;
  std::uint64_t total_out = 0;
  std::uint64_t total_events = 0;
  for (const auto& in : tv::col::expand_inputs(inputs)) {
    if (tv::col::input_kind(in) == tv::col::InputKind::kColumnar) {
      continue;
    }
    const auto t0 = Clock::now();
    auto loaded = tv::col::load_events(in);
    if (!loaded) {
      out("BAD  " + in.string() + ": " + loaded.error() + "\n");
      status = 1;
      continue;
    }
    if (loaded->events.empty()) {
      out("skip " + in.string() + ": no events\n");
      continue;
    }
    const auto& first = loaded->events.front();
    const fs::path dst = tv::col::columnar_path(fs::path(*out_dir), in);
    auto w = tv::fmt::Writer::create(dst, first.exchange, first.symbol, opts);
    if (!w) {
      out("BAD  " + dst.string() + ": " + w.error().message() + "\n");
      status = 1;
      continue;
    }
    bool ok = true;
    for (const auto& ev : loaded->events) {
      if (auto r = w->append(ev); !r) {
        out("BAD  " + in.string() + ": " + r.error().message() + "\n");
        ok = false;
        break;
      }
    }
    if (ok) {
      if (auto r = w->finish(); !r) {
        out("BAD  " + dst.string() + ": " + r.error().message() + "\n");
        ok = false;
      }
    }
    const double enc_s = seconds_since(t0);
    // Read the file back and compare every event with the source.
    if (ok) {
      auto back = tv::col::load_events(dst);
      if (!back) {
        out("BAD  " + dst.string() + ": " + back.error() + "\n");
        ok = false;
      } else if (back->events != loaded->events) {
        out("BAD  " + dst.string() + ": round trip differs from " + in.string() + "\n");
        ok = false;
      }
    }
    if (!ok) {
      status = 1;
      continue;
    }
    const auto& st = w->stats();
    total_in += loaded->source_bytes;
    total_out += st.file_bytes;
    total_events += st.events;
    out("ok   " + dst.string() + "  events=" + std::to_string(st.events) + " groups=" +
        std::to_string(st.groups) + " full_snapshots=" + std::to_string(st.full_snapshots) +
        " in_bytes=" + std::to_string(loaded->source_bytes) +
        " out_bytes=" + std::to_string(st.file_bytes) + " bytes_per_event=" +
        fixed2(static_cast<double>(st.file_bytes) / static_cast<double>(st.events)) +
        " seconds=" + fixed2(enc_s) + (loaded->torn ? " (source had a torn tail)" : "") + "\n");
  }
  out("total: events=" + std::to_string(total_events) + " in_bytes=" + std::to_string(total_in) +
      " out_bytes=" + std::to_string(total_out) + "\n");
  return status;
}

struct Precision {
  int price = 0;
  int qty = 0;
};

std::map<std::string, Precision, std::less<>> parse_precisions(const Args& a) {
  std::map<std::string, Precision, std::less<>> m;
  for (auto [it, end] = a.opts.equal_range("--kraken-precision"); it != end; ++it) {
    const std::string& v = it->second;
    const auto eq = v.find('=');
    const auto colon = v.find(':', eq);
    if (eq == std::string::npos || colon == std::string::npos) {
      throw std::invalid_argument("--kraken-precision wants SYMBOL=PRICE:QTY, got " + v);
    }
    m[v.substr(0, eq)] = Precision{.price = std::stoi(v.substr(eq + 1, colon - eq - 1)),
                                   .qty = std::stoi(v.substr(colon + 1))};
  }
  return m;
}

tv::OrderBook top_levels(const tv::fmt::FlatBook& b, std::size_t n) {
  tv::OrderBook ob;
  for (std::size_t i = 0; i < std::min(n, b.bid_count()); ++i) {
    ob.apply(tv::Side::kBid, tv::Price{b.bid(i).price}, tv::Size{b.bid(i).size});
  }
  for (std::size_t i = 0; i < std::min(n, b.ask_count()); ++i) {
    ob.apply(tv::Side::kAsk, tv::Price{b.ask(i).price}, tv::Size{b.ask(i).size});
  }
  return ob;
}

struct VerifyCounts {
  std::uint64_t events = 0;
  std::uint64_t crc_ok = 0;
  std::uint64_t crc_bad = 0;
  std::uint64_t crc_skipped = 0;
  std::uint64_t links_ok = 0;
  std::uint64_t links_bad = 0;
  std::uint64_t crc_warmup = 0;    // --chain: mismatches before the first match in the chain
  std::uint64_t links_warmup = 0;  // --chain: the message that starts a chain without a snapshot
  std::uint64_t snapshots_ok = 0;
  std::uint64_t snapshots_bad = 0;
  std::uint64_t probes_ok = 0;
  std::uint64_t probes_bad = 0;
  [[nodiscard]] bool failed() const { return crc_bad + links_bad + snapshots_bad + probes_bad > 0; }
};

// --chain: the book and sequence state carried from one hour file of a feed to the next. The
// recorder rolls files without a snapshot, so a file's first minutes cannot be checked alone.
constexpr std::int64_t kWarmupNs = 10LL * 60 * 1'000'000'000;

struct ChainState {
  tv::fmt::FlatBook book;
  tv::LinkedSeq linked;
  // The replayed book is the exchange's: a snapshot rebuilt it, or kWarmupNs of updates have
  // filled it. A book that starts empty mid-stream matches by chance now and then, but levels
  // outside its top 10 are unknown until they've moved, and on the Dec 30 data the mismatches
  // stopped within about 2 minutes.
  bool crc_proven = false;
  std::optional<std::int64_t> first_ts;
  bool linked_started = false;
};

// book_at(t) at full depth and at the depths the bench reports, against the replayed book.
void check_probe(tv::fmt::Reconstructor& rec, std::int64_t t, const tv::fmt::FlatBook& book,
                 tv::fmt::FlatBook& got, VerifyCounts& c) {
  for (const std::size_t depth : {std::size_t{0}, std::size_t{10}, std::size_t{100}}) {
    tv::fmt::FlatBook want = book;
    if (depth > 0) {
      want.truncate(depth);
    }
    if (const auto e = rec.book_at(t, got, depth); e && got == want) {
      ++c.probes_ok;
    } else {
      ++c.probes_bad;
    }
  }
}

std::string verify_file(const fs::path& p,
                        const std::map<std::string, Precision, std::less<>>& precisions,
                        std::size_t probes, VerifyCounts& c, ChainState* chain) {
  auto r = tv::fmt::Reader::open(p);
  if (!r) {
    return r.error().message();
  }
  std::optional<Precision> prec;
  if (const auto it = precisions.find(r->symbol().view()); it != precisions.end()) {
    prec = it->second;
  }
  std::vector<tv::BookEvent> events;
  events.reserve(r->event_count());
  for (std::size_t g = 0; g < r->groups().size(); ++g) {
    if (auto e = r->read_events(g, events); !e) {
      return "group " + std::to_string(g) + ": " + e.error().message();
    }
  }
  c.events += events.size();

  // Random probe times within the file, sorted so one replay pass checks them all.
  std::vector<std::int64_t> ts;
  if (!events.empty()) {
    // Fixed seed: the same probes on every run, so results are reproducible.
    std::mt19937_64 rng(42);  // NOLINT(cert-msc32-c,cert-msc51-cpp,bugprone-random-generator-seed)
    std::uniform_int_distribution<std::size_t> pick(0, events.size() - 1);
    for (std::size_t i = 0; i < probes; ++i) {
      ts.push_back(events[pick(rng)].recv_ts_ns + static_cast<std::int64_t>(rng() % 3) - 1);
    }
    std::ranges::sort(ts);
  }
  tv::fmt::Reconstructor rec(*r);
  tv::fmt::FlatBook got;
  std::size_t next_probe = 0;
  std::int64_t running = std::numeric_limits<std::int64_t>::min();

  tv::fmt::FlatBook book;
  tv::LinkedSeq linked;
  const auto groups = r->groups();
  std::size_t group = 0;
  for (std::size_t i = 0; i < events.size(); ++i) {
    const tv::BookEvent& ev = events[i];
    if (group < groups.size() && groups[group].first_row == i) {
      tv::fmt::FlatBook snap;
      if (const auto e = r->book_before(group, snap); e && snap == book) {
        ++c.snapshots_ok;
      } else {
        ++c.snapshots_bad;
      }
      ++group;
    }
    running = std::max(running, ev.recv_ts_ns);
    for (; next_probe < ts.size() && running > ts[next_probe]; ++next_probe) {
      check_probe(rec, ts[next_probe], book, got, c);
    }
    if ((ev.flags & tv::flags::kBatchStart) != 0) {
      if (const auto* l = std::get_if<tv::SeqLinked>(&ev.seq)) {
        bool snapshot = (ev.flags & tv::flags::kSnapshot) != 0;
        tv::LinkedSeq& seq = chain != nullptr ? chain->linked : linked;
        if (chain != nullptr && !chain->linked_started) {
          // The chain's first message has no predecessor in the data: accept it as the start.
          chain->linked_started = true;
          if (!snapshot) {
            snapshot = true;
            ++c.links_warmup;
          }
        }
        (seq.check(snapshot, l->prev, l->cur) ? c.links_ok : c.links_bad) += 1;
      }
    }
    book.apply_event(ev.side, ev.price.raw, ev.size.raw, ev.flags);
    if (chain != nullptr) {
      chain->book.apply_event(ev.side, ev.price.raw, ev.size.raw, ev.flags);
    }
    if (chain != nullptr) {
      if (!chain->first_ts) {
        chain->first_ts = ev.recv_ts_ns;
      }
      if ((ev.flags & tv::flags::kSnapshot) != 0 || ev.recv_ts_ns - *chain->first_ts >= kWarmupNs) {
        chain->crc_proven = true;
      }
    }
    const tv::fmt::FlatBook& checked = chain != nullptr ? chain->book : book;
    if ((ev.flags & tv::flags::kBatchEnd) != 0) {
      if (const auto* crc = std::get_if<tv::SeqChecksum>(&ev.seq)) {
        if (!prec) {
          ++c.crc_skipped;
        } else {
          const auto computed = tv::kraken_checksum(top_levels(checked, tv::kKrakenChecksumLevels),
                                                    prec->price, prec->qty);
          if (computed && *computed == crc->crc) {
            ++c.crc_ok;
          } else if (chain != nullptr && !chain->crc_proven) {
            ++c.crc_warmup;  // the book is still filling from the middle of the stream
          } else {
            ++c.crc_bad;
          }
        }
      }
    }
  }
  for (; next_probe < ts.size(); ++next_probe) {
    check_probe(rec, ts[next_probe], book, got, c);
  }
  return {};
}

int cmd_verify(const Args& a) {
  if (a.pos.empty()) {
    err("usage: tv-col verify [--kraken-precision SYMBOL=P:Q]... [--probes N] [--chain] "
        "FILE.tvc...\n");
    return 2;
  }
  const auto precisions = parse_precisions(a);
  const auto probes_opt = a.get("--probes");
  const std::size_t probes = probes_opt ? std::stoul(*probes_opt) : 1000;
  const std::vector<fs::path> inputs(a.pos.begin(), a.pos.end());
  int status = 0;
  VerifyCounts total;
  const bool chain_mode = a.has("--chain");
  auto files = tv::col::expand_inputs(inputs);
  if (chain_mode) {
    std::ranges::sort(files);  // exchange/symbol/day/HH.tvc sorts into time order per feed
  }
  std::map<fs::path, ChainState> chains;  // per feed: the directory two levels above the file
  for (const auto& p : files) {
    if (tv::col::input_kind(p) != tv::col::InputKind::kColumnar) {
      continue;
    }
    VerifyCounts c;
    ChainState* chain = chain_mode ? &chains[p.parent_path().parent_path()] : nullptr;
    const std::string error = verify_file(p, precisions, probes, c, chain);
    const bool ok = error.empty() && !c.failed();
    if (!ok) {
      status = 1;
    }
    out(std::string(ok ? "ok   " : "BAD  ") + p.string() + (error.empty() ? "" : ": " + error) +
        "  events=" + std::to_string(c.events) + " crc_ok=" + std::to_string(c.crc_ok) +
        " crc_bad=" + std::to_string(c.crc_bad) + " crc_skipped=" + std::to_string(c.crc_skipped) +
        " links_ok=" + std::to_string(c.links_ok) + " links_bad=" + std::to_string(c.links_bad) +
        " snapshots_ok=" + std::to_string(c.snapshots_ok) + " snapshots_bad=" +
        std::to_string(c.snapshots_bad) + " book_at_ok=" + std::to_string(c.probes_ok) +
        " book_at_bad=" + std::to_string(c.probes_bad) +
        (chain_mode ? " crc_warmup=" + std::to_string(c.crc_warmup) +
                          " links_warmup=" + std::to_string(c.links_warmup)
                    : "") +
        "\n");
    total.crc_warmup += c.crc_warmup;
    total.links_warmup += c.links_warmup;
    total.events += c.events;
    total.crc_ok += c.crc_ok;
    total.crc_bad += c.crc_bad;
    total.crc_skipped += c.crc_skipped;
    total.links_ok += c.links_ok;
    total.links_bad += c.links_bad;
    total.probes_ok += c.probes_ok;
    total.probes_bad += c.probes_bad;
  }
  out("total: events=" + std::to_string(total.events) + " crc_ok=" + std::to_string(total.crc_ok) +
      " crc_bad=" + std::to_string(total.crc_bad) + " crc_skipped=" +
      std::to_string(total.crc_skipped) + " links_ok=" + std::to_string(total.links_ok) +
      " links_bad=" + std::to_string(total.links_bad) + " book_at_ok=" +
      std::to_string(total.probes_ok) + " book_at_bad=" + std::to_string(total.probes_bad) +
      (chain_mode ? " crc_warmup=" + std::to_string(total.crc_warmup) +
                        " links_warmup=" + std::to_string(total.links_warmup)
                  : "") +
      "\n");
  return status;
}

struct ScanResult {
  std::uint64_t count = 0;
  std::int64_t sum_size = 0;
  std::int64_t min_price = std::numeric_limits<std::int64_t>::max();
  std::int64_t max_price = std::numeric_limits<std::int64_t>::min();
};

// One complete query, including opening the file, as DuckDB does per query. Groups the
// footer can't prune are decoded on `threads` threads (0: one per hardware thread), each
// aggregating its own share; the shares are combined at the end.
std::expected<ScanResult, std::string> scan_once(const fs::path& p, std::int64_t t0,
                                                 std::int64_t t1, unsigned threads) {
  auto r = tv::fmt::Reader::open(p);
  if (!r) {
    return std::unexpected(r.error().message());
  }
  // Groups the footer's min/max prove lie wholly inside the range need no recv_ts column and
  // no per-row test; only the groups straddling t0 or t1 do.
  std::vector<std::size_t> whole;
  std::vector<std::size_t> edge;
  for (std::size_t g = 0; g < r->groups().size(); ++g) {
    const auto& info = r->groups()[g];
    if (info.min_ts >= t0 && info.max_ts <= t1) {
      whole.push_back(g);
    } else if (info.max_ts >= t0 && info.min_ts <= t1) {
      edge.push_back(g);  // not pruned by the footer's min/max
    }
  }
  std::vector<ScanResult> part(std::max(tv::fmt::scan_workers(whole.size(), threads),
                                        tv::fmt::scan_workers(edge.size(), threads)));
  if (const auto res = tv::fmt::for_each_group(
          *r, whole, tv::fmt::cols::kPrice | tv::fmt::cols::kSize, threads,
          [&](unsigned worker, std::size_t /*g*/, const tv::fmt::GroupColumns& cols) {
            ScanResult& s = part[worker];
            std::int64_t sum = 0;
            std::int64_t lo = s.min_price;
            std::int64_t hi = s.max_price;
            for (std::size_t i = 0; i < cols.rows; ++i) {
              sum += cols.size[i];
              lo = std::min(lo, cols.price[i]);
              hi = std::max(hi, cols.price[i]);
            }
            s.count += cols.rows;
            s.sum_size += sum;
            s.min_price = lo;
            s.max_price = hi;
          });
      !res) {
    return std::unexpected(res.error().message());
  }
  if (const auto res = tv::fmt::for_each_group(
          *r, edge, tv::fmt::cols::kRecvTs | tv::fmt::cols::kPrice | tv::fmt::cols::kSize, threads,
          [&](unsigned worker, std::size_t /*g*/, const tv::fmt::GroupColumns& cols) {
            ScanResult& s = part[worker];
            for (std::size_t i = 0; i < cols.rows; ++i) {
              if (cols.recv_ts[i] >= t0 && cols.recv_ts[i] <= t1) {
                ++s.count;
                s.sum_size += cols.size[i];
                s.min_price = std::min(s.min_price, cols.price[i]);
                s.max_price = std::max(s.max_price, cols.price[i]);
              }
            }
          });
      !res) {
    return std::unexpected(res.error().message());
  }
  ScanResult s;
  for (const ScanResult& x : part) {
    s.count += x.count;
    s.sum_size += x.sum_size;
    s.min_price = std::min(s.min_price, x.min_price);
    s.max_price = std::max(s.max_price, x.max_price);
  }
  return s;
}

int cmd_scan(const Args& a) {
  if (a.pos.size() != 3) {
    err("usage: tv-col scan [--repeat N] [--threads N] FILE.tvc T0 T1\n");
    return 2;
  }
  const fs::path p = a.pos[0];
  const std::int64_t t0 = std::stoll(a.pos[1]);
  const std::int64_t t1 = std::stoll(a.pos[2]);
  const auto repeat_opt = a.get("--repeat");
  const std::size_t repeat = repeat_opt ? std::stoul(*repeat_opt) : 10;
  const auto threads_opt = a.get("--threads");
  const auto threads = static_cast<unsigned>(threads_opt ? std::stoul(*threads_opt) : 1);
  std::vector<double> us;
  ScanResult res;
  for (std::size_t i = 0; i < std::max<std::size_t>(1, repeat); ++i) {
    const auto start = Clock::now();
    auto s = scan_once(p, t0, t1, threads);
    us.push_back(seconds_since(start) * 1e6);
    if (!s) {
      err(p.string() + ": " + s.error() + "\n");
      return 1;
    }
    res = *s;
  }
  std::ranges::sort(us);
  out("{\"count\": " + std::to_string(res.count) +
      ", \"sum_size\": " + std::to_string(res.sum_size) +
      ", \"min_price\": " + (res.count > 0 ? std::to_string(res.min_price) : "null") +
      ", \"max_price\": " + (res.count > 0 ? std::to_string(res.max_price) : "null") +
      ", \"min_us\": " + fixed2(us.front()) + ", \"median_us\": " + fixed2(us[us.size() / 2]) +
      "}\n");
  return 0;
}

int cmd_export_flat(const Args& a) {
  if (a.pos.size() != 2) {
    err("usage: tv-col export-flat INPUT OUT.bin\n");
    return 2;
  }
  auto loaded = tv::col::load_events(a.pos[0]);
  if (!loaded) {
    err(a.pos[0] + ": " + loaded.error() + "\n");
    return 1;
  }
  std::vector<std::uint8_t> buf;
  buf.reserve(loaded->events.size() * 56);
  for (const auto& ev : loaded->events) {
    tv::fmt::put_fixed(buf, ev.recv_ts_ns);
    tv::fmt::put_fixed(buf, ev.exchange_ts_ns);
    tv::fmt::put_fixed(buf, ev.price.raw);
    tv::fmt::put_fixed(buf, ev.size.raw);
    buf.push_back(static_cast<std::uint8_t>(ev.side));
    buf.push_back(ev.flags);
    buf.push_back(static_cast<std::uint8_t>(ev.seq.index()));
    buf.insert(buf.end(), 5, 0);
    std::uint64_t sa = 0;
    std::int64_t sb = 0;
    if (const auto* c = std::get_if<tv::SeqChecksum>(&ev.seq)) {
      sa = c->crc;
    } else if (const auto* n = std::get_if<tv::SeqCounter>(&ev.seq)) {
      sa = n->n;
    } else if (const auto* l = std::get_if<tv::SeqLinked>(&ev.seq)) {
      sa = static_cast<std::uint64_t>(l->prev);
      sb = l->cur;
    }
    tv::fmt::put_fixed(buf, sa);
    tv::fmt::put_fixed(buf, sb);
  }
  std::ofstream o(a.pos[1], std::ios::binary | std::ios::trunc);
  o.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
  if (!o) {
    err("cannot write " + a.pos[1] + "\n");
    return 1;
  }
  const auto& first = loaded->events.empty() ? tv::BookEvent{} : loaded->events.front();
  out(R"({"events": )" + std::to_string(loaded->events.size()) + R"(, "exchange": ")" +
      std::string(tv::to_string(first.exchange)) + R"(", "symbol": ")" +
      std::string(first.symbol.view()) + "\"}\n");
  return 0;
}

int cmd_info(const Args& a) {
  const std::vector<fs::path> inputs(a.pos.begin(), a.pos.end());
  int status = 0;
  for (const auto& p : tv::col::expand_inputs(inputs)) {
    if (tv::col::input_kind(p) != tv::col::InputKind::kColumnar) {
      continue;
    }
    auto r = tv::fmt::Reader::open(p);
    if (!r) {
      out("BAD  " + p.string() + ": " + r.error().message() + "\n");
      status = 1;
      continue;
    }
    std::array<std::uint64_t, tv::fmt::kChunkCount> stored{};
    std::array<std::uint64_t, tv::fmt::kChunkCount> raw{};
    std::array<std::map<std::string, int>, tv::fmt::kChunkCount> enc;
    std::vector<std::uint8_t> bytes;
    for (std::size_t g = 0; g < r->groups().size(); ++g) {
      for (std::size_t c = 0; c < tv::fmt::kChunkCount; ++c) {
        const auto& ref = r->groups()[g].chunks[c];
        stored[c] += ref.stored_len;
        raw[c] += ref.raw_len;
        const auto kind = static_cast<tv::fmt::Chunk>(c);
        if (kind == tv::fmt::Chunk::kRecvTs || kind == tv::fmt::Chunk::kExchangeTs ||
            kind == tv::fmt::Chunk::kPrice || kind == tv::fmt::Chunk::kSize) {
          if (const auto e = r->read_chunk(g, kind, bytes); e && !bytes.empty()) {
            const auto e2 = tv::fmt::peek_encoding(bytes);
            const bool rel = (bytes[0] & tv::fmt::kRelativeBit) != 0;
            const bool st = tv::fmt::peek_stream(bytes);
            ++enc[c][std::string(e2 ? tv::fmt::to_string(*e2) : "?") + (rel ? "(rel)" : "") +
                     (st ? "" : "(varint)")];
          }
        }
      }
    }
    const double n = static_cast<double>(std::max<std::uint64_t>(1, r->event_count()));
    out(p.string() + "  " + std::string(tv::to_string(r->exchange())) + " " +
        std::string(r->symbol().view()) + " events=" + std::to_string(r->event_count()) +
        " groups=" + std::to_string(r->groups().size()) +
        " file_bytes=" + std::to_string(r->file_size()) + "\n");
    for (std::size_t c = 0; c < tv::fmt::kChunkCount; ++c) {
      std::string encs;
      for (const auto& [k, v] : enc[c]) {
        encs += " " + k + "=" + std::to_string(v);
      }
      out("  " + std::string(tv::fmt::to_string(static_cast<tv::fmt::Chunk>(c))) +
          ": stored=" + std::to_string(stored[c]) + " raw=" + std::to_string(raw[c]) +
          " bytes_per_event=" + fixed2(static_cast<double>(stored[c]) / n) + encs + "\n");
    }
  }
  return status;
}

int cmd_query(const Args& a) {
  if (a.pos.empty()) {
    err("usage: tv-col query {book|mid|spread|volume|feeds} ...\n");
    return 2;
  }
  tv::col::QueryArgs q;
  q.what = a.pos[0];
  q.pos.assign(a.pos.begin() + 1, a.pos.end());
  for (const auto& [k, v] : a.opts) {
    q.opts.insert_or_assign(k, v);
  }
  auto r = tv::col::run_query(q);
  if (!r) {
    err(r.error() + "\n");
    return r.error().starts_with("usage:") ? 2 : 1;
  }
  out(*r + "\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const std::span args(argv, static_cast<std::size_t>(argc));
    if (args.size() < 2) {
      err("usage: tv-col {convert|verify|scan|export-flat|info|query} ...\n");
      return 2;
    }
    const std::string cmd = args[1];
    const Args a = parse_args(args.subspan(2),
                              {"--out", "--rows", "--keyframe-rows", "--body", "--level",
                               "--kraken-precision", "--probes", "--repeat", "--threads", "--at",
                               "--depth", "--from", "--to", "--step", "--levels", "--bps"});
    if (cmd == "convert") {
      return cmd_convert(a);
    }
    if (cmd == "verify") {
      return cmd_verify(a);
    }
    if (cmd == "scan") {
      return cmd_scan(a);
    }
    if (cmd == "export-flat") {
      return cmd_export_flat(a);
    }
    if (cmd == "info") {
      return cmd_info(a);
    }
    if (cmd == "query") {
      return cmd_query(a);
    }
    err("unknown command: " + cmd + "\n");
    return 2;
  } catch (const std::exception& e) {
    static_cast<void>(std::fputs("tv-col: ", stderr));
    static_cast<void>(std::fputs(e.what(), stderr));
    static_cast<void>(std::fputs("\n", stderr));
    return 2;
  }
}
