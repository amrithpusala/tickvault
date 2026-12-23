#include "layout.hpp"
#include "tv/core/event.hpp"
#include "tv/format/block.hpp"
#include "tv/format/column.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/varint.hpp"

#include <crc32c/crc32c.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace tv::fmt {
namespace {

std::unexpected<FormatError> io_error(std::string_view op) {
  return std::unexpected(FormatError{.kind = FormatError::Kind::kIo, .err = errno, .what = op});
}

std::unexpected<FormatError> column_error(ColumnError e, Chunk c) {
  return std::unexpected(
      FormatError{.kind = FormatError::Kind::kColumn, .column = e, .what = to_string(c)});
}

std::expected<void, FormatError> pread_all(int fd, std::uint64_t offset,
                                           std::span<std::uint8_t> out) {
  while (!out.empty()) {
    const ssize_t n = ::pread(fd, out.data(), out.size(), static_cast<off_t>(offset));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return io_error("read");
    }
    if (n == 0) {
      return std::unexpected(FormatError{.kind = FormatError::Kind::kCorrupt, .what = "short"});
    }
    out = out.subspan(static_cast<std::size_t>(n));
    offset += static_cast<std::uint64_t>(n);
  }
  return {};
}

// Buffers and a zstd context for decoding chunks: one per thread that decodes.
struct DecodeScratch {
  Decompressor decompressor;
  std::vector<std::uint8_t> stored;
  std::vector<std::uint8_t> raw;
  std::vector<std::uint8_t> keys;
};

}  // namespace

struct Reader::Impl {
  int fd = -1;
  std::uint64_t size = 0;
  detail::Footer footer;
  DecodeScratch scratch;  // for the Reader's own (single-threaded) calls
  std::vector<BookDiff> diffs;
  BookDiff diff_scratch;
  FlatBook full_scratch;

  explicit Impl(int f) : fd(f) {}
  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;
  ~Impl() {
    if (fd >= 0) {
      ::close(fd);
    }
  }

  // Read, check and decompress one chunk. Const: safe from several threads at once, each
  // with its own scratch (pread doesn't move the file offset).
  std::expected<void, FormatError> load(DecodeScratch& sc, std::size_t group, Chunk c,
                                        std::vector<std::uint8_t>& out) const {
    if (group >= footer.groups.size()) {
      return std::unexpected(FormatError{.kind = FormatError::Kind::kRange, .what = {}});
    }
    const ChunkRef& ref = footer.groups[group].chunks[static_cast<std::size_t>(c)];
    sc.stored.resize(ref.stored_len);
    if (auto r = pread_all(fd, ref.offset, sc.stored); !r) {
      return r;
    }
    if (crc32c::Crc32c(sc.stored.data(), sc.stored.size()) != ref.crc) {
      return std::unexpected(
          FormatError{.kind = FormatError::Kind::kChecksum, .what = to_string(c)});
    }
    if (auto r = sc.decompressor.decompress(sc.stored, ref.raw_len, out); !r) {
      return column_error(r.error(), c);
    }
    return {};
  }

  std::expected<void, FormatError> ints(DecodeScratch& sc, std::size_t group, Chunk c,
                                        const IntContext& ctx,
                                        std::vector<std::int64_t>& out) const {
    if (auto r = load(sc, group, c, sc.raw); !r) {
      return r;
    }
    if (auto r = decode_ints(sc.raw, footer.groups[group].rows, ctx, out); !r) {
      return column_error(r.error(), c);
    }
    return {};
  }

  std::expected<void, FormatError> read_columns(DecodeScratch& sc, std::size_t group, unsigned mask,
                                                GroupColumns& out) const;
};

