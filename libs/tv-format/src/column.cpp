#include "tv/format/column.hpp"

#include "tv/format/varint.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace tv::fmt {
namespace {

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
                 const IntContext& ctx, std::vector<std::uint8_t>& out) {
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
  out.push_back(static_cast<std::uint8_t>(static_cast<std::uint8_t>(encoding) |
                                          (relative ? kRelativeBit : std::uint8_t{0})));
  put_varint(out, g);
  for (const std::int64_t x : t) {
    put_svarint(out, scale == 1 ? x : x / scale);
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
  const auto enc_raw = static_cast<std::uint8_t>(*head & static_cast<std::uint8_t>(~kRelativeBit));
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
  // Every value takes at least one byte: reject a count the bytes can't hold before resizing.
  if (r.remaining() < count) {
    return std::unexpected(ColumnError::kTruncated);
  }
  out.resize(count);

  std::int64_t prev = 0;
  std::int64_t prev_delta = 0;
  std::array<std::int64_t, 2> by_key{};
  for (std::size_t i = 0; i < count; ++i) {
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
        std::int64_t& p = by_key[ctx.keys[i] & 1U];
        v = wrap_add(p, t);
        p = v;
        break;
      }
    }
    prev = v;
    out[i] = v;
  }
  if (!r.done()) {
    return std::unexpected(ColumnError::kTrailing);
  }
  if (relative) {
    for (std::size_t i = 0; i < count; ++i) {
      out[i] = wrap_add(out[i], ctx.reference[i]);
    }
  }
  return {};
}

std::optional<IntEncoding> peek_encoding(std::span<const std::uint8_t> bytes) noexcept {
  if (bytes.empty()) {
    return std::nullopt;
  }
  const auto e = static_cast<std::uint8_t>(bytes[0] & static_cast<std::uint8_t>(~kRelativeBit));
  if (e >= kIntEncodingCount) {
    return std::nullopt;
  }
  return static_cast<IntEncoding>(e);
}

}  // namespace tv::fmt
