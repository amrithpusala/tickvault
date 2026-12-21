#include "tv/recorder/segment.hpp"

#include <crc32c/crc32c.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace tv {
namespace {

constexpr std::array<std::uint8_t, 8> kMagic = {'T', 'V', 'S', 'E', 'G', 0, 0, 1};
// Buffered bytes that trigger a write to the OS.
constexpr std::size_t kFlushThreshold = std::size_t{256} * 1024;

IoError io_error(std::string_view op) noexcept {
  return IoError{.kind = IoError::Kind::kIo, .err = errno, .op = op};
}

void put_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) {
    out.push_back(static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU));
  }
}

std::uint32_t get_u32(std::span<const std::uint8_t> b) noexcept {
  std::uint32_t v = 0;
  for (std::size_t i = 4; i-- > 0;) {
    v = (v << 8U) | std::uint32_t{b[i]};
  }
  return v;
}

std::uint32_t crc_of(std::span<const std::uint8_t> payload) noexcept {
  return crc32c::Crc32c(payload.data(), payload.size());
}

// Read exactly buf.size() bytes at `offset`. Returns false on EOF or error.
bool pread_exact(int fd, std::span<std::uint8_t> buf, std::uint64_t offset) noexcept {
  std::size_t done = 0;
  while (done < buf.size()) {
    const ssize_t n =
        ::pread(fd, buf.data() + done, buf.size() - done, static_cast<off_t>(offset + done));
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

bool write_all(int fd, std::span<const std::uint8_t> buf) noexcept {
  std::size_t done = 0;
  while (done < buf.size()) {
    const ssize_t n = ::write(fd, buf.data() + done, buf.size() - done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0) {
      return false;
    }
    done += static_cast<std::size_t>(n);
  }
  return true;
}

int sync_fd(int fd) noexcept {
#if defined(__APPLE__)
  return ::fsync(fd);
#else
  return ::fdatasync(fd);
#endif
}

std::array<std::uint8_t, kSegmentHeaderSize> make_header(SegmentKind kind) noexcept {
  std::array<std::uint8_t, kSegmentHeaderSize> h{};
  std::ranges::copy(kMagic, h.begin());
  h[kMagic.size()] = static_cast<std::uint8_t>(kind);
  return h;
}

struct ScanState {
  std::uint64_t records = 0;
  std::uint64_t valid_end = kSegmentHeaderSize;
  bool torn = false;
};

// Walk the records of an open segment of `file_size` bytes (header already validated),
// calling on_record for each intact payload. Memory is bounded by the largest record.
ScanState scan_fd(int fd, std::uint64_t file_size,
                  const std::function<void(std::span<const std::uint8_t>)>& on_record) {
  ScanState st;
  std::array<std::uint8_t, kRecordHeaderSize> rh{};
  std::vector<std::uint8_t> payload;
  std::uint64_t off = kSegmentHeaderSize;
  while (off < file_size) {
    if (file_size - off < kRecordHeaderSize || !pread_exact(fd, rh, off)) {
      st.torn = true;
      break;
    }
    const std::uint32_t len = get_u32(std::span(rh).first(4));
    const std::uint32_t crc = get_u32(std::span(rh).subspan(4));
    if (len > kMaxRecordLen || file_size - off - kRecordHeaderSize < len) {
      st.torn = true;
      break;
    }
    payload.resize(len);
    if (!pread_exact(fd, payload, off + kRecordHeaderSize) || crc_of(payload) != crc) {
      st.torn = true;
      break;
    }
    if (on_record) {
      on_record(payload);
    }
    off += kRecordHeaderSize + len;
    ++st.records;
    st.valid_end = off;
  }
  return st;
}

// Validate the header of an open file. kBadHeader if the magic or kind is wrong.
std::expected<SegmentKind, IoError> read_header(int fd) {
  std::array<std::uint8_t, kSegmentHeaderSize> h{};
  if (!pread_exact(fd, h, 0) || !std::equal(kMagic.begin(), kMagic.end(), h.begin())) {
    return std::unexpected(IoError{.kind = IoError::Kind::kBadHeader, .err = 0, .op = "header"});
  }
  const auto k = h[kMagic.size()];
  if (k != static_cast<std::uint8_t>(SegmentKind::kRaw) &&
      k != static_cast<std::uint8_t>(SegmentKind::kEvents)) {
    return std::unexpected(IoError{.kind = IoError::Kind::kBadHeader, .err = 0, .op = "header"});
  }
  return static_cast<SegmentKind>(k);
}

}  // namespace

std::string_view to_string(SegmentKind k) noexcept {
  switch (k) {
    case SegmentKind::kRaw:
      return "raw";
    case SegmentKind::kEvents:
      return "events";
  }
  return "unknown";
}

std::string IoError::message() const {
  switch (kind) {
    case Kind::kIo:
      return std::string(op) + ": " + std::generic_category().message(err);
    case Kind::kBadHeader:
      return "segment header is not a TickVault segment of the expected kind";
    case Kind::kTooLarge:
      return "record exceeds the maximum record size";
    case Kind::kClosed:
      return "segment writer is closed";
  }
  return "unknown I/O error";
}

std::expected<SegmentWriter, IoError> SegmentWriter::open(const std::filesystem::path& path,
                                                          SegmentKind kind) {
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  if (ec) {
    return std::unexpected(IoError{.kind = IoError::Kind::kIo, .err = ec.value(), .op = "mkdir"});
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
  if (fd < 0) {
    return std::unexpected(io_error("open"));
  }
  const auto fail = [fd](IoError e) {
    ::close(fd);
    return std::unexpected(e);
  };

  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    return fail(io_error("fstat"));
  }
  const auto file_size = static_cast<std::uint64_t>(st.st_size);

  RecoveryInfo info;
  if (file_size < kSegmentHeaderSize) {
    // New file, or a crash before the header was complete: start it over.
    if (::ftruncate(fd, 0) != 0) {
      return fail(io_error("ftruncate"));
    }
    const auto header = make_header(kind);
    if (!write_all(fd, header) || sync_fd(fd) != 0) {
      return fail(io_error("write header"));
    }
    info.truncated_bytes = file_size;
    info.valid_bytes = kSegmentHeaderSize;
  } else {
    const auto existing = read_header(fd);
    if (!existing || *existing != kind) {
      return fail(IoError{.kind = IoError::Kind::kBadHeader, .err = 0, .op = "header"});
    }
    const ScanState scan = scan_fd(fd, file_size, {});
    info.records = scan.records;
    info.valid_bytes = scan.valid_end;
    info.truncated_bytes = file_size - scan.valid_end;
    if (scan.valid_end != file_size &&
        (::ftruncate(fd, static_cast<off_t>(scan.valid_end)) != 0 || sync_fd(fd) != 0)) {
      return fail(io_error("truncate torn tail"));
    }
  }
  if (::lseek(fd, static_cast<off_t>(info.valid_bytes), SEEK_SET) < 0) {
    return fail(io_error("lseek"));
  }
  return SegmentWriter(fd, path, info, info.valid_bytes);
}

SegmentWriter::SegmentWriter(int fd, std::filesystem::path path, RecoveryInfo recovery,
                             std::uint64_t file_size)
    : fd_(fd), path_(std::move(path)), recovery_(recovery), file_size_(file_size) {
  buffer_.reserve(kFlushThreshold + kRecordHeaderSize);
}

SegmentWriter::SegmentWriter(SegmentWriter&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)),
      path_(std::move(other.path_)),
      recovery_(other.recovery_),
      file_size_(other.file_size_),
      buffer_(std::move(other.buffer_)) {}

