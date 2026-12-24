#include "layout.hpp"
#include "tv/core/event.hpp"
#include "tv/format/block.hpp"
#include "tv/format/column.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/varint.hpp"

#include <crc32c/crc32c.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace tv::fmt {
namespace {

std::unexpected<FormatError> io_error(std::string_view op) {
  return std::unexpected(FormatError{.kind = FormatError::Kind::kIo, .err = errno, .what = op});
}

struct Candidate {
  IntEncoding encoding = IntEncoding::kPlain;
  bool relative = false;
};

constexpr std::array kRecvCandidates = {Candidate{IntEncoding::kDelta},
                                        Candidate{IntEncoding::kDeltaOfDelta}};
constexpr std::array kExchangeCandidates = {
    Candidate{IntEncoding::kDelta}, Candidate{IntEncoding::kDeltaOfDelta},
    Candidate{IntEncoding::kPlain, true}, Candidate{IntEncoding::kDelta, true}};
constexpr std::array kPriceCandidates = {Candidate{IntEncoding::kDeltaByKey},
                                         Candidate{IntEncoding::kDelta}};
constexpr std::array kSizeCandidates = {Candidate{IntEncoding::kPlain},
                                        Candidate{IntEncoding::kDeltaByKey},
                                        Candidate{IntEncoding::kDelta}};

}  // namespace

std::string_view to_string(Chunk c) noexcept {
  switch (c) {
    case Chunk::kMeta:
      return "meta";
    case Chunk::kRecvTs:
      return "recv_ts";
    case Chunk::kExchangeTs:
      return "exchange_ts";
    case Chunk::kPrice:
      return "price";
    case Chunk::kSize:
      return "size";
    case Chunk::kSeq:
      return "seq";
    case Chunk::kSnapshot:
      return "snapshot";
  }
  return "?";
}

std::string FormatError::message() const {
  std::string s;
  switch (kind) {
    case Kind::kIo:
      s = "I/O error";
      break;
    case Kind::kBadMagic:
      s = "not a TickVault columnar file";
      break;
    case Kind::kVersion:
      s = "unsupported format version";
      break;
    case Kind::kCorrupt:
      s = "corrupt file";
      break;
    case Kind::kChecksum:
      s = "checksum mismatch";
      break;
    case Kind::kColumn:
      s = std::string("column decode failed: ") + std::string(to_string(column));
      break;
    case Kind::kMixedFeed:
      s = "event from a different exchange or symbol";
      break;
    case Kind::kClosed:
      s = "writer already finished";
      break;
    case Kind::kRange:
      s = "row group out of range";
      break;
  }
  if (!what.empty()) {
    s += " (" + std::string(what) + ")";
  }
  if (kind == Kind::kIo && err != 0) {
    s += ": " + std::error_code(err, std::generic_category()).message();
  }
  return s;
}

struct Writer::Impl {
  int fd = -1;
  std::filesystem::path path;
  std::filesystem::path tmp;
  WriterOptions options;
  Compressor compressor;
  WriterStats stats;
  detail::Footer footer;
  std::uint64_t offset = 0;
  bool finished = false;

  // Book after every event appended so far; snapshotted when a group starts.
  FlatBook book;
  bool have_keyframe = false;
  std::size_t keyframe = 0;
  std::uint64_t keyframe_row = 0;
  BookDiff pending_diff;  // net change of the last written group
  bool diff_valid = false;
  std::vector<std::uint8_t> diff_raw;
  std::int64_t running_max = std::numeric_limits<std::int64_t>::min();

  // The group being built.
  GroupInfo group;
  std::vector<std::uint8_t> snapshot;
  std::vector<std::uint8_t> meta;
  std::vector<std::uint8_t> sides;
  std::vector<std::int64_t> recv_ts;
  std::vector<std::int64_t> exchange_ts;
  std::vector<std::int64_t> price;
  std::vector<std::int64_t> size;
  std::vector<std::uint8_t> seq;
  std::vector<BookUpdate> updates;  // applied to `book` when the group is written
  Seq prev_seq = SeqNone{};
  std::uint64_t last_counter = 0;
  std::int64_t last_cur = 0;

