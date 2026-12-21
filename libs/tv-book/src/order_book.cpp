#include "tv/book/order_book.hpp"

#include <cstddef>
#include <iterator>
#include <optional>

namespace tv {
namespace {

template <typename Map>
void apply_level(Map& map, Price price, Size size) {
  if (size.raw <= 0) {
    map.erase(price);
  } else {
    map.insert_or_assign(price, size);
  }
}

template <typename Map>
void truncate_map(Map& map, std::size_t depth) noexcept {
  if (map.size() <= depth) {
    return;
  }
  auto first_dropped = map.begin();
  std::advance(first_dropped, static_cast<std::ptrdiff_t>(depth));
  map.erase(first_dropped, map.end());
}

template <typename Map>
std::optional<OrderBook::Level> best(const Map& map) noexcept {
  if (map.empty()) {
    return std::nullopt;
  }
  return *map.begin();
}

}  // namespace

void OrderBook::clear() noexcept {
  bids_.clear();
  asks_.clear();
}

void OrderBook::apply(Side side, Price price, Size size) {
  if (side == Side::kBid) {
    apply_level(bids_, price, size);
  } else {
    apply_level(asks_, price, size);
  }
}

void OrderBook::truncate(std::size_t depth) noexcept {
  truncate_map(bids_, depth);
  truncate_map(asks_, depth);
}

std::optional<OrderBook::Level> OrderBook::best_bid() const noexcept {
  return best(bids_);
}
std::optional<OrderBook::Level> OrderBook::best_ask() const noexcept {
  return best(asks_);
}

}  // namespace tv