SegmentWriter& SegmentWriter::operator=(SegmentWriter&& other) noexcept {
  if (this != &other) {
    [[maybe_unused]] const auto closed = close();  // move-assign can't report errors
    fd_ = std::exchange(other.fd_, -1);
    path_ = std::move(other.path_);
    recovery_ = other.recovery_;
    file_size_ = other.file_size_;
    buffer_ = std::move(other.buffer_);
  }
  return *this;
}

SegmentWriter::~SegmentWriter() {
  // Call close() explicitly to observe errors; the destructor is best effort.
  [[maybe_unused]] const auto closed = close();
}

std::expected<void, IoError> SegmentWriter::append(std::span<const std::uint8_t> payload) {
  if (fd_ < 0) {
    return std::unexpected(IoError{.kind = IoError::Kind::kClosed, .err = 0, .op = "append"});
  }
  if (payload.size() > kMaxRecordLen) {
    return std::unexpected(IoError{.kind = IoError::Kind::kTooLarge, .err = 0, .op = "append"});
  }
  put_u32(buffer_, static_cast<std::uint32_t>(payload.size()));
  put_u32(buffer_, crc_of(payload));
  buffer_.insert(buffer_.end(), payload.begin(), payload.end());
  if (buffer_.size() >= kFlushThreshold) {
    return flush();
  }
  return {};
}

std::expected<void, IoError> SegmentWriter::flush() {
  if (fd_ < 0) {
    return std::unexpected(IoError{.kind = IoError::Kind::kClosed, .err = 0, .op = "flush"});
  }
  if (buffer_.empty()) {
    return {};
  }
  if (!write_all(fd_, buffer_)) {
    // A partial write leaves a torn tail; the next open() truncates it.
    return std::unexpected(io_error("write"));
  }
  file_size_ += buffer_.size();
  buffer_.clear();
  return {};
}

std::expected<void, IoError> SegmentWriter::sync() {
  if (auto r = flush(); !r) {
    return r;
  }
  if (sync_fd(fd_) != 0) {
    return std::unexpected(io_error("fsync"));
  }
  return {};
}

std::expected<void, IoError> SegmentWriter::close() {
  if (fd_ < 0) {
    return {};
  }
  auto r = sync();
  ::close(fd_);
  fd_ = -1;
  return r;
}

std::expected<ScanResult, IoError> read_segment(const std::filesystem::path& path) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return std::unexpected(io_error("open"));
  }
  struct stat st{};
  if (::fstat(fd, &st) != 0) {
    const IoError e = io_error("fstat");
    ::close(fd);
    return std::unexpected(e);
  }
  const auto kind = read_header(fd);
  if (!kind) {
    ::close(fd);
    return std::unexpected(kind.error());
  }
  ScanResult out;
  out.kind = *kind;
  const ScanState scan = scan_fd(
      fd, static_cast<std::uint64_t>(st.st_size),
      [&out](std::span<const std::uint8_t> p) { out.records.emplace_back(p.begin(), p.end()); });
  ::close(fd);
  out.valid_bytes = scan.valid_end;
  out.torn = scan.torn;
  return out;
}

}  // namespace tv
