#include "tv/recorder/segment.hpp"

#include "tv/testing/rapidcheck.hpp"
#include "tv/testing/temp_dir.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace tv {
namespace {

using Bytes = std::vector<std::uint8_t>;

Bytes bytes_of(const std::string& s) {
  return {s.begin(), s.end()};
}

Bytes read_file(const std::filesystem::path& p) {
  std::ifstream in(p, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void write_file(const std::filesystem::path& p, const Bytes& b, std::size_t n) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char*>(b.data()),  // NOLINT(*-reinterpret-cast)
            static_cast<std::streamsize>(n));
}

std::vector<Bytes> sample_records() {
  return {bytes_of("alpha"), bytes_of(""), bytes_of(std::string(300, 'x')), bytes_of("omega")};
}

// Write `records` into a fresh segment at `p` and return the file bytes.
Bytes write_segment(const std::filesystem::path& p, const std::vector<Bytes>& records) {
  auto w = SegmentWriter::open(p, SegmentKind::kEvents);
  EXPECT_TRUE(w.has_value());
  for (const auto& r : records) {
    EXPECT_TRUE(w->append(r));
  }
  EXPECT_TRUE(w->close());
  return read_file(p);
}

TEST(Segment, WriteAndReadBack) {
  const testing::TempDir dir;
  const auto p = dir.path() / "a" / "b" / "00.seg";
  const auto records = sample_records();
  const Bytes file = write_segment(p, records);

  const auto scan = read_segment(p);
  ASSERT_TRUE(scan.has_value());
  EXPECT_EQ(scan->kind, SegmentKind::kEvents);
  EXPECT_EQ(scan->records, records);
  EXPECT_FALSE(scan->torn);
  EXPECT_EQ(scan->valid_bytes, file.size());
}

TEST(Segment, ReopenAppends) {
  const testing::TempDir dir;
  const auto p = dir.path() / "s.seg";
  write_segment(p, {bytes_of("one")});
  {
    auto w = SegmentWriter::open(p, SegmentKind::kEvents);
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w->recovery().records, 1U);
    EXPECT_EQ(w->recovery().truncated_bytes, 0U);
    ASSERT_TRUE(w->append(bytes_of("two")));
  }  // destructor syncs and closes
  EXPECT_EQ(read_segment(p)->records, (std::vector<Bytes>{bytes_of("one"), bytes_of("two")}));
}

// Simulate a crash at every possible byte offset: reopening must keep exactly the records that
// were fully written, truncate the rest, and accept new appends.
TEST(Segment, TornTailRecoveryAtEveryOffset) {
  const testing::TempDir dir;
  const auto records = sample_records();
  const Bytes full = write_segment(dir.path() / "full.seg", records);

  // Offsets at which each record ends.
  std::vector<std::size_t> ends;
  std::size_t off = kSegmentHeaderSize;
  for (const auto& r : records) {
    off += kRecordHeaderSize + r.size();
    ends.push_back(off);
  }
  ASSERT_EQ(off, full.size());

  for (std::size_t cut = 0; cut <= full.size(); ++cut) {
    SCOPED_TRACE("cut at " + std::to_string(cut));
    const auto p = dir.path() / ("cut-" + std::to_string(cut) + ".seg");
    write_file(p, full, cut);

    std::size_t expect_records = 0;
    std::size_t expect_size = kSegmentHeaderSize;
    for (std::size_t i = 0; i < ends.size(); ++i) {
      if (ends[i] <= cut) {
        expect_records = i + 1;
        expect_size = ends[i];
      }
    }

    auto w = SegmentWriter::open(p, SegmentKind::kEvents);
    ASSERT_TRUE(w.has_value());
    EXPECT_EQ(w->recovery().records, expect_records);
    EXPECT_EQ(w->recovery().valid_bytes, expect_size);
    EXPECT_EQ(std::filesystem::file_size(p), expect_size);
    ASSERT_TRUE(w->append(bytes_of("after-crash")));
    ASSERT_TRUE(w->close());

    std::vector<Bytes> expected(records.begin(),
                                records.begin() + static_cast<std::ptrdiff_t>(expect_records));
    expected.push_back(bytes_of("after-crash"));
    const auto scan = read_segment(p);
    ASSERT_TRUE(scan.has_value());
    EXPECT_EQ(scan->records, expected);
    EXPECT_FALSE(scan->torn);
  }
}

