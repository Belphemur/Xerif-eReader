#include <HalStorage.h>
#include <XtcParser.h>
#include <gtest/gtest.h>

#include <cstring>
#include <limits>
#include <utility>
#include <vector>

using namespace xtc;

namespace {

constexpr const char* kPath = "/book.xtc";
constexpr uint16_t kSide = 8;
constexpr uint8_t kFill = 0x55;

// 1-bit pages are row-major ((w+7)/8 * h); 2-bit pages are two column-major planes (w * ceil(h/8) * 2).
uint32_t payloadSize(uint32_t pageMagic) { return pageMagic == XTH_MAGIC ? kSide * ((kSide + 7) / 8) * 2 : 8; }

// One-page book: header, one page table entry, one page.
std::vector<uint8_t> buildBook(uint32_t containerMagic, uint32_t pageMagic) {
  XtcHeader header{};
  header.magic = containerMagic;
  header.versionMajor = 1;
  header.pageCount = 1;
  header.pageTableOffset = sizeof(XtcHeader);
  header.dataOffset = sizeof(XtcHeader) + sizeof(PageTableEntry);

  XtgPageHeader page{};
  page.magic = pageMagic;
  page.width = kSide;
  page.height = kSide;
  page.dataSize = payloadSize(pageMagic);

  PageTableEntry entry{header.dataOffset, static_cast<uint32_t>(sizeof(XtgPageHeader) + page.dataSize), kSide, kSide};

  std::vector<uint8_t> bytes(header.dataOffset + sizeof(XtgPageHeader) + page.dataSize, kFill);
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + header.pageTableOffset, &entry, sizeof(entry));
  std::memcpy(bytes.data() + header.dataOffset, &page, sizeof(page));
  return bytes;
}

PageTableEntry* firstEntry(std::vector<uint8_t>& bytes) {
  return reinterpret_cast<PageTableEntry*>(bytes.data() + sizeof(XtcHeader));
}

struct DepthCase {
  const char* name;
  uint32_t containerMagic;
  uint32_t pageMagic;
  uint8_t expectedDepth;
};

class XtcParserDepth : public ::testing::TestWithParam<DepthCase> {};

// Matching files keep working, and mismatched ones (xtctool writes "XTC\0" around
// "XTH\0" pages) follow the bit depth of their pages.
TEST_P(XtcParserDepth, BitDepthFollowsPagesAndPageLoads) {
  const DepthCase& c = GetParam();
  Storage.setFile(kPath, buildBook(c.containerMagic, c.pageMagic));

  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  EXPECT_EQ(parser.getBitDepth(), c.expectedDepth);

  PageInfo info{};
  ASSERT_TRUE(parser.getPageInfo(0, info));
  EXPECT_EQ(info.bitDepth, c.expectedDepth);

  const size_t expected = payloadSize(c.pageMagic);
  uint8_t buffer[64]{};
  ASSERT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), expected);
  for (size_t i = 0; i < expected; i++) EXPECT_EQ(buffer[i], kFill) << "byte " << i;

  EXPECT_EQ(parser.loadPage(0, buffer, expected - 1), 0u);
  EXPECT_EQ(parser.getLastError(), XtcError::MEMORY_ERROR);

  size_t streamed = 0;
  const XtcError status = parser.loadPageStreaming(
      0,
      [&](const uint8_t* data, size_t size, size_t offset) {
        EXPECT_EQ(offset, streamed);
        for (size_t i = 0; i < size; i++) EXPECT_EQ(data[i], kFill);
        streamed += size;
      },
      3);
  EXPECT_EQ(status, XtcError::OK);
  EXPECT_EQ(streamed, expected);
}

INSTANTIATE_TEST_SUITE_P(Containers, XtcParserDepth,
                         ::testing::Values(DepthCase{"XtcWithXtgPages", XTC_MAGIC, XTG_MAGIC, 1},
                                           DepthCase{"XtchWithXthPages", XTCH_MAGIC, XTH_MAGIC, 2},
                                           DepthCase{"XtcWithXthPages", XTC_MAGIC, XTH_MAGIC, 2},
                                           DepthCase{"XtchWithXtgPages", XTCH_MAGIC, XTG_MAGIC, 1}),
                         [](const ::testing::TestParamInfo<DepthCase>& info) { return info.param.name; });

