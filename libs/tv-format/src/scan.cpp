#include "tv/format/scan.hpp"

#include "tv/format/file.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <exception>
#include <expected>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

namespace tv::fmt {

unsigned scan_workers(std::size_t groups, unsigned threads) noexcept {
  const unsigned want = threads == 0 ? std::max(1U, std::thread::hardware_concurrency()) : threads;
  return static_cast<unsigned>(std::max<std::size_t>(1, std::min<std::size_t>(want, groups)));
}

std::expected<void, FormatError> for_each_group(const Reader& reader,
                                                std::span<const std::size_t> groups, unsigned mask,
                                                unsigned threads, const GroupVisitor& visit) {
  const unsigned workers = scan_workers(groups.size(), threads);
  std::atomic<std::size_t> next{0};
  std::atomic<bool> failed{false};
  std::mutex error_mu;
  std::optional<FormatError> error;

  const auto work = [&](unsigned worker) {
    GroupDecoder dec = reader.decoder();
    GroupColumns cols;
    while (!failed.load(std::memory_order_relaxed)) {
      const std::size_t k = next.fetch_add(1, std::memory_order_relaxed);
      if (k >= groups.size()) {
        return;
      }
      if (auto e = dec.read_columns(groups[k], mask, cols); !e) {
        const std::scoped_lock lock(error_mu);
        if (!error) {
          error = e.error();
        }
        failed.store(true, std::memory_order_relaxed);
        return;
      }
      visit(worker, groups[k], cols);
    }
  };

  std::vector<std::jthread> pool;
  if (workers > 1) {
    try {
      pool.reserve(workers - 1);
      for (unsigned w = 1; w < workers; ++w) {
        pool.emplace_back(work, w);
      }
    } catch (const std::exception&) {  // NOLINT(bugprone-empty-catch)
      // Out of threads (std::system_error) or memory: not an error. The workers already
      // running, and this thread, take the rest of the groups.
    }
  }
  work(0);
  pool.clear();  // join
  if (error) {
    return std::unexpected(*error);
  }
  return {};
}

}  // namespace tv::fmt