TEST(Segment, CorruptRecordTruncatesFromThere) {
  const testing::TempDir dir;
  const auto p = dir.path() / "c.seg";
  Bytes file = write_segment(p, sample_records());
  // Flip a payload byte of the third record ("xxx..."): it and everything after it go.
  const std::size_t third = kSegmentHeaderSize + (kRecordHeaderSize + 5) + kRecordHeaderSize;
  file[third + kRecordHeaderSize + 10] ^= 0xFFU;
  write_file(p, file, file.size());

  const auto scan = read_segment(p);
  ASSERT_TRUE(scan.has_value());
  EXPECT_TRUE(scan->torn);
  EXPECT_EQ(scan->records.size(), 2U);

  auto w = SegmentWriter::open(p, SegmentKind::kEvents);
  ASSERT_TRUE(w.has_value());
  EXPECT_EQ(w->recovery().records, 2U);
  EXPECT_GT(w->recovery().truncated_bytes, 0U);
}

TEST(Segment, ImplausibleLengthIsTorn) {
  const testing::TempDir dir;
  const auto p = dir.path() / "l.seg";
  Bytes file = write_segment(p, {bytes_of("ok")});
  // Append a record header claiming a huge payload.
  const Bytes huge_header = {0xFF, 0xFF, 0xFF, 0x7F, 0, 0, 0, 0};
  file.insert(file.end(), huge_header.begin(), huge_header.end());
  write_file(p, file, file.size());
  auto w = SegmentWriter::open(p, SegmentKind::kEvents);
  ASSERT_TRUE(w.has_value());
  EXPECT_EQ(w->recovery().records, 1U);
  EXPECT_EQ(w->recovery().truncated_bytes, 8U);
}

TEST(Segment, RejectsForeignOrMismatchedFiles) {
  const testing::TempDir dir;
  const auto foreign = dir.path() / "foreign.seg";
  write_file(foreign, bytes_of("this is not a segment file"), 26);
  EXPECT_EQ(SegmentWriter::open(foreign, SegmentKind::kEvents).error().kind,
            IoError::Kind::kBadHeader);

  const auto raw = dir.path() / "raw.seg";
  ASSERT_TRUE(SegmentWriter::open(raw, SegmentKind::kRaw)->close());
  EXPECT_EQ(SegmentWriter::open(raw, SegmentKind::kEvents).error().kind, IoError::Kind::kBadHeader);
}

TEST(Segment, ClosedWriterRefusesAppends) {
  const testing::TempDir dir;
  auto w = SegmentWriter::open(dir.path() / "x.seg", SegmentKind::kRaw);
  ASSERT_TRUE(w.has_value());
  ASSERT_TRUE(w->close());
  ASSERT_TRUE(w->close());
  EXPECT_EQ(w->append(bytes_of("late")).error().kind, IoError::Kind::kClosed);
}

RC_GTEST_PROP(SegmentProp, RoundTrip, (const std::vector<std::vector<std::uint8_t>>& records)) {
  const testing::TempDir dir;
  const auto p = dir.path() / "p.seg";
  {
    auto w = SegmentWriter::open(p, SegmentKind::kRaw);
    RC_ASSERT(w.has_value());
    for (const auto& r : records) {
      RC_ASSERT(w->append(r).has_value());
    }
  }
  const auto scan = read_segment(p);
  RC_ASSERT(scan.has_value());
  RC_ASSERT(scan->records == records);
  RC_ASSERT(!scan->torn);
}

}  // namespace
}  // namespace tv
