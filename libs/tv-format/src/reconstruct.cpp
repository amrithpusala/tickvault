#include "tv/format/reconstruct.hpp"

#include "tv/core/event.hpp"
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
  info.groups_decoded = 1;
  info.events_applied = groups[g].first_row + updates_.size();
  const auto finish = [&] {
    if (depth > 0) {
      out.truncate(depth);
    }
    return info;
  };

  // A snapshot message in the prefix defines the whole book from there on.
  if (clears_) {
    out.clear();
    out.apply_events(updates_);
    return finish();
  }
  const auto snap = reader_->read_snapshot(g, out);
  if (!snap) {
    return std::unexpected(snap.error());
  }
  if (snap->complete()) {
    out.apply_events(updates_);
    return finish();
  }
  if (depth > 0) {
    const std::int64_t bid_floor = snap->bids_complete ? 0 : out.bids_worst_first().front().price;
    const std::int64_t ask_ceiling = snap->asks_complete ? 0 : out.asks_worst_first().front().price;
    out.apply_events(updates_);
    if (!snap->bids_complete) {
      out.drop_worse_than(Side::kBid, bid_floor);
    }
    if (!snap->asks_complete) {
      out.drop_worse_than(Side::kAsk, ask_ceiling);
    }
    if ((snap->bids_complete || out.bid_count() >= depth) &&
        (snap->asks_complete || out.ask_count() >= depth)) {
      return finish();
    }
  }

  // Keyframe path: the full book at the keyframe, then every event up to t.
  info.keyframe_path = true;
  const std::size_t k = groups[g].keyframe;
  const auto key = reader_->read_snapshot(k, out);
  if (!key) {
    return std::unexpected(key.error());
  }
  if (!key->complete()) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kCorrupt, .what = "keyframe"});
  }
  for (std::size_t h = k; h <= g; ++h) {
    // Every event before group g is included: its running max is <= start_key(g) <= t.
    const std::int64_t limit = h == g ? t : std::numeric_limits<std::int64_t>::max();
    if (auto r = load_prefix(h, limit); !r) {
      return std::unexpected(r.error());
    }
    out.apply_events(updates_);
  }
  info.groups_decoded = g - k + 2;
  return finish();
}

}  // namespace tv::fmt
