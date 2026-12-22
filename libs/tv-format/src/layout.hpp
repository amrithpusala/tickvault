// Encoders and decoders for the parts of a .tvc file that aren't plain int columns, shared by
// the writer, the reader and the tests. See file.hpp for the layout.
#pragma once

#include "tv/core/event.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace tv::fmt::detail {

inline constexpr std::array<std::uint8_t, 8> kHeaderMagic = {'T', 'V', 'C', 'O', 'L', 0, 0, 1};
inline constexpr std::array<std::uint8_t, 8> kTrailerMagic = {'T', 'V', 'C', 'O',
                                                              'L', 'E', 'N', 'D'};
inline constexpr std::size_t kTrailerSize = 4 + 4 + kTrailerMagic.size();
// Footers larger than this are corrupt (a day of 64k-row groups is a few hundred KB).
inline constexpr std::uint32_t kMaxFooterLen = 64U * 1024U * 1024U;

std::uint8_t seq_tag(const Seq& s) noexcept;

std::uint8_t make_meta(Side side, std::uint8_t event_flags, std::uint8_t tag,
                       bool changed) noexcept;

// Append the payload of one changed seq. `last_counter`/`last_cur` carry state within a group.
void put_seq(const Seq& s, std::uint64_t& last_counter, std::int64_t& last_cur,
             std::vector<std::uint8_t>& out);

// Rebuild the seq column from the meta column and the seq chunk.
std::expected<void, ColumnError> decode_seq(std::span<const std::uint8_t> meta_col,
                                            std::span<const std::uint8_t> bytes,
                                            std::vector<Seq>& out);

void encode_full_snapshot(const FlatBook& book, std::vector<std::uint8_t>& out);
void encode_diff_snapshot(const BookDiff& diff, std::vector<std::uint8_t>& out);
// Decode either kind: a full book into `full`, or a diff into `diff`.
std::expected<SnapshotKind, ColumnError> decode_snapshot(std::span<const std::uint8_t> bytes,
                                                         FlatBook& full, BookDiff& diff);

struct Footer {
  Exchange exchange = Exchange::kKraken;
  Symbol symbol;
  std::uint64_t events = 0;
  std::vector<GroupInfo> groups;
};

void encode_footer(const Footer& f, std::vector<std::uint8_t>& out);
// Parse and validate a footer of a file whose chunks must lie in [data_begin, data_end).
std::expected<Footer, FormatError> decode_footer(std::span<const std::uint8_t> bytes,
                                                 std::uint64_t data_begin, std::uint64_t data_end);

}  // namespace tv::fmt::detail
