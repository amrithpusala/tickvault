#include "tv/format/flat_book.hpp"

#include "tv/book/order_book.hpp"
#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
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

}  // namespace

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
