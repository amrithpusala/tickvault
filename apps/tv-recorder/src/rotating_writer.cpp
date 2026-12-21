#include "tv/recorder/rotating_writer.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace tv {
namespace {

constexpr std::int64_t kNsPerHour = 3'600'000'000'000;

std::int64_t hour_of(std::int64_t ts_ns) noexcept {
  // Floor division so pre-epoch timestamps still bucket correctly.
  return (ts_ns >= 0) ? ts_ns / kNsPerHour : ((ts_ns + 1) / kNsPerHour) - 1;
}

}  // namespace

std::filesystem::path segment_path(const std::filesystem::path& root, SegmentKind kind,
                                   Exchange exchange, const Symbol& symbol, std::int64_t ts_ns) {
  using namespace std::chrono;
  const sys_time<hours> hour{hours{hour_of(ts_ns)}};
  const auto day = floor<days>(hour);
  return root / std::string(to_string(kind)) / std::string(to_string(exchange)) /
         symbol.file_safe() / std::format("{:%Y-%m-%d}", day) /
         std::format("{:02}.seg", (hour - day).count());
}

RotatingWriter::RotatingWriter(std::filesystem::path root, SegmentKind kind, Exchange exchange,
                               Symbol symbol, OnOpen on_open)
    : root_(std::move(root)),
      kind_(kind),
      exchange_(exchange),
      symbol_(symbol),
      on_open_(std::move(on_open)) {}

std::expected<void, IoError> RotatingWriter::append(std::int64_t now_ns,
                                                    std::span<const std::uint8_t> payload) {
  const std::int64_t hour = hour_of(now_ns);
  if (!current_ || hour != hour_) {
    if (current_) {
      // Seal the finished hour durably before moving on.
      if (auto r = current_->close(); !r) {
        current_.reset();
        return r;
      }
      current_.reset();
    }
    auto opened =
        SegmentWriter::open(segment_path(root_, kind_, exchange_, symbol_, now_ns), kind_);
    if (!opened) {
      return std::unexpected(opened.error());
    }
    current_.emplace(std::move(*opened));
    hour_ = hour;
    if (on_open_) {
      on_open_(current_->path(), current_->recovery());
    }
  }
  return current_->append(payload);
}

std::expected<void, IoError> RotatingWriter::flush() {
  return current_ ? current_->flush() : std::expected<void, IoError>{};
}

std::expected<void, IoError> RotatingWriter::sync() {
  return current_ ? current_->sync() : std::expected<void, IoError>{};
}

std::expected<void, IoError> RotatingWriter::close() {
  if (!current_) {
    return {};
  }
  auto r = current_->close();
  current_.reset();
  return r;
}

std::optional<std::filesystem::path> RotatingWriter::current_path() const {
  if (!current_) {
    return std::nullopt;
  }
  return current_->path();
}

}  // namespace tv