// An unknown first-page magic does not override the container; the page is still rejected.
TEST(XtcParser, UnknownPageMagicKeepsContainerDepth) {
  for (const uint32_t container : {XTC_MAGIC, XTCH_MAGIC}) {
    Storage.setFile(kPath, buildBook(container, 0x12345678));
    XtcParser parser;
    ASSERT_EQ(parser.open(kPath), XtcError::OK);
    EXPECT_EQ(parser.getBitDepth(), container == XTCH_MAGIC ? 2 : 1);
    uint8_t buffer[64]{};
    EXPECT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), 0u);
    EXPECT_EQ(parser.getLastError(), XtcError::INVALID_MAGIC);
  }
}

// A first-page offset beyond the file (including one that would overflow offset + 4)
// is ignored by the probe: open still succeeds with the container depth, the page fails.
TEST(XtcParser, OutOfRangeFirstPageOffsetKeepsContainerDepth) {
  for (const uint64_t offset : {uint64_t{1} << 40, std::numeric_limits<uint64_t>::max() - 1}) {
    auto bytes = buildBook(XTC_MAGIC, XTH_MAGIC);
    firstEntry(bytes)->dataOffset = offset;
    Storage.setFile(kPath, std::move(bytes));
    XtcParser parser;
    ASSERT_EQ(parser.open(kPath), XtcError::OK);
    EXPECT_EQ(parser.getBitDepth(), 1);
    uint8_t buffer[64]{};
    EXPECT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), 0u);
  }
}

// A first page cut off inside its magic is ignored the same way.
TEST(XtcParser, TruncatedFirstPageKeepsContainerDepth) {
  auto bytes = buildBook(XTC_MAGIC, XTH_MAGIC);
  bytes.resize(sizeof(XtcHeader) + sizeof(PageTableEntry) + 2);
  Storage.setFile(kPath, std::move(bytes));
  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  EXPECT_EQ(parser.getBitDepth(), 1);
  uint8_t buffer[64]{};
  EXPECT_EQ(parser.loadPage(0, buffer, sizeof(buffer)), 0u);
}

// Four pages with caller-supplied 1-based chapter ranges. Records sit between
// the header and the page table, matching the on-disk 96-byte layout.
std::vector<uint8_t> buildChapteredBook(const std::vector<std::pair<uint16_t, uint16_t>>& ranges) {
  constexpr uint32_t kPageCount = 4;
  const size_t kChapterCount = ranges.size();
  constexpr size_t kChapterSize = 96;
  XtcHeader header{};
  header.magic = XTC_MAGIC;
  header.versionMajor = 1;
  header.pageCount = kPageCount;
  header.hasChapters = 1;
  header.chapterOffset = sizeof(XtcHeader);
  header.pageTableOffset = header.chapterOffset + kChapterCount * kChapterSize;
  header.dataOffset = header.pageTableOffset + kPageCount * sizeof(PageTableEntry);

  XtgPageHeader page{};
  page.magic = XTG_MAGIC;
  page.width = kSide;
  page.height = kSide;
  page.dataSize = payloadSize(XTG_MAGIC);
  std::vector<uint8_t> bytes(header.dataOffset + sizeof(XtgPageHeader) + page.dataSize, kFill);
  std::memcpy(bytes.data(), &header, sizeof(header));
  std::memcpy(bytes.data() + header.dataOffset, &page, sizeof(page));
  const PageTableEntry entry{header.dataOffset, static_cast<uint32_t>(sizeof(XtgPageHeader) + page.dataSize), kSide,
                             kSide};
  for (uint32_t i = 0; i < kPageCount; ++i) {
    std::memcpy(bytes.data() + header.pageTableOffset + i * sizeof(entry), &entry, sizeof(entry));
  }
  for (size_t i = 0; i < kChapterCount; ++i) {
    uint8_t* record = bytes.data() + header.chapterOffset + i * kChapterSize;
    std::memset(record, 0, kChapterSize);
    record[0] = static_cast<uint8_t>('C' + i);
    std::memcpy(record + 0x50, &ranges[i].first, sizeof(uint16_t));
    std::memcpy(record + 0x52, &ranges[i].second, sizeof(uint16_t));
  }
  return bytes;
}

TEST(XtcParser, ChapterBoundaryProbeAvoidsFullChapterTable) {
  Storage.setFile(kPath, buildChapteredBook({{1, 1}, {2, 3}, {4, 4}}));
  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  ASSERT_TRUE(parser.hasChapters());

  EXPECT_FALSE(parser.isInLastTwoChapters(0));
  EXPECT_TRUE(parser.isInLastTwoChapters(1));  // second-to-last chapter starts here
  EXPECT_TRUE(parser.isInLastTwoChapters(3));

  // The chapter UI still gets names when it asks for them.
  EXPECT_EQ(parser.getChapters().size(), 3u);
  EXPECT_EQ(parser.getChapters()[0].name, "C");
}

