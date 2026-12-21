// Append-only segment files that survive crashes.
//
// File layout:
//   header: 8-byte magic "TVSEG\0\0\1", u8 kind, 7 reserved zero bytes
//   records: [u32 len LE][u32 crc32c(payload) LE][payload] ...
//
// A crash can leave a torn final record. Opening an existing segment for append scans it and
// truncates at the first record whose length or CRC doesn't check out, so every record that
// remains is exactly what was written.
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tv {

inline constexpr std::size_t kSegmentHeaderSize = 16;
inline constexpr std::size_t kRecordHeaderSize = 8;
// Upper bound on one record's payload; a larger length field means corruption.
inline constexpr std::uint32_t kMaxRecordLen = 64U * 1024U * 1024U;

enum class SegmentKind : std::uint8_t {
  kRaw = 1,     // zstd-compressed blocks of raw exchange frames
  kEvents = 2,  // one encoded BookEvent per record
};

std::string_view to_string(SegmentKind k) noexcept;

struct IoError {
  enum class Kind : std::uint8_t { kIo, kBadHeader, kTooLarge, kClosed };
  Kind kind = Kind::kIo;
  int err = 0;          // errno for kIo
  std::string_view op;  // failing operation ("open", "write", ...)
  [[nodiscard]] std::string message() const;
};

// What opening an existing segment found and repaired.
struct RecoveryInfo {
  std::uint64_t records = 0;          // intact records kept
  std::uint64_t valid_bytes = 0;      // file size after repair
  std::uint64_t truncated_bytes = 0;  // torn bytes removed from the tail
};

class SegmentWriter {
 public:
  // Open `path` for appending, creating parent directories and the header if needed.
  // An existing file is scanned and any torn tail is truncated.
  static std::expected<SegmentWriter, IoError> open(const std::filesystem::path& path,
                                                    SegmentKind kind);

  SegmentWriter(const SegmentWriter&) = delete;
  SegmentWriter& operator=(const SegmentWriter&) = delete;
  SegmentWriter(SegmentWriter&& other) noexcept;
  SegmentWriter& operator=(SegmentWriter&& other) noexcept;
  ~SegmentWriter();

  // Buffer one record. Data reaches the OS on flush() or when the buffer fills.
  std::expected<void, IoError> append(std::span<const std::uint8_t> payload);
  // Write buffered records to the OS.
  std::expected<void, IoError> flush();
  // flush() then fsync, so records survive power loss.
  std::expected<void, IoError> sync();
  // sync() and close. Safe to call twice.
  std::expected<void, IoError> close();

  [[nodiscard]] const RecoveryInfo& recovery() const noexcept { return recovery_; }
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
  // Bytes in the file plus buffered bytes.
  [[nodiscard]] std::uint64_t size() const noexcept { return file_size_ + buffer_.size(); }

 private:
  SegmentWriter(int fd, std::filesystem::path path, RecoveryInfo recovery, std::uint64_t file_size);

  int fd_ = -1;
  std::filesystem::path path_;
  RecoveryInfo recovery_;
  std::uint64_t file_size_ = 0;
  std::vector<std::uint8_t> buffer_;
};

// Result of scanning a segment's records.
struct ScanResult {
  SegmentKind kind = SegmentKind::kRaw;
  std::vector<std::vector<std::uint8_t>> records;
  std::uint64_t valid_bytes = 0;  // offset just past the last intact record
  bool torn = false;              // bytes after valid_bytes did not form a valid record
};

// Read every intact record of a segment (for recovery checks, tests and tools).
std::expected<ScanResult, IoError> read_segment(const std::filesystem::path& path);

}  // namespace tv
