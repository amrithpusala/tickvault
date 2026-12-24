#include "tv/format/column.hpp"

#include "tv/format/varint.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace tv::fmt {
namespace {

// The encoding byte's transform bits (below kStreamBit and kRelativeBit).
constexpr unsigned kTransformMask = 0x3FU;

std::uint64_t magnitude(std::int64_t v) noexcept {
  const auto u = static_cast<std::uint64_t>(v);
  return v < 0 ? ~u + 1U : u;
}

// Forward transform into `t` (same length as `values`).
void transform(std::span<const std::int64_t> v, IntEncoding enc, std::span<const std::uint8_t> keys,
               std::vector<std::int64_t>& t) {
  t.resize(v.size());
  switch (enc) {
    case IntEncoding::kPlain:
      std::ranges::copy(v, t.begin());
      return;
    case IntEncoding::kDelta: {
      std::int64_t prev = 0;
      for (std::size_t i = 0; i < v.size(); ++i) {
        t[i] = wrap_sub(v[i], prev);
        prev = v[i];
      }
      return;
    }
    case IntEncoding::kDeltaOfDelta: {
      std::int64_t prev = 0;
      std::int64_t prev_delta = 0;
      for (std::size_t i = 0; i < v.size(); ++i) {
        const std::int64_t d = wrap_sub(v[i], prev);
        t[i] = i < 2 ? d : wrap_sub(d, prev_delta);
        prev_delta = d;
        prev = v[i];
      }
      return;
    }
    case IntEncoding::kDeltaByKey: {
      std::array<std::int64_t, 2> prev{};
      for (std::size_t i = 0; i < v.size(); ++i) {
        std::int64_t& p = prev[keys[i] & 1U];
        t[i] = wrap_sub(v[i], p);
        p = v[i];
      }
      return;
    }
  }
}

std::uint64_t load_u64(const std::uint8_t* p) noexcept {
  std::uint64_t v = 0;
  std::memcpy(&v, p, sizeof v);
  if constexpr (std::endian::native == std::endian::big) {
    v = std::byteswap(v);
  }
  return v;
}

// Stream body: one nibble per value (its byte length, 0-8; low nibble first), then each
// value's zigzag bytes, little endian.
// Value i's byte length from the control nibbles.
unsigned nibble(const std::uint8_t* ctrl, std::size_t i) noexcept {
  return (static_cast<unsigned>(ctrl[i / 2]) >> ((i & 1U) * 4U)) & 0xFU;
}

void put_stream(std::span<const std::int64_t> q, std::vector<std::uint8_t>& out) {
  const std::size_t ctrl = out.size();
  out.resize(ctrl + ((q.size() + 1) / 2), 0);
  for (std::size_t i = 0; i < q.size(); ++i) {
    std::uint64_t z = zigzag(q[i]);
    const auto len = static_cast<unsigned>((std::bit_width(z) + 7) / 8);
    std::uint8_t& c = out[ctrl + (i / 2)];
    c = static_cast<std::uint8_t>(static_cast<unsigned>(c) | (len << ((i & 1U) * 4U)));
    for (unsigned k = 0; k < len; ++k) {
      out.push_back(static_cast<std::uint8_t>(z & 0xFFU));
      z >>= 8U;
    }
  }
}

constexpr std::array<std::uint64_t, 9> kByteMask = {0,
                                                    0xFF,
                                                    0xFFFF,
                                                    0xFFFFFF,
                                                    0xFFFFFFFF,
                                                    0xFFFFFFFFFF,
                                                    0xFFFFFFFFFFFF,
                                                    0xFFFFFFFFFFFFFF,
                                                    ~std::uint64_t{0}};

// One unaligned 8-byte load and a mask per value while 8 bytes remain, so there is no branch
// on the data; the last few values go byte by byte.
std::expected<void, ColumnError> read_stream(ByteReader& r, std::size_t count, std::int64_t* out) {
  const auto ctrl = r.bytes((count + 1) / 2);
  if (!ctrl) {
    return std::unexpected(ColumnError::kTruncated);
  }
  const auto data = r.bytes(r.remaining());
  const std::uint8_t* p = data->data();
  const std::uint8_t* end = p + data->size();
  const std::uint8_t* c = ctrl->data();
  std::size_t i = 0;
  for (; i < count; ++i) {
    const unsigned len = nibble(c, i);
    if (len > 8U) {
      return std::unexpected(ColumnError::kEncoding);
    }
    if (end - p < 8) {
      break;
    }
    out[i] = unzigzag(load_u64(p) & kByteMask[len]);
    p += len;
  }
  for (; i < count; ++i) {
    const unsigned len = nibble(c, i);
    if (len > 8U || static_cast<std::size_t>(end - p) < std::size_t{len}) {
      return std::unexpected(len > 8U ? ColumnError::kEncoding : ColumnError::kTruncated);
    }
    std::uint64_t z = 0;
    for (unsigned k = 0; k < len; ++k) {
      z |= static_cast<std::uint64_t>(p[k]) << (8U * k);
    }
    out[i] = unzigzag(z);
    p += len;
  }
  if (p != end) {
    return std::unexpected(ColumnError::kTrailing);
  }
  return {};
}

// Undo scale and transform in place: out holds q_i on entry, v_i on return.
void inverse(IntEncoding enc, std::int64_t scale, std::span<const std::uint8_t> keys,
             std::span<std::int64_t> out) noexcept {
  if (scale != 1) {
    for (std::int64_t& x : out) {
      x = wrap_mul(x, scale);
    }
  }
  switch (enc) {
    case IntEncoding::kPlain:
      return;
    case IntEncoding::kDelta: {
      std::int64_t prev = 0;
      for (std::int64_t& x : out) {
        prev = wrap_add(prev, x);
        x = prev;
      }
      return;
    }
    case IntEncoding::kDeltaOfDelta: {
      std::int64_t prev = 0;
      std::int64_t d = 0;
      for (std::size_t i = 0; i < out.size(); ++i) {
        d = i < 2 ? out[i] : wrap_add(d, out[i]);
        prev = wrap_add(prev, d);
        out[i] = prev;
      }
      return;
    }
    case IntEncoding::kDeltaByKey: {
      // Both running sums stay in registers and the side picks one with a mask; a table of two
      // sums in memory makes every row wait on the previous row's store.
      std::uint64_t sum0 = 0;
      std::uint64_t sum1 = 0;
      for (std::size_t i = 0; i < out.size(); ++i) {
        const std::uint64_t mask = ~std::uint64_t{0} + (keys[i] & 1U);  // all ones for side 0
        const auto v = static_cast<std::uint64_t>(out[i]);
        sum0 += v & mask;
        sum1 += v & ~mask;
        out[i] = static_cast<std::int64_t>((sum0 & mask) | (sum1 & ~mask));
      }
      return;
    }
  }
}

// Varint body, decoded and inverted in one pass (a second pass over the values cost 10-15% of
// a whole-file scan).
std::expected<void, ColumnError> read_varints(ByteReader& r, IntEncoding enc, std::int64_t scale,
                                              std::span<const std::uint8_t> keys,
                                              std::span<std::int64_t> out) {
  std::int64_t prev = 0;
  std::int64_t prev_delta = 0;
  std::array<std::int64_t, 2> by_key{};
  for (std::size_t i = 0; i < out.size(); ++i) {
    const auto z = r.svarint();
    if (!z) {
      return std::unexpected(ColumnError::kTruncated);
    }
    const std::int64_t t = wrap_mul(*z, scale);
    std::int64_t v = 0;
    switch (enc) {
      case IntEncoding::kPlain:
        v = t;
        break;
      case IntEncoding::kDelta:
        v = wrap_add(prev, t);
        break;
      case IntEncoding::kDeltaOfDelta: {
        const std::int64_t d = i < 2 ? t : wrap_add(prev_delta, t);
        v = wrap_add(prev, d);
        prev_delta = d;
        break;
      }
      case IntEncoding::kDeltaByKey: {
        std::int64_t& p = by_key[keys[i] & 1U];
        v = wrap_add(p, t);
        p = v;
        break;
      }
    }
    prev = v;
    out[i] = v;
  }
  return {};
}

}  // namespace

