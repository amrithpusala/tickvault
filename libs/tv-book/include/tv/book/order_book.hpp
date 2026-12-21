// Aggregated price-level order book.
#pragma once

#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <utility>

namespace tv {

class OrderBook {
 public:
  using Level = std::pair<Price, Size>;
  // Bids iterate best (highest) first; asks iterate best (lowest) first.
  using BidMap = std::map<Price, Size, std::greater<>>;
  using AskMap = std::map<Price, Size, std::less<>>;

  void clear() noexcept;

  // Set the absolute size at `price`. A size of zero (or below) removes the level.
  void apply(Side side, Price price, Size size);

  // Keep only the best `depth` levels on each side.
  void truncate(std::size_t depth) noexcept;

  [[nodiscard]] const BidMap& bids() const noexcept { return bids_; }
  [[nodiscard]] const AskMap& asks() const noexcept { return asks_; }
  [[nodiscard]] std::optional<Level> best_bid() const noexcept;
  [[nodiscard]] std::optional<Level> best_ask() const noexcept;
  [[nodiscard]] bool empty() const noexcept { return bids_.empty() && asks_.empty(); }

  friend bool operator==(const OrderBook&, const OrderBook&) = default;

 private:
  BidMap bids_;
  AskMap asks_;
};

}  // namespace tv
