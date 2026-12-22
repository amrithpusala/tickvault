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

}  // namespace

void FlatBook::apply(Side side, std::int64_t price, std::int64_t size) {
  if (side == Side::kBid) {
    apply_side<std::less<>>(bids_, price, size);
  } else {
    apply_side<std::greater<>>(asks_, price, size);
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