std::string_view to_string(IntEncoding e) noexcept {
  switch (e) {
    case IntEncoding::kPlain:
      return "plain";
    case IntEncoding::kDelta:
      return "delta";
    case IntEncoding::kDeltaOfDelta:
      return "delta-of-delta";
    case IntEncoding::kDeltaByKey:
      return "delta-by-side";
  }
  return "?";
}

std::string_view to_string(ColumnError e) noexcept {
  switch (e) {
    case ColumnError::kTruncated:
      return "truncated column";
    case ColumnError::kEncoding:
      return "bad column encoding";
    case ColumnError::kTrailing:
      return "trailing bytes after column";
    case ColumnError::kZstd:
      return "zstd error";
    case ColumnError::kSize:
      return "decompressed size mismatch";
  }
  return "?";
}

void encode_ints(std::span<const std::int64_t> values, IntEncoding encoding, bool relative,
                 const IntContext& ctx, std::vector<std::uint8_t>& out, bool stream) {
  std::vector<std::int64_t> rel;
  std::span<const std::int64_t> src = values;
  if (relative) {
    rel.resize(values.size());
    for (std::size_t i = 0; i < values.size(); ++i) {
      rel[i] = wrap_sub(values[i], ctx.reference[i]);
    }
    src = rel;
  }
  std::vector<std::int64_t> t;
  transform(src, encoding, ctx.keys, t);

  std::uint64_t g = 0;
  for (const std::int64_t x : t) {
    g = std::gcd(g, magnitude(x));
    if (g == 1) {
      break;
    }
  }
  if (g == 0 || g > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    g = 1;
  }
  const auto scale = static_cast<std::int64_t>(g);

  out.reserve(out.size() + 2 + t.size());
  out.push_back(static_cast<std::uint8_t>(static_cast<unsigned>(encoding) |
                                          (relative ? unsigned{kRelativeBit} : 0U) |
                                          (stream ? unsigned{kStreamBit} : 0U)));
  put_varint(out, g);
  if (scale != 1) {
    for (std::int64_t& x : t) {
      x /= scale;
    }
  }
  if (stream) {
    put_stream(t, out);
    return;
  }
  for (const std::int64_t x : t) {
    put_svarint(out, x);
  }
}

