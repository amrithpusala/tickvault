#include "layout.hpp"

#include "tv/core/event.hpp"
#include "tv/format/block.hpp"
#include "tv/format/column.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/varint.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace tv::fmt::detail {
namespace {

std::unexpected<FormatError> corrupt(std::string_view what) {
  return std::unexpected(FormatError{.kind = FormatError::Kind::kCorrupt, .what = what});
}

}  // namespace

std::uint8_t seq_tag(const Seq& s) noexcept {
  return static_cast<std::uint8_t>(s.index());
}

std::uint8_t make_meta(Side side, std::uint8_t event_flags, std::uint8_t tag,
                       bool changed) noexcept {
  return static_cast<std::uint8_t>(
      (side == Side::kAsk ? meta::kSideBit : 0U) |
      ((static_cast<unsigned>(event_flags) << meta::kFlagsShift) & meta::kFlagsMask) |
      ((static_cast<unsigned>(tag) << meta::kSeqTagShift) & meta::kSeqTagMask) |
      (changed ? meta::kSeqChanged : 0U));
}

void put_seq(const Seq& s, std::uint64_t& last_counter, std::int64_t& last_cur,
             std::vector<std::uint8_t>& out) {
  if (const auto* c = std::get_if<SeqChecksum>(&s)) {
    put_fixed(out, c->crc);
  } else if (const auto* n = std::get_if<SeqCounter>(&s)) {
    put_svarint(out, static_cast<std::int64_t>(n->n - last_counter));
    last_counter = n->n;
  } else if (const auto* l = std::get_if<SeqLinked>(&s)) {
    put_svarint(out, wrap_sub(l->prev, last_cur));
    put_svarint(out, wrap_sub(l->cur, l->prev));
    last_cur = l->cur;
  }
}

std::expected<void, ColumnError> decode_seq(std::span<const std::uint8_t> meta_col,
                                            std::span<const std::uint8_t> bytes,
                                            std::vector<Seq>& out) {
  out.resize(meta_col.size());
  ByteReader r(bytes);
  Seq prev = SeqNone{};
  std::uint64_t last_counter = 0;
  std::int64_t last_cur = 0;
  for (std::size_t i = 0; i < meta_col.size(); ++i) {
    const auto tag = static_cast<std::uint8_t>(
        (static_cast<unsigned>(meta_col[i]) & meta::kSeqTagMask) >> meta::kSeqTagShift);
    if ((meta_col[i] & meta::kSeqChanged) == 0) {
      if (seq_tag(prev) != tag) {
        return std::unexpected(ColumnError::kEncoding);
      }
      out[i] = prev;
      continue;
    }
    switch (tag) {
      case 0:
        prev = SeqNone{};
        break;
      case 1: {
        const auto crc = r.fixed<std::uint32_t>();
        if (!crc) {
          return std::unexpected(ColumnError::kTruncated);
        }
        prev = SeqChecksum{*crc};
        break;
      }
      case 2: {
        const auto d = r.svarint();
        if (!d) {
          return std::unexpected(ColumnError::kTruncated);
        }
        last_counter += static_cast<std::uint64_t>(*d);
        prev = SeqCounter{last_counter};
        break;
      }
      default: {
        const auto dp = r.svarint();
        const auto dc = dp ? r.svarint() : dp;
        if (!dp || !dc) {
          return std::unexpected(ColumnError::kTruncated);
        }
        const std::int64_t p = wrap_add(last_cur, *dp);
        last_cur = wrap_add(p, *dc);
        prev = SeqLinked{.prev = p, .cur = last_cur};
        break;
      }
    }
    out[i] = prev;
  }
  if (!r.done()) {
    return std::unexpected(ColumnError::kTrailing);
  }
  return {};
}

