#include "tv/book/order_book.hpp"

#include "tv/testing/rapidcheck.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace tv {
namespace {

using Lv = OrderBook::Level;

std::vector<std::int64_t> prices(const auto& side) {
  std::vector<std::int64_t> out;
  out.reserve(side.size());
  for (const auto& [p, s] : side) {
    out.push_back(p.raw);
  }
  return out;
}

TEST(OrderBook, ApplyInsertUpdateDelete) {
  OrderBook b;
  b.apply(Side::kBid, Price{100}, Size{5});
  b.apply(Side::kBid, Price{101}, Size{1});
  b.apply(Side::kAsk, Price{103}, Size{2});
  b.apply(Side::kAsk, Price{102}, Size{7});
  EXPECT_EQ(b.best_bid(), (Lv{Price{101}, Size{1}}));
  EXPECT_EQ(b.best_ask(), (Lv{Price{102}, Size{7}}));

  b.apply(Side::kBid, Price{101}, Size{9});
  EXPECT_EQ(b.best_bid(), (Lv{Price{101}, Size{9}}));

  b.apply(Side::kBid, Price{101}, Size{0});
  EXPECT_EQ(b.best_bid(), (Lv{Price{100}, Size{5}}));

  // Deleting a level that doesn't exist is a no-op.
  b.apply(Side::kAsk, Price{999}, Size{0});
  EXPECT_EQ(b.asks().size(), 2U);
}

TEST(OrderBook, IterationOrder) {
  OrderBook b;
  for (const std::int64_t v : {3, 1, 2}) {
    b.apply(Side::kBid, Price{v}, Size{1});
    b.apply(Side::kAsk, Price{v + 10}, Size{1});
  }
  EXPECT_EQ(prices(b.bids()), (std::vector<std::int64_t>{3, 2, 1}));
  EXPECT_EQ(prices(b.asks()), (std::vector<std::int64_t>{11, 12, 13}));
}

TEST(OrderBook, TruncateKeepsBestLevels) {
  OrderBook b;
  for (std::int64_t v = 1; v <= 5; ++v) {
    b.apply(Side::kBid, Price{v}, Size{1});
    b.apply(Side::kAsk, Price{v + 10}, Size{1});
  }
  b.truncate(2);
  EXPECT_EQ(prices(b.bids()), (std::vector<std::int64_t>{5, 4}));
  EXPECT_EQ(prices(b.asks()), (std::vector<std::int64_t>{11, 12}));
  b.truncate(10);
  EXPECT_EQ(b.bids().size(), 2U);
}

TEST(OrderBook, ClearAndEmpty) {
  OrderBook b;
  EXPECT_TRUE(b.empty());
  EXPECT_FALSE(b.best_bid().has_value());
  b.apply(Side::kAsk, Price{1}, Size{1});
  EXPECT_FALSE(b.empty());
  b.clear();
  EXPECT_TRUE(b.empty());
}

// The book always equals the last nonzero write per (side, price).
RC_GTEST_PROP(OrderBookProp, MatchesReferenceModel, ()) {
  const auto ops = *rc::gen::container<std::vector<std::tuple<bool, std::int64_t, std::int64_t>>>(
      rc::gen::tuple(rc::gen::arbitrary<bool>(), rc::gen::inRange<std::int64_t>(0, 20),
                     rc::gen::inRange<std::int64_t>(0, 4)));
  OrderBook b;
  std::map<std::pair<bool, std::int64_t>, std::int64_t> model;
  for (const auto& [ask, price, size] : ops) {
    b.apply(ask ? Side::kAsk : Side::kBid, Price{price}, Size{size});
    if (size == 0) {
      model.erase({ask, price});
    } else {
      model[{ask, price}] = size;
    }
  }
  RC_ASSERT(b.bids().size() + b.asks().size() == model.size());
  for (const auto& [p, s] : b.bids()) {
    RC_ASSERT(model.at({false, p.raw}) == s.raw);
  }
  for (const auto& [p, s] : b.asks()) {
    RC_ASSERT(model.at({true, p.raw}) == s.raw);
  }
}

}  // namespace
}  // namespace tv
