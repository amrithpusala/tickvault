// Decoding many row groups on several threads.
#pragma once

#include "tv/format/file.hpp"

#include <cstddef>
#include <expected>
#include <functional>
#include <span>

namespace tv::fmt {

// Called on the decoding thread for each group: `worker` (below the thread count used) lets
// the caller keep per-thread accumulators without locks.
using GroupVisitor =
    std::function<void(unsigned worker, std::size_t group, const GroupColumns& cols)>;

// The number of workers for_each_group would use for this many groups and threads (0: one
// per hardware thread). Size per-worker state with it.
[[nodiscard]] unsigned scan_workers(std::size_t groups, unsigned threads) noexcept;

// Decode the `mask` columns of each group in `groups` and visit it. Groups are handed out in
// order from a shared counter, so visits run in no fixed order. The calling thread is worker 0;
// if a thread can't be started the others do its share. Stops at the first error and returns it.
// No other call may use `reader` until this returns.
std::expected<void, FormatError> for_each_group(const Reader& reader,
                                                std::span<const std::size_t> groups, unsigned mask,
                                                unsigned threads, const GroupVisitor& visit);

}  // namespace tv::fmt