namespace {

void encode_levels(std::uint8_t kind, std::span<const FlatLevel> bids,
                   std::span<const FlatLevel> asks, std::vector<std::uint8_t>& out) {
  std::vector<std::int64_t> prices;
  std::vector<std::int64_t> sizes;
  prices.reserve(bids.size() + asks.size());
  sizes.reserve(bids.size() + asks.size());
  for (const auto side : {bids, asks}) {
    for (const FlatLevel& l : side) {
      prices.push_back(l.price);
      sizes.push_back(l.size);
    }
  }
  std::vector<std::uint8_t> price_bytes;
  // Stream bodies: a 37k-level Coinbase keyframe decodes in about half the time of varints.
  encode_ints(prices, IntEncoding::kDelta, false, {}, price_bytes, true);
  out.push_back(kind);
  put_varint(out, bids.size());
  put_varint(out, asks.size());
  put_varint(out, price_bytes.size());
  out.insert(out.end(), price_bytes.begin(), price_bytes.end());
  encode_ints(sizes, IntEncoding::kPlain, false, {}, out, true);
}

// Sorted worst to best with unique prices; sizes positive (full) or non-negative (diff).
template <typename Before>
bool levels_valid(const std::vector<FlatLevel>& v, bool allow_zero) {
  const Before before;
  for (std::size_t i = 0; i < v.size(); ++i) {
    if (v[i].size < 0 || (v[i].size == 0 && !allow_zero) ||
        (i > 0 && !before(v[i - 1].price, v[i].price))) {
      return false;
    }
  }
  return true;
}

}  // namespace

void encode_full_snapshot(const FlatBook& book, std::vector<std::uint8_t>& out) {
  encode_levels(static_cast<std::uint8_t>(SnapshotKind::kFull), book.bids_worst_first(),
                book.asks_worst_first(), out);
}

void encode_diff_snapshot(const BookDiff& diff, std::vector<std::uint8_t>& out) {
  encode_levels(static_cast<std::uint8_t>(SnapshotKind::kDiff), diff.bids, diff.asks, out);
}

std::expected<SnapshotKind, ColumnError> decode_snapshot(std::span<const std::uint8_t> bytes,
                                                         FlatBook& full, BookDiff& diff) {
  ByteReader r(bytes);
  const auto kind = r.fixed<std::uint8_t>();
  if (!kind) {
    return std::unexpected(ColumnError::kTruncated);
  }
  if (*kind > static_cast<std::uint8_t>(SnapshotKind::kDiff)) {
    return std::unexpected(ColumnError::kEncoding);
  }
  const auto nb = r.varint();
  const auto na = nb ? r.varint() : nb;
  const auto plen = na ? r.varint() : na;
  if (!plen) {
    return std::unexpected(ColumnError::kTruncated);
  }
  // Every level takes at least one byte in each column.
  if (*nb > r.remaining() || *na > r.remaining() - *nb || *plen > r.remaining()) {
    return std::unexpected(ColumnError::kTruncated);
  }
  const std::size_t n = *nb + *na;
  const auto price_bytes = r.bytes(*plen);
  const auto size_bytes = r.bytes(r.remaining());
  std::vector<std::int64_t> prices;
  std::vector<std::int64_t> sizes;
  if (auto d = decode_ints(*price_bytes, n, {}, prices); !d) {
    return std::unexpected(d.error());
  }
  if (auto d = decode_ints(*size_bytes, n, {}, sizes); !d) {
    return std::unexpected(d.error());
  }
  const bool is_full = *kind == static_cast<std::uint8_t>(SnapshotKind::kFull);
  auto& bids = is_full ? full.mutable_bids() : diff.bids;
  auto& asks = is_full ? full.mutable_asks() : diff.asks;
  bids.resize(*nb);
  asks.resize(*na);
  for (std::size_t i = 0; i < *nb; ++i) {
    bids[i] = FlatLevel{.price = prices[i], .size = sizes[i]};
  }
  for (std::size_t i = 0; i < *na; ++i) {
    asks[i] = FlatLevel{.price = prices[*nb + i], .size = sizes[*nb + i]};
  }
  if (!levels_valid<std::less<>>(bids, !is_full) || !levels_valid<std::greater<>>(asks, !is_full)) {
    bids.clear();
    asks.clear();
    return std::unexpected(ColumnError::kEncoding);
  }
  return static_cast<SnapshotKind>(*kind);
}

