// Load the events of a recorded file, whatever its format.
#pragma once

#include "tv/core/event.hpp"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace tv::col {

struct Loaded {
  std::vector<BookEvent> events;
  std::uint64_t source_bytes = 0;  // size of the file as stored
  bool torn = false;               // a .seg had a torn tail (intact records were kept)
};

enum class InputKind : std::uint8_t { kSegment, kCompressedSegment, kColumnar, kOther };

InputKind input_kind(const std::filesystem::path& p);

// .seg (events), .seg.zst (zstd of a whole .seg, as tv-retention writes) or .tvc.
std::expected<Loaded, std::string> load_events(const std::filesystem::path& p);

// Expand directories into the event files under them (sorted); files pass through.
std::vector<std::filesystem::path> expand_inputs(const std::vector<std::filesystem::path>& in);

// Where convert writes `in`: out_dir/<exchange>/<symbol>/<date>/<HH>.tvc, from the last four
// components of a recorder path.
std::filesystem::path columnar_path(const std::filesystem::path& out_dir,
                                    const std::filesystem::path& in);

}  // namespace tv::col