  // Scratch.
  std::vector<std::uint8_t> raw;
  std::vector<std::uint8_t> best_raw;
  std::vector<std::uint8_t> packed;
  std::vector<std::uint8_t> best_packed;

  Impl(int f, std::filesystem::path p, std::filesystem::path t, const WriterOptions& o)
      : fd(f), path(std::move(p)), tmp(std::move(t)), options(o), compressor(o.zstd_level) {}

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

  ~Impl() {
    if (fd >= 0) {
      ::close(fd);
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
    }
  }

  std::expected<void, FormatError> write_all(std::span<const std::uint8_t> bytes) {
    while (!bytes.empty()) {
      const ssize_t n = ::write(fd, bytes.data(), bytes.size());
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        return io_error("write");
      }
      bytes = bytes.subspan(static_cast<std::size_t>(n));
      offset += static_cast<std::uint64_t>(n);
    }
    return {};
  }

  std::expected<void, FormatError> put_chunk(Chunk c, std::span<const std::uint8_t> raw_bytes,
                                             std::span<const std::uint8_t> stored) {
    ChunkRef& ref = group.chunks[static_cast<std::size_t>(c)];
    ref.offset = offset;
    ref.stored_len = static_cast<std::uint32_t>(stored.size());
    ref.raw_len = static_cast<std::uint32_t>(raw_bytes.size());
    ref.crc = crc32c::Crc32c(stored.data(), stored.size());
    stats.stored_bytes[static_cast<std::size_t>(c)] += stored.size();
    stats.raw_bytes[static_cast<std::size_t>(c)] += raw_bytes.size();
    return write_all(stored);
  }

  std::expected<void, FormatError> put_bytes_chunk(Chunk c, std::span<const std::uint8_t> bytes) {
    if (auto r = compressor.compress(bytes, packed); !r) {
      return std::unexpected(
          FormatError{.kind = FormatError::Kind::kColumn, .column = r.error(), .what = "zstd"});
    }
    return put_chunk(c, bytes, packed);
  }

  template <std::size_t N>
  std::expected<void, FormatError> put_int_chunk(Chunk c, std::span<const std::int64_t> values,
                                                 const std::array<Candidate, N>& candidates,
                                                 const IntContext& ctx) {
    const std::size_t tries = options.adaptive ? N : 1;
    using Body = WriterOptions::Body;
    const bool try_varint = options.body != Body::kStream;
    const bool try_stream = options.body != Body::kVarint;
    std::size_t best = 0;
    bool best_is_stream = false;
    bool first = true;
    for (std::size_t i = 0; i < tries; ++i) {
      for (const bool stream : {false, true}) {
        if ((stream && !try_stream) || (!stream && !try_varint)) {
          continue;
        }
        raw.clear();
        encode_ints(values, candidates[i].encoding, candidates[i].relative, ctx, raw, stream);
        if (auto r = compressor.compress(raw, packed); !r) {
          return std::unexpected(
              FormatError{.kind = FormatError::Kind::kColumn, .column = r.error(), .what = "zstd"});
        }
        if (first || packed.size() < best_packed.size()) {
          best = i;
          best_is_stream = stream;
          first = false;
          std::swap(best_raw, raw);
          std::swap(best_packed, packed);
        }
      }
    }
    stats.stream_chunks[static_cast<std::size_t>(c)] += best_is_stream ? 1U : 0U;
    const Candidate& won = candidates[best];
    ++stats.chosen[static_cast<std::size_t>(c)][static_cast<std::size_t>(won.encoding) +
                                                (won.relative ? kIntEncodingCount : 0U)];
    return put_chunk(c, best_raw, best_packed);
  }

  void start_group() {
    group = GroupInfo{};
    group.first_row = footer.events;
    // A diff from the previous group when there is one and it is smaller than the full book;
    // a full snapshot (a keyframe) otherwise, and every keyframe_rows rows.
    const std::size_t index = footer.groups.size();
    snapshot.clear();
    bool full =
        !have_keyframe || !diff_valid || group.first_row - keyframe_row >= options.keyframe_rows;
    if (!full) {
      diff_raw.clear();
      detail::encode_diff_snapshot(pending_diff, diff_raw);
      // A full snapshot takes at least a byte per level (a column value takes at least half a
      // byte, and there are two columns), so a diff smaller than the level count wins without
      // encoding the book: the big Coinbase books are the expensive ones to encode.
      if (diff_raw.size() < book.bid_count() + book.ask_count()) {
        snapshot.swap(diff_raw);
      } else {
        detail::encode_full_snapshot(book, snapshot);
        full = diff_raw.size() >= snapshot.size();
        if (!full) {
          snapshot.swap(diff_raw);
        }
      }
    } else {
      detail::encode_full_snapshot(book, snapshot);
    }
    if (full) {
      have_keyframe = true;
      keyframe = index;
      keyframe_row = group.first_row;
      ++stats.full_snapshots;
    } else {
      ++stats.diff_snapshots;
    }
    group.keyframe = keyframe;
    prev_seq = SeqNone{};
    last_counter = 0;
    last_cur = 0;
  }

  std::expected<void, FormatError> flush_group() {
    if (meta.empty()) {
      return {};
    }
    const std::span<const std::uint8_t> keys = sides;
    if (auto r = put_bytes_chunk(Chunk::kMeta, meta); !r) {
      return r;
    }
    if (auto r = put_int_chunk(Chunk::kRecvTs, recv_ts, kRecvCandidates, {}); !r) {
      return r;
    }
    if (auto r = put_int_chunk(Chunk::kExchangeTs, exchange_ts, kExchangeCandidates,
                               {.keys = {}, .reference = recv_ts});
        !r) {
      return r;
    }
    if (auto r =
            put_int_chunk(Chunk::kPrice, price, kPriceCandidates, {.keys = keys, .reference = {}});
        !r) {
      return r;
    }
    if (auto r =
            put_int_chunk(Chunk::kSize, size, kSizeCandidates, {.keys = keys, .reference = {}});
        !r) {
      return r;
    }
    if (auto r = put_bytes_chunk(Chunk::kSeq, seq); !r) {
      return r;
    }
    if (auto r = put_bytes_chunk(Chunk::kSnapshot, snapshot); !r) {
      return r;
    }
    // The next group's diff is this group's net change, unless a snapshot message reset the
    // book (then the next group stores it in full).
    diff_valid = std::ranges::none_of(updates, [](const BookUpdate& u) {
      return (u.flags & flags::kSnapshot) != 0 && (u.flags & flags::kBatchStart) != 0;
    });
    if (diff_valid) {
      collapse(updates, pending_diff);
    }
    book.apply_events(updates);
    updates.clear();
    group.rows = static_cast<std::uint32_t>(meta.size());
    footer.groups.push_back(group);
    footer.events += meta.size();
    ++stats.groups;
    for (auto* v : {&meta, &sides, &seq}) {
      v->clear();
    }
    for (auto* v : {&recv_ts, &exchange_ts, &price, &size}) {
      v->clear();
    }
    return {};
  }
};

