// tv-inspect: verify recorded segments.
//
//   tv-inspect PATH...   (files or directories, searched recursively for *.seg)
//
// For every segment: checks the header and every record CRC, decodes every BookEvent or raw
// block, and reports counts, time range and any torn tail. Exit status 1 if anything is bad.

#include "tv/core/codec.hpp"
#include "tv/recorder/raw_block.hpp"
#include "tv/recorder/segment.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace {

struct Totals {
  std::uint64_t files = 0;
  std::uint64_t bad_files = 0;
  std::uint64_t records = 0;
  std::uint64_t events = 0;
  std::uint64_t frames = 0;
  std::uint64_t bytes = 0;
};

void out(const std::string& s) {
  static_cast<void>(std::fputs(s.c_str(), stdout));
}

bool inspect(const std::filesystem::path& p, Totals& t) {
  ++t.files;
  const auto scan = tv::read_segment(p);
  if (!scan) {
    out("BAD  " + p.string() + ": " + scan.error().message() + "\n");
    return false;
  }
  t.records += scan->records.size();
  t.bytes += scan->valid_bytes;
  std::uint64_t decode_errors = 0;
  std::uint64_t items = 0;
  std::int64_t first = std::numeric_limits<std::int64_t>::max();
  std::int64_t last = std::numeric_limits<std::int64_t>::min();
  for (const auto& rec : scan->records) {
    if (scan->kind == tv::SegmentKind::kEvents) {
      const auto ev = tv::decode(rec);
      if (!ev) {
        ++decode_errors;
        continue;
      }
      ++items;
      first = std::min(first, ev->recv_ts_ns);
      last = std::max(last, ev->recv_ts_ns);
    } else {
      const auto frames = tv::decode_raw_block(rec);
      if (!frames) {
        ++decode_errors;
        continue;
      }
      items += frames->size();
      for (const auto& f : *frames) {
        first = std::min(first, f.recv_ts_ns);
        last = std::max(last, f.recv_ts_ns);
      }
    }
  }
  (scan->kind == tv::SegmentKind::kEvents ? t.events : t.frames) += items;
  const bool ok = !scan->torn && decode_errors == 0;
  const double span_s = items > 0 ? static_cast<double>(last - first) / 1e9 : 0.0;
  out(std::string(ok ? "ok   " : "BAD  ") + p.string() + "  " +
      std::string(tv::to_string(scan->kind)) + " records=" + std::to_string(scan->records.size()) +
      (scan->kind == tv::SegmentKind::kEvents ? " events=" : " frames=") + std::to_string(items) +
      " span_s=" + std::to_string(span_s) + (scan->torn ? " TORN-TAIL" : "") +
      (decode_errors > 0 ? " decode_errors=" + std::to_string(decode_errors) : "") + "\n");
  return ok;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const std::span args(argv, static_cast<std::size_t>(argc));
    if (args.size() < 2) {
      static_cast<void>(std::fputs("usage: tv-inspect PATH...\n", stderr));
      return 2;
    }
    std::vector<std::filesystem::path> files;
    for (const char* a : args.subspan(1)) {
      const std::filesystem::path p(a);
      std::error_code ec;
      if (std::filesystem::is_directory(p, ec)) {
        for (const auto& e : std::filesystem::recursive_directory_iterator(p, ec)) {
          if (e.is_regular_file() && e.path().extension() == ".seg") {
            files.push_back(e.path());
          }
        }
      } else {
        files.push_back(p);
      }
    }
    std::ranges::sort(files);
    Totals t;
    for (const auto& f : files) {
      if (!inspect(f, t)) {
        ++t.bad_files;
      }
    }
    out("total: files=" + std::to_string(t.files) + " bad=" + std::to_string(t.bad_files) +
        " records=" + std::to_string(t.records) + " events=" + std::to_string(t.events) +
        " raw_frames=" + std::to_string(t.frames) + " bytes=" + std::to_string(t.bytes) + "\n");
    return t.bad_files == 0 && t.files > 0 ? 0 : 1;
  } catch (const std::exception& e) {
    static_cast<void>(std::fputs(e.what(), stderr));
    return 1;
  }
}
