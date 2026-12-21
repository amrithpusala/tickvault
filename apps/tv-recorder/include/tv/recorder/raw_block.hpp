// Raw exchange frames, batched and zstd-compressed into one segment record per block.
//
// Compressing frames one at a time compresses poorly, so frames are buffered and written as a
// block every second or every ~1 MiB. A crash loses at most the unwritten block, and the
// segment's per-record CRC catches a torn one.
//
// Record payload: u8 version | u32 frame_count | u32 raw_len | zstd frame
// Decompressed:   repeated [i64 recv_ts_ns | u32 len | bytes]
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tv {

inline constexpr std::uint8_t kRawBlockVersion = 1;
// Raw bytes after which a block should be written, even before the timer.
inline constexpr std::size_t kRawBlockTargetBytes = std::size_t{1024} * 1024;

struct RawFrame {
  std::int64_t recv_ts_ns = 0;
  std::string data;
  friend bool operator==(const RawFrame&, const RawFrame&) = default;
};

enum class RawBlockError : std::uint8_t { kCompress, kDecompress, kMalformed, kVersion };

std::string_view to_string(RawBlockError e) noexcept;

class RawBlockBuilder {
 public:
  void add(std::int64_t recv_ts_ns, std::string_view frame);
  [[nodiscard]] bool empty() const noexcept { return frames_ == 0; }
  [[nodiscard]] std::size_t raw_bytes() const noexcept { return raw_.size(); }
  [[nodiscard]] std::uint32_t frames() const noexcept { return frames_; }
  // Compress the buffered frames into a record payload and reset the builder.
  std::expected<std::vector<std::uint8_t>, RawBlockError> finish(int level = 3);

 private:
  std::vector<std::uint8_t> raw_;
  std::uint32_t frames_ = 0;
};

std::expected<std::vector<RawFrame>, RawBlockError> decode_raw_block(
    std::span<const std::uint8_t> payload);

}  // namespace tv
