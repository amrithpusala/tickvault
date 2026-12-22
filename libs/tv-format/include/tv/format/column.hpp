// Integer column codecs.
//
// An encoded int column is
//   u8 encoding | varint scale | body
// where t is a transform of the values chosen by the encoding (bits 0-5), scale is the GCD of
// every t_i (1 if they are all zero or the GCD doesn't fit an int64), and q_i = t_i / scale.
// Bit 7 of the encoding byte means the values were stored relative to a reference column
// (v_i - ref_i) before the transform. Bit 6 picks the body:
//   clear: count x zigzag-LEB128(q_i)
//   set:   the stream body: ceil(count / 2) control bytes, one nibble per value (low nibble
//          first) giving the byte length (0-8) of zigzag(q_i), then those bytes, little
//          endian, value after value. Decoding is one load and a mask per value with no branch
//          on the data; a varint needs a data-dependent branch per byte. Each value keeps its own
//          length, so the body stays within a few percent of varints after zstd, where
//          bit-packed blocks (one width per block) came out 13-19% larger (docs/decisions.md).
// All arithmetic wraps, so any int64 input round-trips exactly.
//
// The bytes are then zstd-compressed as a block (block.hpp). zstd sees long runs of small
// varints (zeros inside one exchange message, tick-sized price steps) and squeezes them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace tv::fmt {

enum class IntEncoding : std::uint8_t {
  kPlain = 0,         // t_i = v_i
  kDelta = 1,         // t_0 = v_0, t_i = v_i - v_{i-1}
  kDeltaOfDelta = 2,  // t_0 = v_0, t_1 = v_1 - v_0, t_i = (v_i - v_{i-1}) - (v_{i-1} - v_{i-2})
  kDeltaByKey = 3,    // t_i = v_i - (previous value with the same key, initially 0); key is 0 or 1
};

inline constexpr std::uint8_t kIntEncodingCount = 4;
inline constexpr std::uint8_t kRelativeBit = 0x80;
inline constexpr std::uint8_t kStreamBit = 0x40;

std::string_view to_string(IntEncoding e) noexcept;

enum class ColumnError : std::uint8_t {
  kTruncated,  // ran out of bytes
  kEncoding,   // unknown encoding byte, or a context the encoding needs is missing
  kTrailing,   // bytes left over after the last value
  kZstd,       // zstd rejected the block
  kSize,       // decompressed size differs from the size recorded in the index
};

std::string_view to_string(ColumnError e) noexcept;

// What an encoding may look at besides the values themselves.
struct IntContext {
  std::span<const std::uint8_t> keys;       // kDeltaByKey: one key (0 or 1) per value
  std::span<const std::int64_t> reference;  // relative mode: one reference per value
};

// Append the encoding of `values` to `out`. `relative` subtracts ctx.reference first; `stream`
// writes the stream body instead of varints.
// Preconditions (checked by the caller): keys/reference have values.size() entries when used.
void encode_ints(std::span<const std::int64_t> values, IntEncoding encoding, bool relative,
                 const IntContext& ctx, std::vector<std::uint8_t>& out, bool stream = false);

// Decode exactly `count` values occupying all of `bytes` into `out` (resized to count).
std::expected<void, ColumnError> decode_ints(std::span<const std::uint8_t> bytes, std::size_t count,
                                             const IntContext& ctx, std::vector<std::int64_t>& out);

// The encoding byte of an encoded column, for reporting.
// Whether an encoded column uses the stream body (false for an empty or unknown header).
bool peek_stream(std::span<const std::uint8_t> bytes) noexcept;

std::optional<IntEncoding> peek_encoding(std::span<const std::uint8_t> bytes) noexcept;

}  // namespace tv::fmt
