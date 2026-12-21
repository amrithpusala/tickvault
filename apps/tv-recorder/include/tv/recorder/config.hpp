// Recorder configuration (TOML). Every field has a default; with no file the recorder records
// the six Phase 1 feeds into ./data and serves metrics on :9100.
#pragma once

#include "tv/recorder/storage_service.hpp"
#include "tv/recorder/venue.hpp"

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace tv {

struct RecorderConfig {
  StorageConfig storage;
  std::string metrics_listen = "0.0.0.0:9100";
  // PEM bundle of trusted CAs. Empty: search the usual system locations.
  std::filesystem::path ca_file;
  std::string log_level = "info";
  std::vector<FeedConfig> feeds;
};

RecorderConfig default_config();

// Parse a TOML config. Missing keys keep their defaults; a [[feeds]] array replaces the
// default feed list.
std::expected<RecorderConfig, std::string> parse_config(std::string_view toml_text);
std::expected<RecorderConfig, std::string> load_config(const std::filesystem::path& path);

// First CA bundle that exists among well-known system paths (Debian/Ubuntu, RHEL/Oracle Linux,
// macOS), or nullopt.
std::optional<std::filesystem::path> find_system_ca_bundle();

}  // namespace tv