Writer::Writer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Writer::Writer(Writer&&) noexcept = default;
Writer& Writer::operator=(Writer&&) noexcept = default;
Writer::~Writer() = default;

std::expected<Writer, FormatError> Writer::create(const std::filesystem::path& path,
                                                  Exchange exchange, const Symbol& symbol,
                                                  const WriterOptions& options) {
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::filesystem::path tmp = path;
  tmp += ".tmp";
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) {
    return io_error("open");
  }
  auto impl = std::make_unique<Impl>(fd, path, std::move(tmp), options);
  impl->options.rows_per_group = std::max<std::uint32_t>(1, options.rows_per_group);
  impl->footer.exchange = exchange;
  impl->footer.symbol = symbol;
  if (auto r = impl->write_all(detail::kHeaderMagic); !r) {
    return std::unexpected(r.error());
  }
  return Writer(std::move(impl));
}

std::expected<void, FormatError> Writer::append(const BookEvent& ev) {
  Impl& w = *impl_;
  if (w.finished) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kClosed, .what = {}});
  }
  if (ev.exchange != w.footer.exchange || ev.symbol != w.footer.symbol) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kMixedFeed, .what = {}});
  }
  if (w.meta.empty()) {
    w.start_group();
  }
  w.running_max = std::max(w.running_max, ev.recv_ts_ns);
  GroupInfo& g = w.group;
  if (w.meta.empty()) {
    g.start_key = w.running_max;
    g.min_ts = ev.recv_ts_ns;
    g.max_ts = ev.recv_ts_ns;
  }
  g.end_key = w.running_max;
  g.min_ts = std::min(g.min_ts, ev.recv_ts_ns);
  g.max_ts = std::max(g.max_ts, ev.recv_ts_ns);

  const std::uint8_t tag = detail::seq_tag(ev.seq);
  const bool changed = ev.seq != w.prev_seq;
  if (changed) {
    detail::put_seq(ev.seq, w.last_counter, w.last_cur, w.seq);
    w.prev_seq = ev.seq;
  }
  w.meta.push_back(detail::make_meta(ev.side, ev.flags, tag, changed));
  w.sides.push_back(ev.side == Side::kAsk ? 1 : 0);
  w.recv_ts.push_back(ev.recv_ts_ns);
  w.exchange_ts.push_back(ev.exchange_ts_ns);
  w.price.push_back(ev.price.raw);
  w.size.push_back(ev.size.raw);
  w.updates.push_back(
      BookUpdate{.price = ev.price.raw, .size = ev.size.raw, .side = ev.side, .flags = ev.flags});
  ++w.stats.events;

  const std::size_t rows = w.meta.size();
  const std::size_t target = w.options.rows_per_group;
  if ((rows >= target && (ev.flags & flags::kBatchEnd) != 0) || rows >= 2 * target) {
    return w.flush_group();
  }
  return {};
}

