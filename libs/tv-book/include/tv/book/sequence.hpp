// Sequence-gap detection.
#pragma once

#include <cstdint>
#include <expected>
#include <optional>

namespace tv {

// A break in a venue's message sequence. The book must be rebuilt from a fresh snapshot.
struct SeqGap {
  enum class Kind : std::uint8_t { kLinked, kCounter, kNoSnapshot };
  Kind kind = Kind::kNoSnapshot;
  std::int64_t expected = 0;
  std::int64_t got = 0;

  friend bool operator==(const SeqGap&, const SeqGap&) = default;
};

// OKX seqId/prevSeqId tracking for the `books` channel. From the OKX v5 docs:
// - A snapshot has prevSeqId == -1 and starts the chain.
// - Every later message's prevSeqId must equal the previous message's seqId.
// - Keepalives repeat the last id (seqId == prevSeqId); that still links.
// - After maintenance seqId may be smaller than prevSeqId; that also still links.
class LinkedSeq {
 public:
  void reset() noexcept { last_.reset(); }
  // Check one message. Snapshot messages always start a new chain.
  std::expected<void, SeqGap> check(bool snapshot, std::int64_t prev, std::int64_t cur) noexcept;

 private:
  std::optional<std::int64_t> last_;
};

// Strictly incrementing counter (Coinbase sequence_num, per connection).
//
// The first value seen is accepted as the start. Every later value must be exactly one more
// than the previous; anything else (skip, repeat, or going backwards) is a gap, because applying
// a stale level update would corrupt the book. The tracker then follows the new value.
class CounterSeq {
 public:
  void reset() noexcept { last_.reset(); }
  std::expected<void, SeqGap> check(std::uint64_t n) noexcept;

 private:
  std::optional<std::uint64_t> last_;
};

}  // namespace tv
