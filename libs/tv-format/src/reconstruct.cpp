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

std::expected<void, FormatError> Reconstructor::load_prefix(std::size_t g, std::int64_t t) {
  const auto groups = reader_->groups();
  if (auto r =
          reader_->read_columns(g, cols::kMeta | cols::kRecvTs | cols::kPrice | cols::kSize, cols_);
      !r) {
    return r;
  }
  std::int64_t running = g == 0 ? std::numeric_limits<std::int64_t>::min() : groups[g - 1].end_key;
  clears_ = false;
  std::size_t n = 0;
  for (; n < cols_.rows; ++n) {
    running = std::max(running, cols_.recv_ts[n]);
    if (running > t) {
      break;
    }
    const std::uint8_t f = cols_.flags(n);
    clears_ = clears_ || ((f & flags::kSnapshot) != 0 && (f & flags::kBatchStart) != 0);
  }
  updates_.resize(n);
  for (std::size_t k = 0; k < n; ++k) {
    updates_[k] = BookUpdate{.price = cols_.price[k],
                             .size = cols_.size[k],
                             .side = cols_.side(k),
                             .flags = cols_.flags(k)};
  }
  return {};
}

std::expected<BookAtInfo, FormatError> Reconstructor::book_at(std::int64_t t, FlatBook& out,
                                                              std::size_t depth) {
  const auto groups = reader_->groups();
  BookAtInfo info;
  // First group whose start key is past t; the one before it holds t.
  const auto it = std::ranges::upper_bound(groups, t, {}, &GroupInfo::start_key);
  if (it == groups.begin()) {
    out.clear();
    return info;
  }
  const auto g = static_cast<std::size_t>(std::distance(groups.begin(), it) - 1);
  info.group = g;
  if (auto r = load_prefix(g, t); !r) {
    return std::unexpected(r.error());
  }
  info.events_applied = groups[g].first_row + updates_.size();
  if (clears_) {
    // A snapshot message in the prefix defines the whole book from there on.
    out.clear();
    out.apply_events(updates_);
  } else {
    // Keyframe, diffs and the group's replay in one merge.
    if (auto r = reader_->book_before(g, out, updates_); !r) {
      return std::unexpected(r.error());
    }
    info.diffs_applied = g - groups[g].keyframe;
  }
  if (depth > 0) {
    out.truncate(depth);
  }
  return info;
}

}  // namespace tv::fmt
