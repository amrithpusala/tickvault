// TickVault columnar files (.tvc): one (exchange, symbol) per file, events in recorded order.
//
// Layout v2, little endian:
//   header : magic "TVCOL\0\0\1"
//   chunks : zstd frames, located by the footer; each covers one column of one row group
//   footer : u8 version | u8 exchange | u8 symbol_len | symbol | varint events | varint groups
//            per group: varint rows | svarint min_ts | svarint max_ts | svarint start_key
//                       | svarint end_key | varint keyframe_back | 7 x (varint offset
//                       | varint stored_len | varint raw_len | u32 crc32c(stored bytes))
//   trailer: u32 footer_len | u32 crc32c(footer) | magic "TVCOLEND"
//
// A row group holds `rows` consecutive events as seven chunks:
//   meta        one byte per event: side (bit 0) | flags (bits 1-3) | seq tag (bits 4-5)
//               | seq changed (bit 6)
//   recv_ts     int column (column.hpp)
//   exchange_ts int column, optionally relative to recv_ts
//   price       int column, usually delta against the previous price on the same side
//   size        int column
//   seq         payload for events whose seq differs from the previous event's, by tag:
//               checksum u32 | counter svarint(n - last n) | linked svarint(prev - last cur),
//               svarint(cur - prev). "Previous" restarts at SeqNone in every group.
//   snapshot    u8 kind | varint bids | varint asks | varint price_len | int column of prices
//               | int column of sizes, each side worst level to best (the FlatBook order).
//               kind 0 (full): the book before the group's first event.
//               kind 1 (diff): every level the previous group's events changed, with its size
//               at this group's start (0: removed). Previous group's book + diff = this book.
//
// Keyframes: a group with a full snapshot is a keyframe, and every group names its most recent
// keyframe (keyframe_back groups earlier). The book before group g is that keyframe's book plus
// the diffs of every group after it up to g (Reader::book_before). The writer stores a full
// snapshot when it is no larger than the diff (shallow Kraken and OKX books), after a snapshot
// message, and every keyframe_rows rows.
//
// v1 (Phase 3) stored top-of-book partial snapshots instead of diffs; v1 files are rejected
// and are regenerated from the events segments.
// Each int chunk picks its encoding when written (smallest after zstd), so the format records
// what it chose and readers need no configuration.
//
// Time keys: recv_ts is wall-clock time and may step backwards. start_key/end_key are the
// running maximum of recv_ts at a group's first and last event, so keys never decrease across
// a file. book_at(t) means the book after every event whose running-max recv_ts is <= t.
#pragma once

#include "tv/core/event.hpp"
#include "tv/format/column.hpp"
#include "tv/format/flat_book.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tv::fmt {

inline constexpr std::uint8_t kFormatVersion = 2;
inline constexpr std::string_view kFileExtension = ".tvc";

enum class Chunk : std::uint8_t {
  kMeta = 0,
  kRecvTs = 1,
  kExchangeTs = 2,
  kPrice = 3,
  kSize = 4,
  kSeq = 5,
  kSnapshot = 6,
};
inline constexpr std::size_t kChunkCount = 7;

std::string_view to_string(Chunk c) noexcept;

// Bits of the meta byte.
namespace meta {
inline constexpr std::uint8_t kSideBit = 0x01;
inline constexpr unsigned kFlagsShift = 1;
inline constexpr std::uint8_t kFlagsMask = 0x0E;
inline constexpr unsigned kSeqTagShift = 4;
inline constexpr std::uint8_t kSeqTagMask = 0x30;
inline constexpr std::uint8_t kSeqChanged = 0x40;
}  // namespace meta

struct ChunkRef {
  std::uint64_t offset = 0;
  std::uint32_t stored_len = 0;
  std::uint32_t raw_len = 0;
  std::uint32_t crc = 0;
};

