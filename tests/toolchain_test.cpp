// Smoke test for the toolchain: C++23 library features and the vcpkg dependencies link.

#include "tv/testing/rapidcheck.hpp"

#include <crc32c/crc32c.h>
#include <gtest/gtest.h>
#include <simdjson.h>
#include <zstd.h>

#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::expected<int, std::string> parse_positive(int v) {
  if (v <= 0) {
    return std::unexpected("not positive");
  }
  return v;
}

TEST(Toolchain, StdExpected) {
  EXPECT_EQ(parse_positive(3).value_or(0), 3);
  EXPECT_FALSE(parse_positive(-1).has_value());
}

TEST(Toolchain, Simdjson) {
  simdjson::ondemand::parser parser;
  const simdjson::padded_string json(std::string_view{R"({"a":"45285.2"})"});
  simdjson::ondemand::document doc;
  ASSERT_EQ(parser.iterate(json).get(doc), simdjson::SUCCESS);
  std::string_view a;
  ASSERT_EQ(doc["a"].get_string().get(a), simdjson::SUCCESS);
  EXPECT_EQ(a, "45285.2");
}

TEST(Toolchain, Crc32cKnownVector) {
  // RFC 3720 test vector: CRC32C("123456789") == 0xE3069283.
  EXPECT_EQ(crc32c::Crc32c(std::string_view{"123456789"}), 0xE3069283U);
}

RC_GTEST_PROP(Toolchain, ZstdRoundTrip, (const std::vector<char>& input)) {
  std::vector<char> compressed(ZSTD_compressBound(input.size()));
  const size_t n =
      ZSTD_compress(compressed.data(), compressed.size(), input.data(), input.size(), 3);
  RC_ASSERT(ZSTD_isError(n) == 0U);
  std::vector<char> out(input.size());
  const size_t m = ZSTD_decompress(out.data(), out.size(), compressed.data(), n);
  RC_ASSERT(ZSTD_isError(m) == 0U);
  RC_ASSERT(m == input.size());
  RC_ASSERT(out == input);
}

}  // namespace