Reader::Reader(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
Reader::Reader(Reader&&) noexcept = default;
Reader& Reader::operator=(Reader&&) noexcept = default;
Reader::~Reader() = default;

std::expected<Reader, FormatError> Reader::open(const std::filesystem::path& path) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return io_error("open");
  }
  auto impl = std::make_unique<Impl>(fd);
  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    return io_error("stat");
  }
  impl->size = static_cast<std::uint64_t>(st.st_size);
  const std::uint64_t min_size = detail::kHeaderMagic.size() + detail::kTrailerSize;
  if (impl->size < min_size) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kBadMagic, .what = {}});
  }
  std::array<std::uint8_t, detail::kHeaderMagic.size()> head{};
  if (auto r = pread_all(fd, 0, head); !r) {
    return std::unexpected(r.error());
  }
  std::array<std::uint8_t, detail::kTrailerSize> trailer{};
  if (auto r = pread_all(fd, impl->size - trailer.size(), trailer); !r) {
    return std::unexpected(r.error());
  }
  if (head != detail::kHeaderMagic ||
      !std::equal(detail::kTrailerMagic.begin(), detail::kTrailerMagic.end(),
                  trailer.begin() + 8)) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kBadMagic, .what = {}});
  }
  ByteReader tr(trailer);
  const std::uint32_t footer_len = tr.fixed<std::uint32_t>().value_or(0);
  const std::uint32_t footer_crc = tr.fixed<std::uint32_t>().value_or(0);
  if (footer_len > detail::kMaxFooterLen || footer_len > impl->size - min_size) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kCorrupt, .what = "footer len"});
  }
  const std::uint64_t data_end = impl->size - trailer.size() - footer_len;
  std::vector<std::uint8_t> footer(footer_len);
  if (auto r = pread_all(fd, data_end, footer); !r) {
    return std::unexpected(r.error());
  }
  if (crc32c::Crc32c(footer.data(), footer.size()) != footer_crc) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kChecksum, .what = "footer"});
  }
  auto parsed = detail::decode_footer(footer, detail::kHeaderMagic.size(), data_end);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  impl->footer = std::move(*parsed);
  return Reader(std::move(impl));
}

Exchange Reader::exchange() const noexcept {
  return impl_->footer.exchange;
}
const Symbol& Reader::symbol() const noexcept {
  return impl_->footer.symbol;
}
std::uint64_t Reader::event_count() const noexcept {
  return impl_->footer.events;
}
std::uint64_t Reader::file_size() const noexcept {
  return impl_->size;
}
std::span<const GroupInfo> Reader::groups() const noexcept {
  return impl_->footer.groups;
}

std::expected<void, FormatError> Reader::read_chunk(std::size_t group, Chunk chunk,
                                                    std::vector<std::uint8_t>& out) {
  return impl_->load(impl_->scratch, group, chunk, out);
}

std::expected<void, FormatError> Reader::Impl::read_columns(DecodeScratch& sc, std::size_t group,
                                                            unsigned mask,
                                                            GroupColumns& out) const {
  const Impl& r = *this;
  if (group >= r.footer.groups.size()) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kRange, .what = {}});
  }
  const std::size_t rows = r.footer.groups[group].rows;
  out.rows = rows;
  // Price and size may be encoded by side, and seq needs the changed bits.
  if ((mask & (cols::kPrice | cols::kSize | cols::kSeq)) != 0) {
    mask |= cols::kMeta;
  }
  if ((mask & cols::kExchangeTs) != 0) {
    mask |= cols::kRecvTs;
  }
  if ((mask & cols::kMeta) != 0) {
    if (auto e = r.load(sc, group, Chunk::kMeta, out.meta); !e) {
      return e;
    }
    if (out.meta.size() != rows) {
      return column_error(ColumnError::kSize, Chunk::kMeta);
    }
    sc.keys.resize(rows);
    for (std::size_t i = 0; i < rows; ++i) {
      sc.keys[i] = static_cast<std::uint8_t>(out.meta[i] & meta::kSideBit);
    }
  }
  if ((mask & cols::kRecvTs) != 0) {
    if (auto e = r.ints(sc, group, Chunk::kRecvTs, {}, out.recv_ts); !e) {
      return e;
    }
  }
  if ((mask & cols::kExchangeTs) != 0) {
    if (auto e = r.ints(sc, group, Chunk::kExchangeTs, {.keys = {}, .reference = out.recv_ts},
                        out.exchange_ts);
        !e) {
      return e;
    }
  }
  if ((mask & cols::kPrice) != 0) {
    if (auto e = r.ints(sc, group, Chunk::kPrice, {.keys = sc.keys, .reference = {}}, out.price);
        !e) {
      return e;
    }
  }
  if ((mask & cols::kSize) != 0) {
    if (auto e = r.ints(sc, group, Chunk::kSize, {.keys = sc.keys, .reference = {}}, out.size);
        !e) {
      return e;
    }
  }
  if ((mask & cols::kSeq) != 0) {
    if (auto e = r.load(sc, group, Chunk::kSeq, sc.raw); !e) {
      return e;
    }
    if (auto e = detail::decode_seq(out.meta, sc.raw, out.seq); !e) {
      return column_error(e.error(), Chunk::kSeq);
    }
  }
  return {};
}

