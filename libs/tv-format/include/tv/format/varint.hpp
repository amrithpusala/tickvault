// Byte-level primitives shared by the columnar codecs: zigzag, LEB128 varints, fixed-width
// little-endian integers and a bounds-checked reader. Nothing here allocates except appends.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

namespace tv::fmt {

// Longest LEB128 encoding of a u64.
inline constexpr std::size_t kMaxVarintLen = 10;

[[nodiscard]] constexpr std::uint64_t zigzag(std::int64_t v) noexcept {
  const auto u = static_cast<std::uint64_t>(v);
  return (u << 1U) ^ (0U - (u >> 63U));
}

[[nodiscard]] constexpr std::int64_t unzigzag(std::uint64_t u) noexcept {
  return static_cast<std::int64_t>((u >> 1U) ^ (~(u & 1U) + 1U));
}

// Wrapping arithmetic on int64 through uint64, so deltas of any two values are lossless.
[[nodiscard]] constexpr std::int64_t wrap_sub(std::int64_t a, std::int64_t b) noexcept {
  return static_cast<std::int64_t>(static_cast<std::uint64_t>(a) - static_cast<std::uint64_t>(b));
}
[[nodiscard]] constexpr std::int64_t wrap_add(std::int64_t a, std::int64_t b) noexcept {
  return static_cast<std::int64_t>(static_cast<std::uint64_t>(a) + static_cast<std::uint64_t>(b));
}
[[nodiscard]] constexpr std::int64_t wrap_mul(std::int64_t a, std::int64_t b) noexcept {
  return static_cast<std::int64_t>(static_cast<std::uint64_t>(a) * static_cast<std::uint64_t>(b));
}

inline void put_varint(std::vector<std::uint8_t>& out, std::uint64_t v) {
  while (v >= 0x80U) {
    out.push_back(static_cast<std::uint8_t>(v | 0x80U));
    v >>= 7U;
  }
  out.push_back(static_cast<std::uint8_t>(v));
}

inline void put_svarint(std::vector<std::uint8_t>& out, std::int64_t v) {
  put_varint(out, zigzag(v));
}

template <typename T>
void put_fixed(std::vector<std::uint8_t>& out, T v) {
  static_assert(std::endian::native == std::endian::little ||
                std::endian::native == std::endian::big);
  auto u = static_cast<std::make_unsigned_t<T>>(v);
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    out.push_back(static_cast<std::uint8_t>(u & 0xFFU));
    u = static_cast<std::make_unsigned_t<T>>(u >> 8U);
  }
}

// The reader's single failure: it ran out of bytes or a varint was malformed.
struct ReadError {};

class ByteReader {
 public:
  explicit ByteReader(std::span<const std::uint8_t> bytes) noexcept : bytes_(bytes) {}

  [[nodiscard]] std::size_t remaining() const noexcept { return bytes_.size() - pos_; }
  [[nodiscard]] std::size_t position() const noexcept { return pos_; }
  [[nodiscard]] bool done() const noexcept { return pos_ == bytes_.size(); }

  std::expected<std::uint64_t, ReadError> varint() noexcept {
    std::uint64_t v = 0;
    for (unsigned shift = 0; shift < 64U; shift += 7U) {
      if (pos_ == bytes_.size()) {
        return std::unexpected(ReadError{});
      }
      const std::uint8_t b = bytes_[pos_++];
      // The 10th byte may only carry the top bit of a u64.
      if (shift == 63U && b > 1U) {
        return std::unexpected(ReadError{});
      }
      v |= static_cast<std::uint64_t>(b & 0x7FU) << shift;
      if ((b & 0x80U) == 0) {
        return v;
      }
    }
    return std::unexpected(ReadError{});
  }

  std::expected<std::int64_t, ReadError> svarint() noexcept { return varint().transform(unzigzag); }

  template <typename T>
  std::expected<T, ReadError> fixed() noexcept {
    if (remaining() < sizeof(T)) {
      return std::unexpected(ReadError{});
    }
    std::uint64_t u = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
      u |= static_cast<std::uint64_t>(bytes_[pos_ + i]) << (8U * i);
    }
    pos_ += sizeof(T);
    return static_cast<T>(static_cast<std::make_unsigned_t<T>>(u));
  }

  std::expected<std::span<const std::uint8_t>, ReadError> bytes(std::size_t n) noexcept {
    if (remaining() < n) {
      return std::unexpected(ReadError{});
    }
    const auto s = bytes_.subspan(pos_, n);
    pos_ += n;
    return s;
  }

 private:
  std::span<const std::uint8_t> bytes_;
  std::size_t pos_ = 0;
};

}  // namespace tv::fmt