struct GroupInfo {
  std::uint64_t first_row = 0;  // index of the group's first event in the file
  std::uint32_t rows = 0;
  std::int64_t min_ts = 0;  // recv_ts range of the group's events
  std::int64_t max_ts = 0;
  std::int64_t start_key = 0;  // running max of recv_ts at the first event
  std::int64_t end_key = 0;    // running max of recv_ts at the last event
  std::size_t keyframe = 0;    // latest group at or before this one with a full snapshot
  std::array<ChunkRef, kChunkCount> chunks{};
};

enum class SnapshotKind : std::uint8_t {
  kFull = 0,  // the whole book before the group
  kDiff = 1,  // the change from the previous group's book
};

struct FormatError {
  enum class Kind : std::uint8_t {
    kIo,         // errno in `err`
    kBadMagic,   // not a .tvc file
    kVersion,    // newer format version
    kCorrupt,    // footer or chunk contents are inconsistent
    kChecksum,   // a CRC32C didn't match
    kColumn,     // a chunk failed to decode (`column` says why)
    kMixedFeed,  // an event's exchange or symbol differs from the file's
    kClosed,     // writer already finished
    kRange,      // group index out of range
  };
  Kind kind = Kind::kIo;
  int err = 0;
  ColumnError column = ColumnError::kTruncated;
  std::string_view what;  // operation or field, for messages
  [[nodiscard]] std::string message() const;
};

struct WriterOptions {
  // Target events per row group. A group closes at the first message end after reaching
  // this, or at twice this without one. Smaller groups make book_at faster (less to decode
  // and replay) and the file larger (more snapshots, smaller zstd frames).
  std::uint32_t rows_per_group = 4'096;
  // Rows between full snapshots at most. Bounds book_at at one full book plus the diffs of the
  // groups since; more rows mean fewer full books (smaller files for deep books) and more
  // diffs to merge per query.
  std::uint32_t keyframe_rows = 65'536;
  int zstd_level = 3;
  // Try each candidate encoding per int chunk and keep the smallest. Off: first candidate.
  bool adaptive = true;
  // How int chunks store their values (column.hpp): LEB128 varints, the stream body, or
  // whichever is smaller after zstd (each candidate encoding tried both ways).
  enum class Body : std::uint8_t { kVarint, kStream, kSmallest };
  Body body = Body::kStream;
};

// Encoded column variants: IntEncoding value, plus kIntEncodingCount when relative.
inline constexpr std::size_t kEncodingVariants = std::size_t{2} * kIntEncodingCount;

struct WriterStats {
  std::uint64_t events = 0;
  std::uint64_t groups = 0;
  std::uint64_t file_bytes = 0;  // set by finish()
  std::uint64_t full_snapshots = 0;
  std::uint64_t diff_snapshots = 0;
  std::array<std::uint64_t, kChunkCount> stored_bytes{};
  std::array<std::uint64_t, kChunkCount> raw_bytes{};
  // How often each encoding won, per chunk (int chunks only).
  std::array<std::array<std::uint32_t, kEncodingVariants>, kChunkCount> chosen{};
  std::array<std::uint32_t, kChunkCount> stream_chunks{};  // int chunks with the stream body
};

class Writer {
 public:
  // Write to `path` + ".tmp"; finish() renames it to `path`. Dropping an unfinished writer
  // removes the temporary file.
  static std::expected<Writer, FormatError> create(const std::filesystem::path& path,
                                                   Exchange exchange, const Symbol& symbol,
                                                   const WriterOptions& options = {});

  Writer(Writer&&) noexcept;
  Writer& operator=(Writer&&) noexcept;
  Writer(const Writer&) = delete;
  Writer& operator=(const Writer&) = delete;
  ~Writer();

  std::expected<void, FormatError> append(const BookEvent& ev);
  // Write the last group, the footer and the trailer, fsync, then rename into place.
  std::expected<void, FormatError> finish();

  [[nodiscard]] const WriterStats& stats() const noexcept;

  struct Impl;