std::expected<void, FormatError> Writer::finish() {
  Impl& w = *impl_;
  if (w.finished) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kClosed, .what = {}});
  }
  w.finished = true;
  if (auto r = w.flush_group(); !r) {
    return r;
  }
  std::vector<std::uint8_t> tail;
  detail::encode_footer(w.footer, tail);
  const auto footer_len = static_cast<std::uint32_t>(tail.size());
  const std::uint32_t crc = crc32c::Crc32c(tail.data(), tail.size());
  put_fixed(tail, footer_len);
  put_fixed(tail, crc);
  tail.insert(tail.end(), detail::kTrailerMagic.begin(), detail::kTrailerMagic.end());
  if (auto r = w.write_all(tail); !r) {
    return r;
  }
  if (::fsync(w.fd) != 0) {
    return io_error("fsync");
  }
  if (::close(w.fd) != 0) {
    w.fd = -1;
    return io_error("close");
  }
  w.fd = -1;
  std::error_code ec;
  std::filesystem::rename(w.tmp, w.path, ec);
  if (ec) {
    return std::unexpected(
        FormatError{.kind = FormatError::Kind::kIo, .err = ec.value(), .what = "rename"});
  }
  w.stats.file_bytes = w.offset;
  return {};
}

const WriterStats& Writer::stats() const noexcept {
  return impl_->stats;
}

}  // namespace tv::fmt
