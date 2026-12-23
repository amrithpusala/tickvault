// tv::read_segment on arbitrary file contents: never crashes, and what it reports is
// consistent with the file (every record it keeps fits before valid_bytes).
#include "temp_file.hpp"
#include "tv/recorder/segment.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const auto& p = tv::fuzz::write_scratch(data, size, ".seg");
  const auto r = tv::read_segment(p);
  if (!r) {
    return 0;
  }
  if (r->valid_bytes > size || (!r->torn && r->valid_bytes != size)) {
    std::abort();
  }
  std::uint64_t bytes = tv::kSegmentHeaderSize;
  for (const auto& rec : r->records) {
    bytes += tv::kRecordHeaderSize + rec.size();
  }
  if (bytes != r->valid_bytes) {
    std::abort();
  }
  return 0;
}
