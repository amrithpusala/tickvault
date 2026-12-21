// Binary encoding of BookEvent (the record payload inside event segments).
//
// Layout v1, little endian:
//   u8 version | u8 exchange | u8 side | u8 flags | u8 symbol_len | symbol bytes
//   i64 exchange_ts_ns | i64 recv_ts_ns | i64 price | i64 size
//   u8 seq_tag | seq payload (0: none, 1: u32 crc, 2: u64 counter, 3: i64 prev + i64 cur)
#pragma once

#include "tv/core/event.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>
#include <vector>

namespace tv {

inline constexpr std::uint8_t kCodecVersion = 1;
// Largest possible encoded event.
inline constexpr std::size_t kMaxEncodedLen = 5 + Symbol::kMaxLen + 32 + 1 + 16;

enum class DecodeError : std::uint8_t {
  kTruncated,
  kVersion,
  kExchange,
  kSide,
  kFlags,
  kSymbol,
  kSeqTag,
  kTrailing,
};

std::string_view to_string(DecodeError e) noexcept;

// Append the encoding of `ev` to `out`.
void encode(const BookEvent& ev, std::vector<std::uint8_t>& out);

// Decode exactly one event occupying all of `bytes`.
std::expected<BookEvent, DecodeError> decode(std::span<const std::uint8_t> bytes) noexcept;

}  // namespace tv
