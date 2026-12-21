#include "tv/book/sequence.hpp"

#include <cstdint>
#include <expected>

namespace tv {

std::expected<void, SeqGap> LinkedSeq::check(bool snapshot, std::int64_t prev,
                                             std::int64_t cur) noexcept {
  if (snapshot) {
    last_ = cur;
    return {};
  }
  if (!last_) {
    return std::unexpected(SeqGap{.kind = SeqGap::Kind::kNoSnapshot, .expected = 0, .got = prev});
  }
  if (*last_ != prev) {
    return std::unexpected(SeqGap{.kind = SeqGap::Kind::kLinked, .expected = *last_, .got = prev});
  }
  last_ = cur;
  return {};
}

std::expected<void, SeqGap> CounterSeq::check(std::uint64_t n) noexcept {
  const std::optional<std::uint64_t> last = last_;
  last_ = n;
  if (!last || n == *last + 1) {
    return {};
  }
  return std::unexpected(SeqGap{.kind = SeqGap::Kind::kCounter,
                                .expected = static_cast<std::int64_t>(*last + 1),
                                .got = static_cast<std::int64_t>(n)});
}

}  // namespace tv
