// tv::decode on arbitrary bytes. Anything it accepts must re-encode to the same bytes and
// decode to the same event.
#include "tv/core/codec.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  const std::span<const std::uint8_t> in(data, size);
  const auto ev = tv::decode(in);
  if (!ev) {
    return 0;
  }
  std::vector<std::uint8_t> again;
  tv::encode(*ev, again);
  if (!std::equal(again.begin(), again.end(), in.begin(), in.end())) {
    std::abort();  // decode accepted a non-canonical encoding
  }
  const auto ev2 = tv::decode(again);
  if (!ev2 || !(*ev2 == *ev)) {
    std::abort();
  }
  return 0;
}