 private:
  explicit Writer(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Bits for Reader::read_columns. Dependencies (meta for price, size and seq; recv_ts for a
// relative exchange_ts) are decoded automatically.
namespace cols {
inline constexpr unsigned kMeta = 1U << 0U;
inline constexpr unsigned kRecvTs = 1U << 1U;
inline constexpr unsigned kExchangeTs = 1U << 2U;
inline constexpr unsigned kPrice = 1U << 3U;
inline constexpr unsigned kSize = 1U << 4U;
inline constexpr unsigned kSeq = 1U << 5U;
inline constexpr unsigned kAll = 0x3F;
}  // namespace cols

// One decoded row group, column by column. Columns not requested are left empty.
struct GroupColumns {
  std::size_t rows = 0;
  std::vector<std::uint8_t> meta;
  std::vector<std::int64_t> recv_ts;
  std::vector<std::int64_t> exchange_ts;
  std::vector<std::int64_t> price;
  std::vector<std::int64_t> size;
  std::vector<Seq> seq;

  [[nodiscard]] Side side(std::size_t i) const noexcept {
    return (meta[i] & meta::kSideBit) != 0 ? Side::kAsk : Side::kBid;
  }
  [[nodiscard]] std::uint8_t flags(std::size_t i) const noexcept {
    return static_cast<std::uint8_t>((static_cast<unsigned>(meta[i]) & meta::kFlagsMask) >>
                                     meta::kFlagsShift);
  }
};

class GroupDecoder;

class Reader {
 public:
  // Read and verify the footer. Chunks are read on demand.
  static std::expected<Reader, FormatError> open(const std::filesystem::path& path);

  Reader(Reader&&) noexcept;
  Reader& operator=(Reader&&) noexcept;
  Reader(const Reader&) = delete;
  Reader& operator=(const Reader&) = delete;
  ~Reader();

  [[nodiscard]] Exchange exchange() const noexcept;
  [[nodiscard]] const Symbol& symbol() const noexcept;
  [[nodiscard]] std::uint64_t event_count() const noexcept;
  [[nodiscard]] std::uint64_t file_size() const noexcept;
  [[nodiscard]] std::span<const GroupInfo> groups() const noexcept;

  // Decode the columns in `mask` (cols::*) of one group.
  std::expected<void, FormatError> read_columns(std::size_t group, unsigned mask,
                                                GroupColumns& out);
  // The group's snapshot chunk as stored: a full book into `full` or a diff into `diff`.
  std::expected<SnapshotKind, FormatError> read_snapshot(std::size_t group, FlatBook& full,
                                                         BookDiff& diff);
  // The full book before the group's first event: its keyframe plus the diffs since. `tail`
  // (the group's leading events, none of which clears the book) is collapsed into one more diff
  // and merged with the others, so the book is rewritten once, not once more for the replay.
  std::expected<void, FormatError> book_before(std::size_t group, FlatBook& out,
                                               std::span<const BookUpdate> tail = {});
  // Append the group's events to `out`.
  std::expected<void, FormatError> read_events(std::size_t group, std::vector<BookEvent>& out);
  // The raw (decompressed, still encoded) bytes of one chunk, for tools and tests.
  std::expected<void, FormatError> read_chunk(std::size_t group, Chunk chunk,
                                              std::vector<std::uint8_t>& out);

  // A decoder with its own buffers, for decoding groups on another thread. Decoders may run
  // concurrently with each other, but not with this Reader's own calls, and must not outlive it.
  [[nodiscard]] GroupDecoder decoder() const;

  struct Impl;

 private:
  explicit Reader(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

class GroupDecoder {
 public:
  GroupDecoder(GroupDecoder&&) noexcept;
  GroupDecoder& operator=(GroupDecoder&&) noexcept;
  GroupDecoder(const GroupDecoder&) = delete;
  GroupDecoder& operator=(const GroupDecoder&) = delete;
  ~GroupDecoder();

  // As Reader::read_columns.
  std::expected<void, FormatError> read_columns(std::size_t group, unsigned mask,
                                                GroupColumns& out);

 private:
  friend class Reader;
  explicit GroupDecoder(const Reader::Impl& reader);
  struct State;
  const Reader::Impl* reader_;
  std::unique_ptr<State> state_;
};

}  // namespace tv::fmt
