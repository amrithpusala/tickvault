#include "tv/format/flat_book.hpp"

#include "tv/book/order_book.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <utility>
#include <vector>

namespace tv::fmt {
namespace {

// `Before` orders worst to best: std::less for bids, std::greater for asks.
template <typename Before>
void apply_side(std::vector<FlatLevel>& levels, std::int64_t price, std::int64_t size) {
  const Before before;
  // Most updates are near the best price, at the back. Search the top few levels linearly
  // before falling back to a binary search over the whole side.
  constexpr std::size_t kLinear = 8;
  auto it = levels.end();
  std::size_t steps = 0;
  while (it != levels.begin() && steps < kLinear && before(price, (it - 1)->price)) {
    --it;
    ++steps;
  }
  if (steps == kLinear) {
    it = std::lower_bound(levels.begin(), it, price,
                          [&](const FlatLevel& l, std::int64_t p) { return before(l.price, p); });
  } else if (it != levels.begin() && (it - 1)->price == price) {
    --it;
  }
  const bool found = it != levels.end() && it->price == price;
  if (size <= 0) {
    if (found) {
      levels.erase(it);
    }
  } else if (found) {
    it->size = size;
  } else {
    levels.insert(it, FlatLevel{.price = price, .size = size});
  }
}

template <typename Before>
bool side_valid(const std::vector<FlatLevel>& levels) {
  const Before before;
  for (std::size_t i = 0; i < levels.size(); ++i) {
    if (levels[i].size <= 0 || (i > 0 && !before(levels[i - 1].price, levels[i].price))) {
      return false;
    }
  }
  return true;
}

// Merge `ops` (sorted worst to best by price, then by arrival; the last op per price wins)
// into `levels` (worst to best), writing into `out`.
template <typename Before, typename Op>
void merge_side(const std::vector<FlatLevel>& levels, const std::vector<Op>& ops,
                std::vector<FlatLevel>& out) {
  const Before before;
  out.clear();
  out.reserve(levels.size() + ops.size());
  std::size_t i = 0;
  std::size_t j = 0;
  while (j < ops.size()) {
    // Collapse a run of ops at one price to its last.
    std::size_t last = j;
    while (last + 1 < ops.size() && ops[last + 1].price == ops[j].price) {
      ++last;
    }
    const std::int64_t price = ops[last].price;
    while (i < levels.size() && before(levels[i].price, price)) {
      out.push_back(levels[i++]);
    }
    if (i < levels.size() && levels[i].price == price) {
      ++i;  // replaced (or removed) by the op
    }
    if (ops[last].size > 0) {
      out.push_back(FlatLevel{.price = price, .size = ops[last].size});
    }
    j = last + 1;
  }
  out.insert(out.end(), levels.begin() + static_cast<std::ptrdiff_t>(i), levels.end());
}

// Merge two diff sides (each sorted worst to best, unique prices) onto the end of `out`; `b`
// wins at equal prices.
template <typename Before>
void override_merge(std::span<const FlatLevel> a, std::span<const FlatLevel> b,
                    std::vector<FlatLevel>& out) {
  // Branchless: interleaved prices make a compare-and-branch merge mispredict about half the
  // time. Each step writes one candidate and advances by flags.
  const Before before;
  const std::size_t base = out.size();
  out.resize(base + a.size() + b.size());
  FlatLevel* dst = out.data() + base;
  std::size_t n = 0;
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < a.size() && j < b.size()) {
    const bool take_a = before(a[i].price, b[j].price);
    const bool same = a[i].price == b[j].price;
    dst[n++] = take_a ? a[i] : b[j];
    i += static_cast<std::size_t>(take_a || same);
    j += static_cast<std::size_t>(!take_a);
  }
  for (; i < a.size(); ++i) {
    dst[n++] = a[i];
  }
  for (; j < b.size(); ++j) {
    dst[n++] = b[j];
  }
  out.resize(base + n);
}

// Apply `ops` (worst to best, unique prices, size 0 = remove) to `levels`, into `out`.
template <typename Before>
void apply_unique_ops(const std::vector<FlatLevel>& levels, const std::vector<FlatLevel>& ops,
                      std::vector<FlatLevel>& out) {
  const Before before;
  out.resize(levels.size() + ops.size());
  FlatLevel* dst = out.data();
  std::size_t n = 0;
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < levels.size() && j < ops.size()) {
    const bool take_level = before(levels[i].price, ops[j].price);
    const bool same = levels[i].price == ops[j].price;
    dst[n] = take_level ? levels[i] : ops[j];
    n += static_cast<std::size_t>(take_level || ops[j].size > 0);
    i += static_cast<std::size_t>(take_level || same);
    j += static_cast<std::size_t>(!take_level);
  }
  for (; i < levels.size(); ++i) {
    dst[n++] = levels[i];
  }
  for (; j < ops.size(); ++j) {
    dst[n] = ops[j];
    n += static_cast<std::size_t>(ops[j].size > 0);
  }
  out.resize(n);
}