std::expected<void, ColumnError> decode_ints(std::span<const std::uint8_t> bytes, std::size_t count,
                                             const IntContext& ctx,
                                             std::vector<std::int64_t>& out) {
  ByteReader r(bytes);
  const auto head = r.fixed<std::uint8_t>();
  if (!head) {
    return std::unexpected(ColumnError::kTruncated);
  }
  const bool relative = (*head & kRelativeBit) != 0;
  const bool stream = (*head & kStreamBit) != 0;
  const auto enc_raw = static_cast<std::uint8_t>(unsigned{*head} & kTransformMask);
  if (enc_raw >= kIntEncodingCount) {
    return std::unexpected(ColumnError::kEncoding);
  }
  const auto enc = static_cast<IntEncoding>(enc_raw);
  if ((enc == IntEncoding::kDeltaByKey && ctx.keys.size() < count) ||
      (relative && ctx.reference.size() < count)) {
    return std::unexpected(ColumnError::kEncoding);
  }
  const auto g = r.varint();
  if (!g) {
    return std::unexpected(ColumnError::kTruncated);
  }
  if (*g == 0 || *g > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return std::unexpected(ColumnError::kEncoding);
  }
  const auto scale = static_cast<std::int64_t>(*g);
  // Reject a count the bytes can't hold before resizing: a varint takes at least a byte per
  // value, the stream body half a byte.
  const std::size_t min_bytes = stream ? (count + 1) / 2 : count;
  if (r.remaining() < min_bytes) {
    return std::unexpected(ColumnError::kTruncated);
  }
  out.resize(count);
  if (stream) {
    if (auto e = read_stream(r, count, out.data()); !e) {
      return e;
    }
    inverse(enc, scale, ctx.keys, out);
  } else {
    if (auto e = read_varints(r, enc, scale, ctx.keys, out); !e) {
      return e;
    }
    if (!r.done()) {
      return std::unexpected(ColumnError::kTrailing);
    }
  }
  if (relative) {
    for (std::size_t i = 0; i < count; ++i) {
      out[i] = wrap_add(out[i], ctx.reference[i]);
    }
  }
  return {};
}

bool peek_stream(std::span<const std::uint8_t> bytes) noexcept {
  return !bytes.empty() && (bytes[0] & kStreamBit) != 0 && peek_encoding(bytes).has_value();
}

std::optional<IntEncoding> peek_encoding(std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.empty()) {
    return std::nullopt;
  }
  const auto e = static_cast<std::uint8_t>(unsigned{bytes[0]} & kTransformMask);
  if (e >= kIntEncodingCount) {
    return std::nullopt;
  }
  return static_cast<IntEncoding>(e);
}

}  // namespace tv::fmt
