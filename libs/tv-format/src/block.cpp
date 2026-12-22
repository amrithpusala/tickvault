#include "tv/format/block.hpp"

#include "tv/format/column.hpp"

#include <zstd.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace tv::fmt {

Compressor::Compressor(int level) : ctx_(ZSTD_createCCtx()), level_(level) {
  if (ctx_ == nullptr) {
    throw std::bad_alloc();
  }
}

Compressor::Compressor(Compressor&& other) noexcept
    : ctx_(std::exchange(other.ctx_, nullptr)), level_(other.level_) {}

Compressor& Compressor::operator=(Compressor&& other) noexcept {
  if (this != &other) {
    ZSTD_freeCCtx(ctx_);
    ctx_ = std::exchange(other.ctx_, nullptr);
    level_ = other.level_;
  }
  return *this;
}

Compressor::~Compressor() {
  ZSTD_freeCCtx(ctx_);
}

std::expected<void, ColumnError> Compressor::compress(std::span<const std::uint8_t> in,
                                                      std::vector<std::uint8_t>& out) {
  out.resize(ZSTD_compressBound(in.size()));
  const std::size_t n =
      ZSTD_compressCCtx(ctx_, out.data(), out.size(), in.data(), in.size(), level_);
  if (ZSTD_isError(n) != 0U) {
    out.clear();
    return std::unexpected(ColumnError::kZstd);
  }
  out.resize(n);
  return {};
}

Decompressor::Decompressor() : ctx_(ZSTD_createDCtx()) {
  if (ctx_ == nullptr) {
    throw std::bad_alloc();
  }
}

Decompressor::Decompressor(Decompressor&& other) noexcept
    : ctx_(std::exchange(other.ctx_, nullptr)) {}

Decompressor& Decompressor::operator=(Decompressor&& other) noexcept {
  if (this != &other) {
    ZSTD_freeDCtx(ctx_);
    ctx_ = std::exchange(other.ctx_, nullptr);
  }
  return *this;
}

Decompressor::~Decompressor() {
  ZSTD_freeDCtx(ctx_);
}

std::expected<void, ColumnError> Decompressor::decompress(std::span<const std::uint8_t> in,
                                                          std::size_t raw_size,
                                                          std::vector<std::uint8_t>& out) {
  if (raw_size > kMaxChunkRawSize) {
    return std::unexpected(ColumnError::kSize);
  }
  // A frame always records its content size (ZSTD_compressCCtx writes it); check it before
  // allocating so a corrupt index can't make us decompress into the wrong size.
  const unsigned long long declared = ZSTD_getFrameContentSize(in.data(), in.size());
  if (declared == ZSTD_CONTENTSIZE_ERROR || declared == ZSTD_CONTENTSIZE_UNKNOWN) {
    return std::unexpected(ColumnError::kZstd);
  }
  if (declared != raw_size) {
    return std::unexpected(ColumnError::kSize);
  }
  out.resize(raw_size);
  const std::size_t n = ZSTD_decompressDCtx(ctx_, out.data(), out.size(), in.data(), in.size());
  if (ZSTD_isError(n) != 0U) {
    return std::unexpected(ColumnError::kZstd);
  }
  if (n != raw_size) {
    return std::unexpected(ColumnError::kSize);
  }
  return {};
}

}  // namespace tv::fmt