// Combine one side of every diff into `out`, later diffs winning. Bottom-up pairwise rounds
// between two reused buffers (runs stay in diff order, so the later run is always `b`); the
// first round reads the diffs in place.
template <typename Before, typename Pick>
void combine(std::span<const BookDiff> diffs, Pick pick, std::vector<FlatLevel>& out,
             std::vector<FlatLevel>& tmp, std::vector<std::size_t>& bounds) {
  std::vector<std::span<const FlatLevel>> runs;
  runs.reserve(diffs.size());
  for (const BookDiff& d : diffs) {
    if (!pick(d).empty()) {
      runs.emplace_back(pick(d));
    }
  }
  out.clear();
  if (runs.empty()) {
    return;
  }
  if (runs.size() == 1) {
    out.assign(runs.front().begin(), runs.front().end());
    return;
  }
  std::vector<FlatLevel>* dst = &out;
  std::vector<FlatLevel>* src = &tmp;
  while (runs.size() > 1) {
    std::size_t total = 0;
    for (const auto& r : runs) {
      total += r.size();
    }
    dst->clear();
    dst->reserve(total);
    bounds.clear();
    for (std::size_t k = 0; k < runs.size(); k += 2) {
      if (k + 1 < runs.size()) {
        override_merge<Before>(runs[k], runs[k + 1], *dst);
      } else {
        dst->insert(dst->end(), runs[k].begin(), runs[k].end());
      }
      bounds.push_back(dst->size());
    }
    runs.clear();
    std::size_t begin = 0;
    for (const std::size_t end : bounds) {
      runs.emplace_back(dst->data() + begin, end - begin);
      begin = end;
    }
    std::swap(dst, src);
  }
  // The last round wrote into *src (after the swap).
  if (src != &out) {
    out.swap(*src);
  }
}

template <typename Before>
void collapse_side(std::span<const BookUpdate> updates, Side side, std::vector<FlatLevel>& out) {
  struct Op {
    std::int64_t price = 0;
    std::int64_t size = 0;
    std::uint32_t order = 0;
  };
  std::vector<Op> ops;
  for (std::size_t k = 0; k < updates.size(); ++k) {
    if (updates[k].side == side) {
      ops.push_back(Op{.price = updates[k].price,
                       .size = std::max<std::int64_t>(0, updates[k].size),
                       .order = static_cast<std::uint32_t>(k)});
    }
  }
  const Before before;
  std::ranges::sort(ops, [&](const Op& a, const Op& b) {
    return before(a.price, b.price) || (a.price == b.price && a.order < b.order);
  });
  out.clear();
  for (std::size_t k = 0; k < ops.size(); ++k) {
    if (k + 1 < ops.size() && ops[k + 1].price == ops[k].price) {
      continue;  // a later op at this price wins
    }
    out.push_back(FlatLevel{.price = ops[k].price, .size = ops[k].size});
  }
}

}  // namespace

