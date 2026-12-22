// Order book state at any recorded time.
//
// book_at(t) is the book after every event whose running-max recv_ts is <= t (file.hpp,
// "Time keys"). It loads the snapshot of the last row group starting at or before t and replays
// that group's events up to t, so its cost is bounded by one snapshot plus one group.
#pragma once

#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>

namespace tv::fmt {

struct BookAtInfo {
  std::optional<std::size_t> group;  // row group used; nullopt if t precedes every event
  std::size_t replayed = 0;          // events applied after the snapshot
  std::uint64_t events_applied = 0;  // events of the file the result includes
};

class Reconstructor {
 public:
  explicit Reconstructor(Reader& reader) noexcept : reader_(&reader) {}

  // Replace `out` with the book at `t`.
  std::expected<BookAtInfo, FormatError> book_at(std::int64_t t, FlatBook& out);

 private:
  Reader* reader_;
  GroupColumns cols_;
};

}  // namespace tv::fmt
