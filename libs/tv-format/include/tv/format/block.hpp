// zstd compression of one column chunk. Contexts are reused: creating one per chunk would
// cost more than decompressing a small chunk.
#pragma once

#include "tv/format/column.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <vector>

struct ZSTD_CCtx_s;
struct ZSTD_DCtx_s;

namespace tv::fmt {

// Largest decompressed chunk accepted from a file: bounds allocation on corrupt input.
inline constexpr std::size_t kMaxChunkRawSize = std::size_t{256} * 1024U * 1024U;

class Compressor {
 public:
  explicit Compressor(int level);
  Compressor(const Compressor&) = delete;
  Compressor& operator=(const Compressor&) = delete;
  Compressor(Compressor&& other) noexcept;
  Compressor& operator=(Compressor&& other) noexcept;
  ~Compressor();

  // Replace `out` with the compressed form of `in`.
  std::expected<void, ColumnError> compress(std::span<const std::uint8_t> in,
                                            std::vector<std::uint8_t>& out);
  [[nodiscard]] int level() const noexcept { return level_; }

 private:
  ZSTD_CCtx_s* ctx_ = nullptr;
  int level_ = 0;
};

class Decompressor {
 public:
  Decompressor();
  Decompressor(const Decompressor&) = delete;
  Decompressor& operator=(const Decompressor&) = delete;
  Decompressor(Decompressor&& other) noexcept;
  Decompressor& operator=(Decompressor&& other) noexcept;
  ~Decompressor();

  // Replace `out` with the decompression of `in`, which must be exactly `raw_size` bytes.
  std::expected<void, ColumnError> decompress(std::span<const std::uint8_t> in,
                                              std::size_t raw_size, std::vector<std::uint8_t>& out);

 private:
  ZSTD_DCtx_s* ctx_ = nullptr;
};

}  // namespace tv::fmt
