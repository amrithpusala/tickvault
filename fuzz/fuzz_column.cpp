// decode_ints on arbitrary bytes, with and without keys and a reference column. Anything it
// accepts must re-encode (same encoding byte) and decode back to the same values.
#include "tv/format/column.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (size < 2) {
    return 0;
  }
  // Byte 0: value count (0-255). Byte 1, bit 0: provide keys; bit 1: provide a reference.
  const std::size_t count = data[0];
  const unsigned opts = data[1];
  const std::span<const std::uint8_t> body(data + 2, size - 2);
  std::vector<std::uint8_t> keys(count);
  std::vector<std::int64_t> reference(count);
  for (std::size_t i = 0; i < count; ++i) {
    keys[i] = static_cast<std::uint8_t>(i % 3 == 0);
    reference[i] = static_cast<std::int64_t>(i) * 1'000'003 - 7;
  }
  tv::fmt::IntContext ctx;
  if ((opts & 1U) != 0) {
    ctx.keys = keys;
  }
  if ((opts & 2U) != 0) {
    ctx.reference = reference;
  }
  std::vector<std::int64_t> out;
  if (!tv::fmt::decode_ints(body, count, ctx, out)) {
    return 0;
  }
  if (out.size() != count) {
    std::abort();
  }
  const auto enc = tv::fmt::peek_encoding(body);
  if (!enc) {
    std::abort();
  }
  std::vector<std::uint8_t> again;
  tv::fmt::encode_ints(out, *enc, (body[0] & tv::fmt::kRelativeBit) != 0, ctx, again,
                       tv::fmt::peek_stream(body));
  std::vector<std::int64_t> back;
  if (!tv::fmt::decode_ints(again, count, ctx, back) || back != out) {
    std::abort();
  }
  return 0;
}
