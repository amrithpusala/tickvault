// The segment and .tvc readers take a path, so file-based targets write each input to a
// per-process scratch file first.
#pragma once

#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace tv::fuzz {

inline const std::filesystem::path& scratch_path(const char* ext) {
  static const std::filesystem::path p = [ext] {
    const char* dir = std::getenv("TMPDIR");
    return std::filesystem::path(dir != nullptr ? dir : "/tmp") /
           ("tv-fuzz-" + std::to_string(::getpid()) + ext);
  }();
  return p;
}

inline const std::filesystem::path& write_scratch(const std::uint8_t* data, std::size_t size,
                                                  const char* ext) {
  const auto& p = scratch_path(ext);
  std::ofstream o(p, std::ios::binary | std::ios::trunc);
  o.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
  return p;
}

}  // namespace tv::fuzz
