#include "tv/recorder/raw_block.hpp"

#include <zstd.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tv {
namespace {

template <typename T>
void put_le(std::vector<std::uint8_t>& out, T v) {
  auto u = static_cast<std::uint64_t>(v);
  for (std::size_t i = 0; i < sizeof(T); ++i) {
    out.push_back(static_cast<std::uint8_t>(u & 0xFFU));
    u >>= 8U;
  }
}

template <typename T>
T get_le(std::span<const std::uint8_t> b) noexcept {
  std::uint64_t u = 0;
  for (std::size_t i = sizeof(T); i-- > 0;) {
    u = (u << 8U) | std::uint64_t{b[i]};
  }
  return static_cast<T>(u);
}

constexpr std::size_t kBlockHeader = 1 + 4 + 4;
constexpr std::size_t kFrameHeader = 8 + 4;

}  // namespace

std::string_view to_string(RawBlockError e) noexcept {
  switch (e) {
    case RawBlockError::kCompress:
      return "zstd compression failed";
    case RawBlockError::kDecompress:
      return "zstd decompression failed";
    case RawBlockError::kMalformed:
      return "malformed raw block";
    case RawBlockError::kVersion:
      return "unsupported raw block version";
  }
  return "unknown raw block error";
}

void RawBlockBuilder::add(std::int64_t recv_ts_ns, std::string_view frame) {
  put_le(raw_, recv_ts_ns);
  put_le(raw_, static_cast<std::uint32_t>(frame.size()));
  raw_.insert(raw_.end(), frame.begin(), frame.end());
  ++frames_;
}

std::expected<std::vector<std::uint8_t>, RawBlockError> RawBlockBuilder::finish(int level) {
  std::vector<std::uint8_t> out;
  out.reserve(kBlockHeader + ZSTD_compressBound(raw_.size()));
  out.push_back(kRawBlockVersion);
  put_le(out, frames_);
  put_le(out, static_cast<std::uint32_t>(raw_.size()));
  const std::size_t header = out.size();
  out.resize(header + ZSTD_compressBound(raw_.size()));
  const std::size_t n =
      ZSTD_compress(out.data() + header, out.size() - header, raw_.data(), raw_.size(), level);
  if (ZSTD_isError(n) != 0U) {
    return std::unexpected(RawBlockError::kCompress);
  }
  out.resize(header + n);
  raw_.clear();
  frames_ = 0;
  return out;
}

std::expected<std::vector<RawFrame>, RawBlockError> decode_raw_block(
    std::span<const std::uint8_t> payload) {
  if (payload.size() < kBlockHeader) {
    return std::unexpected(RawBlockError::kMalformed);
  }
  if (payload[0] != kRawBlockVersion) {
    return std::unexpected(RawBlockError::kVersion);
  }
  const auto count = get_le<std::uint32_t>(payload.subspan(1, 4));
  const auto raw_len = get_le<std::uint32_t>(payload.subspan(5, 4));
  // Each frame needs at least its header; a larger count means corruption.
  if (std::uint64_t{count} * kFrameHeader > raw_len) {
    return std::unexpected(RawBlockError::kMalformed);
  }
  const auto compressed = payload.subspan(kBlockHeader);
  const unsigned long long content = ZSTD_getFrameContentSize(compressed.data(), compressed.size());
  if (content != raw_len) {
    return std::unexpected(RawBlockError::kMalformed);
  }
  std::vector<std::uint8_t> raw(raw_len);
  const std::size_t n =
      ZSTD_decompress(raw.data(), raw.size(), compressed.data(), compressed.size());
  if (ZSTD_isError(n) != 0U || n != raw_len) {
    return std::unexpected(RawBlockError::kDecompress);
  }

  std::vector<RawFrame> frames;
  frames.reserve(count);
  std::span<const std::uint8_t> rest(raw);
  for (std::uint32_t i = 0; i < count; ++i) {
    if (rest.size() < kFrameHeader) {
      return std::unexpected(RawBlockError::kMalformed);
    }
    const auto ts = get_le<std::int64_t>(rest.first(8));
    const auto len = get_le<std::uint32_t>(rest.subspan(8, 4));
    rest = rest.subspan(kFrameHeader);
    if (rest.size() < len) {
      return std::unexpected(RawBlockError::kMalformed);
    }
    const auto bytes = rest.first(len);
    frames.push_back(RawFrame{.recv_ts_ns = ts, .data = std::string(bytes.begin(), bytes.end())});
    rest = rest.subspan(len);
  }
  if (!rest.empty()) {
    return std::unexpected(RawBlockError::kMalformed);
  }
  return frames;
}

}  // namespace tv
