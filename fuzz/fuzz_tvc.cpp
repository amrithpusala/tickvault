// The .tvc reader on arbitrary file contents: open (trailer, footer), then every group's
// events and snapshot chain, then book_at at a few times. Errors are fine; crashes, sanitizer
// reports, hangs and books that aren't sorted are not.
#include "temp_file.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/reconstruct.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const auto& p = tv::fuzz::write_scratch(data, size, ".tvc");
  auto r = tv::fmt::Reader::open(p);
  if (!r) {
    return 0;
  }
  std::vector<tv::BookEvent> events;
  tv::fmt::FlatBook book;
  std::int64_t lo = std::numeric_limits<std::int64_t>::max();
  std::int64_t hi = std::numeric_limits<std::int64_t>::min();
  for (std::size_t g = 0; g < r->groups().size(); ++g) {
    lo = std::min(lo, r->groups()[g].start_key);
    hi = std::max(hi, r->groups()[g].end_key);
    events.clear();
    static_cast<void>(r->read_events(g, events));
    if (r->book_before(g, book) && !book.valid()) {
      std::abort();
    }
  }
  tv::fmt::Reconstructor rec(*r);
  for (const std::int64_t t : {lo, hi, lo / 2 + hi / 2, std::numeric_limits<std::int64_t>::max()}) {
    for (const std::size_t depth : {std::size_t{0}, std::size_t{3}}) {
      if (rec.book_at(t, book, depth) && !book.valid()) {
        std::abort();
      }
    }
  }
  return 0;
}
