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

// One update for FlatBook::apply_events: an event's book fields.
struct BookUpdate {
  std::int64_t price = 0;
  std::int64_t size = 0;
  Side side = Side::kBid;
  std::uint8_t flags = 0;
};

struct FlatLevel {
  std::int64_t price = 0;
  std::int64_t size = 0;
  friend bool operator==(const FlatLevel&, const FlatLevel&) = default;
};

// The net effect of a run of updates without a snapshot clear: every price the run touched on
// each side, worst to best, with its final size (0: the level was removed).
struct BookDiff {
  std::vector<FlatLevel> bids;
  std::vector<FlatLevel> asks;
  [[nodiscard]] std::size_t size() const noexcept { return bids.size() + asks.size(); }
  void clear() noexcept {
    bids.clear();
    asks.clear();
  }
  friend bool operator==(const BookDiff&, const BookDiff&) = default;
};

// Replace `out` with the net effect of `updates`. Precondition: no update clears the book
// (kSnapshot | kBatchStart); such a run is not a diff.
void collapse(std::span<const BookUpdate> updates, BookDiff& out);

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

  // Apply `updates` in order, exactly as apply_event() on each would, but as one sort and one
  // merge: O(n log n + book) however the updates are ordered. apply() costs O(book) per insert
  // far from the top, which is quadratic for a 37k-level Coinbase snapshot sent best first.
  void apply_events(std::span<const BookUpdate> updates);

  // Apply diffs in order (a later diff wins at the same price): the diffs are merged with each
  // other pairwise, then into the book once per side, so the book is copied once, not per diff.
  void apply_diffs(std::span<const BookDiff> diffs);

  // Keep only the best `depth` levels of each side.
  void truncate(std::size_t depth) noexcept;
  // Remove levels strictly worse than `price` on one side (lower bids, higher asks).
  void drop_worse_than(Side side, std::int64_t price) noexcept;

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

  // Same levels on both sides (scratch space is not compared).
  friend bool operator==(const FlatBook& a, const FlatBook& b) noexcept {
    return a.bids_ == b.bids_ && a.asks_ == b.asks_;
  }

 private:
  std::vector<FlatLevel> bids_;  // ascending price: best bid last
  std::vector<FlatLevel> asks_;  // descending price: best ask last
  // Scratch for apply_events, kept to avoid reallocating per call.
  struct Pending {
    std::int64_t price = 0;
    std::int64_t size = 0;
    std::uint32_t order = 0;
  };
  std::vector<Pending> pending_;
  std::vector<FlatLevel> merged_;
  std::vector<FlatLevel> diff_ops_;
  std::vector<FlatLevel> diff_tmp_;
  std::vector<std::size_t> diff_bounds_;
};

}  // namespace tv::fmt
