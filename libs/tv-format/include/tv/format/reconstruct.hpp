// Order book state at any recorded time.
//
// book_at(t) is the book after every event whose running-max recv_ts is <= t (file.hpp,
// "Time keys"). Two paths:
//   - Group path: the snapshot of the last row group starting at or before t, plus that
//     group's events up to t. Used when the snapshot is complete (a keyframe), and for
//     depth-limited queries when enough exact levels survive (see below).
//   - Keyframe path: the group's keyframe snapshot plus every event from there to t.
//
// Why a depth-limited result from a top-of-book snapshot is exact: an incomplete side holds
// every level at or better than its worst stored price P. Replaying events from there leaves
// every level at or better than P exact; levels worse than P may be missing, so they are
// dropped. If at least `depth` levels remain on each side, the best `depth` are the true ones.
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
  std::size_t groups_decoded = 0;    // row groups whose columns were decoded
  bool keyframe_path = false;        // the group's own snapshot wasn't enough
};

class Reconstructor {
 public:
  explicit Reconstructor(Reader& reader) noexcept : reader_(&reader) {}

  // Replace `out` with the book at `t`: every level if `depth` is 0, else the best `depth`
  // levels per side (fewer only if the book has fewer).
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
