// Price-level book stored as two sorted vectors, for reconstruction and snapshots.
//
// tv::OrderBook (std::map) costs a node allocation per level, so loading a 37k-level Coinbase
// snapshot into it takes milliseconds. Here each side is a contiguous vector ordered worst to
// best, so the best level is at the back: most updates land near the top of the book, where an
// insert or erase moves only a few elements, and a snapshot loads with one bulk copy.
#pragma once

#include "tv/book/order_book.hpp"
#include "tv/core/event.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace tv::fmt {

struct FlatLevel {
  std::int64_t price = 0;
  std::int64_t size = 0;
  friend bool operator==(const FlatLevel&, const FlatLevel&) = default;
};

class FlatBook {
 public:
  void clear() noexcept {
    bids_.clear();
    asks_.clear();
  }

  // Set the absolute size at `price`; a size of zero (or below) removes the level.
  void apply(Side side, std::int64_t price, std::int64_t size);

  // Apply one event with BookTracker's semantics: the first event of a snapshot message
  // (kSnapshot | kBatchStart) replaces the book.
  void apply_event(Side side, std::int64_t price, std::int64_t size, std::uint8_t event_flags) {
    if ((event_flags & flags::kSnapshot) != 0 && (event_flags & flags::kBatchStart) != 0) {
      clear();
    }
    apply(side, price, size);
  }

  // Levels worst to best: bids ascending by price, asks descending.
  [[nodiscard]] std::span<const FlatLevel> bids_worst_first() const noexcept { return bids_; }
  [[nodiscard]] std::span<const FlatLevel> asks_worst_first() const noexcept { return asks_; }
  [[nodiscard]] std::size_t bid_count() const noexcept { return bids_.size(); }
  [[nodiscard]] std::size_t ask_count() const noexcept { return asks_.size(); }
  [[nodiscard]] bool empty() const noexcept { return bids_.empty() && asks_.empty(); }

  // The i-th best level of a side (0 = best). Precondition: i < count.
  [[nodiscard]] const FlatLevel& bid(std::size_t i) const noexcept {
    return bids_[bids_.size() - 1 - i];
  }
  [[nodiscard]] const FlatLevel& ask(std::size_t i) const noexcept {
    return asks_[asks_.size() - 1 - i];
  }

  // Replace a side with levels given worst to best. Used by the snapshot decoder.
  std::vector<FlatLevel>& mutable_bids() noexcept { return bids_; }
  std::vector<FlatLevel>& mutable_asks() noexcept { return asks_; }

  // Sorted and positive on both sides, no duplicate prices.
  [[nodiscard]] bool valid() const noexcept;

  [[nodiscard]] OrderBook to_order_book() const;

  friend bool operator==(const FlatBook&, const FlatBook&) = default;

 private:
  std::vector<FlatLevel> bids_;  // ascending price: best bid last
  std::vector<FlatLevel> asks_;  // descending price: best ask last
};

}  // namespace tv::fmt
