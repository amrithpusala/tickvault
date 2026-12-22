// Order book state at any recorded time.
//
// book_at(t) is the book after every event whose running-max recv_ts is <= t (file.hpp,
// "Time keys"). It takes the last row group starting at or before t, builds the book before it
// (the group's keyframe plus the diffs since, Reader::book_before) and replays the group's
// events up to t. A snapshot message inside that prefix replaces the book, so then nothing
// before it is read.
#pragma once

#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <vector>

namespace tv::fmt {

struct BookAtInfo {
  std::optional<std::size_t> group;  // row group holding t; nullopt if t precedes every event
  std::uint64_t events_applied = 0;  // events of the file the result includes
  std::size_t diffs_applied = 0;     // snapshot diffs merged onto the keyframe
};

class Reconstructor {
 public:
  explicit Reconstructor(Reader& reader) noexcept : reader_(&reader) {}

  // Replace `out` with the book at `t`: every level if `depth` is 0, else the best `depth`
  // levels per side.
  std::expected<BookAtInfo, FormatError> book_at(std::int64_t t, FlatBook& out,
                                                 std::size_t depth = 0);

 private:
  // Decode group g into updates_, keeping the prefix whose running-max recv_ts is <= t.
  // Sets clears_ if that prefix contains a snapshot message (which replaces the book).
  std::expected<void, FormatError> load_prefix(std::size_t g, std::int64_t t);

  Reader* reader_;
  GroupColumns cols_;
  std::vector<BookUpdate> updates_;
  bool clears_ = false;
};

}  // namespace tv::fmt
