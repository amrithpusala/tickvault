#include "tv/format/reconstruct.hpp"

#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <limits>

namespace tv::fmt {

std::expected<BookAtInfo, FormatError> Reconstructor::book_at(std::int64_t t, FlatBook& out) {
  const auto groups = reader_->groups();
  BookAtInfo info;
  // First group whose start key is past t; the one before it holds t.
  const auto it = std::ranges::upper_bound(groups, t, {}, &GroupInfo::start_key);
  if (it == groups.begin()) {
    out.clear();
    return info;
  }
  const auto g = static_cast<std::size_t>(std::distance(groups.begin(), it) - 1);
  const GroupInfo& group = groups[g];
  info.group = g;
  if (auto r = reader_->read_snapshot(g, out); !r) {
    return std::unexpected(r.error());
  }
  if (auto r =
          reader_->read_columns(g, cols::kMeta | cols::kRecvTs | cols::kPrice | cols::kSize, cols_);
      !r) {
    return std::unexpected(r.error());
  }
  std::int64_t running = g == 0 ? std::numeric_limits<std::int64_t>::min() : groups[g - 1].end_key;
  std::size_t i = 0;
  for (; i < cols_.rows; ++i) {
    running = std::max(running, cols_.recv_ts[i]);
    if (running > t) {
      break;
    }
    out.apply_event(cols_.side(i), cols_.price[i], cols_.size[i], cols_.flags(i));
  }
  info.replayed = i;
  info.events_applied = group.first_row + i;
  return info;
}

}  // namespace tv::fmt