std::expected<void, FormatError> Reader::read_columns(std::size_t group, unsigned mask,
                                                      GroupColumns& out) {
  return impl_->read_columns(impl_->scratch, group, mask, out);
}

GroupDecoder Reader::decoder() const {
  return GroupDecoder(*impl_);
}

struct GroupDecoder::State {
  DecodeScratch scratch;
};

GroupDecoder::GroupDecoder(const Reader::Impl& reader)
    : reader_(&reader), state_(std::make_unique<State>()) {}
GroupDecoder::GroupDecoder(GroupDecoder&&) noexcept = default;
GroupDecoder& GroupDecoder::operator=(GroupDecoder&&) noexcept = default;
GroupDecoder::~GroupDecoder() = default;

std::expected<void, FormatError> GroupDecoder::read_columns(std::size_t group, unsigned mask,
                                                            GroupColumns& out) {
  return reader_->read_columns(state_->scratch, group, mask, out);
}

std::expected<SnapshotKind, FormatError> Reader::read_snapshot(std::size_t group, FlatBook& full,
                                                               BookDiff& diff) {
  Impl& r = *impl_;
  if (auto e = r.load(r.scratch, group, Chunk::kSnapshot, r.scratch.raw); !e) {
    return std::unexpected(e.error());
  }
  auto kind = detail::decode_snapshot(r.scratch.raw, full, diff);
  if (!kind) {
    return column_error(kind.error(), Chunk::kSnapshot);
  }
  return *kind;
}

std::expected<void, FormatError> Reader::book_before(std::size_t group, FlatBook& out,
                                                     std::span<const BookUpdate> tail) {
  Impl& r = *impl_;
  if (group >= r.footer.groups.size()) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kRange, .what = {}});
  }
  const std::size_t k = r.footer.groups[group].keyframe;
  const auto key = read_snapshot(k, out, r.diff_scratch);
  if (!key) {
    return std::unexpected(key.error());
  }
  if (*key != SnapshotKind::kFull) {
    return std::unexpected(FormatError{.kind = FormatError::Kind::kCorrupt, .what = "keyframe"});
  }
  r.diffs.resize(group - k + (tail.empty() ? 0 : 1));
  for (std::size_t h = k + 1; h <= group; ++h) {
    const auto kind = read_snapshot(h, r.full_scratch, r.diffs[h - k - 1]);
    if (!kind) {
      return std::unexpected(kind.error());
    }
    if (*kind != SnapshotKind::kDiff) {
      // A full snapshot after the named keyframe contradicts the footer.
      return std::unexpected(FormatError{.kind = FormatError::Kind::kCorrupt, .what = "keyframe"});
    }
  }
  if (!tail.empty()) {
    collapse(tail, r.diffs.back());
  }
  out.apply_diffs(r.diffs);
  return {};
}

std::expected<void, FormatError> Reader::read_events(std::size_t group,
                                                     std::vector<BookEvent>& out) {
  GroupColumns c;
  if (auto e = read_columns(group, cols::kAll, c); !e) {
    return e;
  }
  out.reserve(out.size() + c.rows);
  for (std::size_t i = 0; i < c.rows; ++i) {
    out.push_back(BookEvent{.exchange = impl_->footer.exchange,
                            .symbol = impl_->footer.symbol,
                            .exchange_ts_ns = c.exchange_ts[i],
                            .recv_ts_ns = c.recv_ts[i],
                            .side = c.side(i),
                            .price = Price{c.price[i]},
                            .size = Size{c.size[i]},
                            .flags = c.flags(i),
                            .seq = c.seq[i]});
  }
  return {};
}

}  // namespace tv::fmt
