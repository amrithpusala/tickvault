// tv-col query: answers about recorded book state, computed by replaying every event of a file
// through tv::OrderBook. This is the ground truth for the MCP eval, so it deliberately does not
// use tv::fmt::Reconstructor (book_at), the snapshot path the Python bindings use.
//
// "The book at t" is the book after every event whose running-max recv_ts is <= t, the same
// definition as book_at (tv/format/file.hpp, "Time keys").
#pragma once

#include "tv/book/order_book.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace tv::col {

// Replay `file` once and call `visit(i, book)` with the book at times[i], for each i in order.
// Precondition: `times` is sorted ascending.
std::expected<void, std::string> replay_at(
    const std::filesystem::path& file, std::span<const std::int64_t> times,
    const std::function<void(std::size_t, const OrderBook&)>& visit);

// (a + b) / 2 at the fixed-point scale, exactly: one more decimal than the inputs when a + b
// is odd ("100.000000005").
std::string format_half(std::int64_t a, std::int64_t b);

// sum / n at the fixed-point scale with 12 decimals, truncated toward zero.
std::string format_ratio(std::int64_t sum, std::int64_t n);

struct QueryArgs {
  std::string what;  // book | mid | spread | volume | feeds
  std::vector<std::string> pos;
  std::map<std::string, std::string> opts;  // --at, --depth, --from, --to, --step, --levels, --bps
};

// One JSON object (one line), or an error message. Usage errors start with "usage:".
std::expected<std::string, std::string> run_query(const QueryArgs& q);

}  // namespace tv::col
