// One logical stream (kind x exchange x symbol) written to hourly segment files:
//   <root>/<kind>/<exchange>/<symbol>/<YYYY-MM-DD>/<HH>.seg   (UTC)
#pragma once

#include "tv/core/event.hpp"
#include "tv/recorder/segment.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>

namespace tv {

std::filesystem::path segment_path(const std::filesystem::path& root, SegmentKind kind,
                                   Exchange exchange, const Symbol& symbol, std::int64_t ts_ns);

class RotatingWriter {
 public:
  // Called after each segment is opened, with what recovery found.
  using OnOpen = std::function<void(const std::filesystem::path&, const RecoveryInfo&)>;

  RotatingWriter(std::filesystem::path root, SegmentKind kind, Exchange exchange, Symbol symbol,
                 OnOpen on_open = {});

  // Append one record to the segment for the hour containing now_ns, rotating if needed.
  std::expected<void, IoError> append(std::int64_t now_ns, std::span<const std::uint8_t> payload);
  std::expected<void, IoError> flush();
  std::expected<void, IoError> sync();
  std::expected<void, IoError> close();

  [[nodiscard]] std::optional<std::filesystem::path> current_path() const;

 private:
  std::filesystem::path root_;
  SegmentKind kind_;
  Exchange exchange_;
  Symbol symbol_;
  OnOpen on_open_;
  std::int64_t hour_ = 0;
  std::optional<SegmentWriter> current_;
};

}  // namespace tv