void encode_footer(const Footer& f, std::vector<std::uint8_t>& out) {
  out.push_back(kFormatVersion);
  out.push_back(static_cast<std::uint8_t>(f.exchange));
  const std::string_view sym = f.symbol.view();
  out.push_back(static_cast<std::uint8_t>(sym.size()));
  out.insert(out.end(), sym.begin(), sym.end());
  put_varint(out, f.events);
  put_varint(out, f.groups.size());
  for (std::size_t index = 0; index < f.groups.size(); ++index) {
    const GroupInfo& g = f.groups[index];
    const std::size_t back = index - g.keyframe;
    put_varint(out, g.rows);
    put_svarint(out, g.min_ts);
    put_svarint(out, g.max_ts);
    put_svarint(out, g.start_key);
    put_svarint(out, g.end_key);
    put_varint(out, back);
    for (const ChunkRef& c : g.chunks) {
      put_varint(out, c.offset);
      put_varint(out, c.stored_len);
      put_varint(out, c.raw_len);
      put_fixed(out, c.crc);
    }
  }
}

std::expected<Footer, FormatError> decode_footer(std::span<const std::uint8_t> bytes,
                                                 std::uint64_t data_begin, std::uint64_t data_end) {
  ByteReader r(bytes);
  Footer f;
  const auto version = r.fixed<std::uint8_t>();
  if (!version) {
    return corrupt("footer");
  }
  if (*version != kFormatVersion) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kVersion, .what = "footer"});
  }
  const auto ex = r.fixed<std::uint8_t>();
  const auto ex_value = ex ? exchange_from_u8(*ex) : std::nullopt;
  const auto sym_len = r.fixed<std::uint8_t>();
  if (!ex_value || !sym_len) {
    return corrupt("exchange");
  }
  f.exchange = *ex_value;
  const auto sym_bytes = r.bytes(*sym_len);
  if (!sym_bytes) {
    return corrupt("symbol");
  }
  const auto sym = Symbol::make(
      std::string_view(reinterpret_cast<const char*>(sym_bytes->data()), sym_bytes->size()));
  if (!sym) {
    return corrupt("symbol");
  }
  f.symbol = *sym;
  const auto events = r.varint();
  const auto groups = events ? r.varint() : events;
  if (!groups) {
    return corrupt("counts");
  }
  f.events = *events;
  // Each group takes well over 7 bytes; reject a count the footer can't hold.
  if (*groups > r.remaining() / 7) {
    return corrupt("group count");
  }
  f.groups.resize(*groups);
  std::uint64_t row = 0;
  std::int64_t prev_end = std::numeric_limits<std::int64_t>::min();
  for (GroupInfo& g : f.groups) {
    const auto rows = r.varint();
    const auto min_ts = r.svarint();
    const auto max_ts = r.svarint();
    const auto start_key = r.svarint();
    const auto end_key = r.svarint();
    const auto back = r.varint();
    if (!rows || !min_ts || !max_ts || !start_key || !end_key || !back) {
      return corrupt("group");
    }
    const auto index = static_cast<std::size_t>(&g - f.groups.data());
    if (*back > index) {
      return corrupt("keyframe");
    }
    g.keyframe = index - static_cast<std::size_t>(*back);
    if (*rows == 0 || *rows > std::numeric_limits<std::uint32_t>::max() || *min_ts > *max_ts ||
        *start_key > *end_key || *start_key < prev_end || *end_key < *max_ts) {
      return corrupt("group keys");
    }
    g.first_row = row;
    g.rows = static_cast<std::uint32_t>(*rows);
    g.min_ts = *min_ts;
    g.max_ts = *max_ts;
    g.start_key = *start_key;
    g.end_key = *end_key;
    row += *rows;
    prev_end = *end_key;
    for (ChunkRef& c : g.chunks) {
      const auto off = r.varint();
      const auto stored = r.varint();
      const auto raw = r.varint();
      const auto crc = r.fixed<std::uint32_t>();
      if (!off || !stored || !raw || !crc) {
        return corrupt("chunk");
      }
      if (*off < data_begin || *stored > std::numeric_limits<std::uint32_t>::max() ||
          *stored > data_end - data_begin || *off > data_end - *stored || *raw > kMaxChunkRawSize) {
        return corrupt("chunk range");
      }
      c.offset = *off;
      c.stored_len = static_cast<std::uint32_t>(*stored);
      c.raw_len = static_cast<std::uint32_t>(*raw);
      c.crc = *crc;
    }
  }
  if (row != f.events) {
    return corrupt("event count");
  }
  if (!r.done()) {
    return corrupt("footer trailing bytes");
  }
  return f;
}

}  // namespace tv::fmt::detail