void collapse(std::span<const BookUpdate> updates, BookDiff& out) {
  collapse_side<std::less<>>(updates, Side::kBid, out.bids);
  collapse_side<std::greater<>>(updates, Side::kAsk, out.asks);
}

void FlatBook::apply_diffs(std::span<const BookDiff> diffs) {
  auto& ops = diff_ops_;
  combine<std::less<>>(
      diffs, [](const BookDiff& d) -> const std::vector<FlatLevel>& { return d.bids; }, ops,
      diff_tmp_, diff_bounds_);
  if (!ops.empty()) {
    apply_unique_ops<std::less<>>(bids_, ops, merged_);
    bids_.swap(merged_);
  }
  combine<std::greater<>>(
      diffs, [](const BookDiff& d) -> const std::vector<FlatLevel>& { return d.asks; }, ops,
      diff_tmp_, diff_bounds_);
  if (!ops.empty()) {
    apply_unique_ops<std::greater<>>(asks_, ops, merged_);
    asks_.swap(merged_);
  }
}

void FlatBook::apply_events(std::span<const BookUpdate> updates) {
  // Only the last clearing event matters: everything before it is wiped.
  std::size_t from = 0;
  for (std::size_t k = updates.size(); k > 0; --k) {
    const std::uint8_t f = updates[k - 1].flags;
    if ((f & flags::kSnapshot) != 0 && (f & flags::kBatchStart) != 0) {
      from = k - 1;
      clear();
      break;
    }
  }
  const auto run = updates.subspan(from);
  const auto side_pass = [&]<typename Before>(Side side, std::vector<FlatLevel>& levels) {
    pending_.clear();
    for (std::size_t k = 0; k < run.size(); ++k) {
      if (run[k].side == side) {
        pending_.push_back(Pending{
            .price = run[k].price, .size = run[k].size, .order = static_cast<std::uint32_t>(k)});
      }
    }
    if (pending_.empty()) {
      return;
    }
    const Before before;
    std::ranges::sort(pending_, [&](const Pending& a, const Pending& b) {
      return before(a.price, b.price) || (a.price == b.price && a.order < b.order);
    });
    merge_side<Before>(levels, pending_, merged_);
    levels.swap(merged_);
  };
  side_pass.template operator()<std::less<>>(Side::kBid, bids_);
  side_pass.template operator()<std::greater<>>(Side::kAsk, asks_);
}

void FlatBook::apply(Side side, std::int64_t price, std::int64_t size) {
  if (side == Side::kBid) {
    apply_side<std::less<>>(bids_, price, size);
  } else {
    apply_side<std::greater<>>(asks_, price, size);
  }
}

void FlatBook::truncate(std::size_t depth) noexcept {
  for (auto* side : {&bids_, &asks_}) {
    if (side->size() > depth) {
      side->erase(side->begin(), side->end() - static_cast<std::ptrdiff_t>(depth));
    }
  }
}

void FlatBook::drop_worse_than(Side side, std::int64_t price) noexcept {
  if (side == Side::kBid) {
    const auto it = std::ranges::lower_bound(bids_, price, std::less<>{}, &FlatLevel::price);
    bids_.erase(bids_.begin(), it);
  } else {
    const auto it = std::ranges::lower_bound(asks_, price, std::greater<>{}, &FlatLevel::price);
    asks_.erase(asks_.begin(), it);
  }
}

bool FlatBook::valid() const noexcept {
  return side_valid<std::less<>>(bids_) && side_valid<std::greater<>>(asks_);
}

OrderBook FlatBook::to_order_book() const {
  OrderBook b;
  for (const FlatLevel& l : bids_) {
    b.apply(Side::kBid, Price{l.price}, Size{l.size});
  }
  for (const FlatLevel& l : asks_) {
    b.apply(Side::kAsk, Price{l.price}, Size{l.size});
  }
  return b;
}

}  // namespace tv::fmt