TEST(XtcParser, SingleChapterBookUsesProgressFallback) {
  Storage.setFile(kPath, buildChapteredBook({{1, 4}}));
  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  ASSERT_TRUE(parser.hasChapters());
  EXPECT_FALSE(parser.hasLateChapterMetadata());
  EXPECT_FALSE(parser.isInLastTwoChapters(3));
}

TEST(XtcParser, TwoChapterBookUsesProgressFallback) {
  // With two chapters the second-to-last one starts on page 0, so the late
  // band would fire on the first forward page turn. Fall back to 1% instead.
  Storage.setFile(kPath, buildChapteredBook({{1, 2}, {3, 4}}));
  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  ASSERT_TRUE(parser.hasChapters());
  EXPECT_FALSE(parser.hasLateChapterMetadata());
  EXPECT_FALSE(parser.isInLastTwoChapters(0));
  EXPECT_FALSE(parser.isInLastTwoChapters(1));
}

TEST(XtcParser, NulFirstNameByteTerminatesBoundaryProbe) {
  for (const bool trailingGarbage : {false, true}) {
    auto bytes = buildChapteredBook({{1, 4}, {0, 0}});
    uint8_t* terminator = bytes.data() + sizeof(XtcHeader) + 96;
    std::memset(terminator, 0, 96);
    if (trailingGarbage) terminator[7] = 'X';
    Storage.setFile(kPath, std::move(bytes));
    XtcParser parser;
    ASSERT_EQ(parser.open(kPath), XtcError::OK);
    ASSERT_TRUE(parser.hasChapters());
    EXPECT_FALSE(parser.hasLateChapterMetadata());
  }
}

TEST(XtcParser, BoundaryProbeClosesFileOnEarlyReturn) {
  auto bytes = buildChapteredBook({{1, 4}});
  XtcHeader header{};
  std::memcpy(&header, bytes.data(), sizeof(header));
  header.chapterOffset = 0;  // chapter flag is set, but there is no chapter area
  std::memcpy(bytes.data(), &header, sizeof(header));
  Storage.setFile(kPath, std::move(bytes));
  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  Storage.openCalls = 0;
  EXPECT_FALSE(parser.hasLateChapterMetadata());
  // The zero-offset probe reopens the source once; a later page-table read
  // must reopen it again because the probe released the handle.
  EXPECT_EQ(Storage.openCalls, 1u);
  PageInfo info{};
  EXPECT_TRUE(parser.getPageInfo(0, info));
  EXPECT_EQ(Storage.openCalls, 2u);
}

TEST(XtcParser, OversizedChapterAreaStaysBounded) {
  constexpr size_t kChapterSize = 96;
  const size_t records = XtcParser::kMaxChapterProbeRecords + 20;
  XtcHeader header{};
  header.magic = XTC_MAGIC;
  header.versionMajor = 1;
  header.pageCount = 4;
  header.hasChapters = 1;
  header.chapterOffset = sizeof(XtcHeader);
  header.pageTableOffset = header.chapterOffset + records * kChapterSize;
  header.dataOffset = header.pageTableOffset + 4 * sizeof(PageTableEntry);
  std::vector<uint8_t> bytes(header.dataOffset + 16, 0);
  std::memcpy(bytes.data(), &header, sizeof(header));
  for (size_t i = 0; i < records; ++i) {
    uint8_t* record = bytes.data() + header.chapterOffset + i * kChapterSize;
    record[0] = 'C';
    const uint16_t start = 1;
    std::memcpy(record + 0x50, &start, sizeof(start));
    std::memcpy(record + 0x52, &start, sizeof(start));
  }
  Storage.setFile(kPath, std::move(bytes));
  XtcParser parser;
  ASSERT_EQ(parser.open(kPath), XtcError::OK);
  HalFile::readCalls = 0;
  EXPECT_FALSE(parser.hasLateChapterMetadata());
  // chapterRecordArea reads two header fields; the probe reads at most its
  // record cap instead of the whole oversized gap.
  EXPECT_LE(HalFile::readCalls, XtcParser::kMaxChapterProbeRecords + 2);
}

}  // namespace
