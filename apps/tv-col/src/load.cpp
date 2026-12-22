#include "load.hpp"

#include "tv/core/codec.hpp"
#include "tv/format/file.hpp"
#include "tv/recorder/segment.hpp"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <system_error>
#include <vector>

namespace tv::col {
namespace {

std::expected<Loaded, std::string> load_segment(const std::filesystem::path& p) {
  const auto scan = read_segment(p);
  if (!scan) {
    return std::unexpected(scan.error().message());
  }
  if (scan->kind != SegmentKind::kEvents) {
    return std::unexpected("not an events segment");
  }
  Loaded out;
  out.torn = scan->torn;
  out.events.reserve(scan->records.size());
  for (const auto& rec : scan->records) {
    auto ev = decode(rec);
    if (!ev) {
      return std::unexpected("record " + std::to_string(out.events.size()) + ": " +
                             std::string(to_string(ev.error())));
    }
    out.events.push_back(*ev);
  }
  return out;
}

// Stream-decompress `in` into a temporary .seg, then read it with the recorder's own reader.
std::expected<Loaded, std::string> load_compressed_segment(const std::filesystem::path& p) {
  std::random_device rd;
  const auto tmp = std::filesystem::temp_directory_path() /
                   ("tv-col-" + std::to_string(rd()) + "-" + p.stem().string());
  {
    std::ifstream in(p, std::ios::binary);
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!in || !out) {
      return std::unexpected("cannot open " + p.string() + " or " + tmp.string());
    }
    const std::unique_ptr<ZSTD_DStream, decltype(&ZSTD_freeDStream)> ds(ZSTD_createDStream(),
                                                                        ZSTD_freeDStream);
    std::vector<char> ibuf(ZSTD_DStreamInSize());
    std::vector<char> obuf(ZSTD_DStreamOutSize());
    std::size_t last = 0;
    while (in) {
      in.read(ibuf.data(), static_cast<std::streamsize>(ibuf.size()));
      const auto got = static_cast<std::size_t>(in.gcount());
      ZSTD_inBuffer ib{ibuf.data(), got, 0};
      while (ib.pos < ib.size) {
        ZSTD_outBuffer ob{obuf.data(), obuf.size(), 0};
        last = ZSTD_decompressStream(ds.get(), &ob, &ib);
        if (ZSTD_isError(last) != 0U) {
          std::error_code ec;
          std::filesystem::remove(tmp, ec);
          return std::unexpected(std::string("zstd: ") + ZSTD_getErrorName(last));
        }
        out.write(obuf.data(), static_cast<std::streamsize>(ob.pos));
      }
    }
    if (last != 0) {
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      return std::unexpected("zstd: truncated frame");
    }
  }
  auto loaded = load_segment(tmp);
  std::error_code ec;
  std::filesystem::remove(tmp, ec);
  return loaded;
}

std::expected<Loaded, std::string> load_columnar(const std::filesystem::path& p) {
  auto r = fmt::Reader::open(p);
  if (!r) {
    return std::unexpected(r.error().message());
  }
  Loaded out;
  out.events.reserve(r->event_count());
  for (std::size_t g = 0; g < r->groups().size(); ++g) {
    if (auto e = r->read_events(g, out.events); !e) {
      return std::unexpected("group " + std::to_string(g) + ": " + e.error().message());
    }
  }
  return out;
}

}  // namespace

InputKind input_kind(const std::filesystem::path& p) {
  const std::string s = p.filename().string();
  if (s.ends_with(".seg")) {
    return InputKind::kSegment;
  }
  if (s.ends_with(".seg.zst")) {
    return InputKind::kCompressedSegment;
  }
  if (s.ends_with(fmt::kFileExtension)) {
    return InputKind::kColumnar;
  }
  return InputKind::kOther;
}

std::expected<Loaded, std::string> load_events(const std::filesystem::path& p) {
  std::expected<Loaded, std::string> out = std::unexpected("unknown file type");
  switch (input_kind(p)) {
    case InputKind::kSegment:
      out = load_segment(p);
      break;
    case InputKind::kCompressedSegment:
      out = load_compressed_segment(p);
      break;
    case InputKind::kColumnar:
      out = load_columnar(p);
      break;
    case InputKind::kOther:
      break;
  }
  if (out) {
    std::error_code ec;
    out->source_bytes = std::filesystem::file_size(p, ec);
  }
  return out;
}

std::vector<std::filesystem::path> expand_inputs(const std::vector<std::filesystem::path>& in) {
  std::vector<std::filesystem::path> out;
  for (const auto& p : in) {
    std::error_code ec;
    if (std::filesystem::is_directory(p, ec)) {
      std::vector<std::filesystem::path> found;
      for (const auto& e : std::filesystem::recursive_directory_iterator(p, ec)) {
        if (e.is_regular_file() && input_kind(e.path()) != InputKind::kOther) {
          found.push_back(e.path());
        }
      }
      std::ranges::sort(found);
      out.insert(out.end(), found.begin(), found.end());
    } else {
      out.push_back(p);
    }
  }
  return out;
}

std::filesystem::path columnar_path(const std::filesystem::path& out_dir,
                                    const std::filesystem::path& in) {
  const std::vector<std::filesystem::path> parts(in.begin(), in.end());
  std::filesystem::path rel;
  const std::size_t from = parts.size() >= 4 ? parts.size() - 4 : 0;
  for (std::size_t i = from; i < parts.size(); ++i) {
    rel /= parts[i];
  }
  std::string name = rel.filename().string();
  name = name.substr(0, name.find('.'));
  return out_dir / rel.parent_path() / (name + std::string(fmt::kFileExtension));
}

}  // namespace tv::col
