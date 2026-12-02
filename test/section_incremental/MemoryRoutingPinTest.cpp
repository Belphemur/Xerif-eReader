#include <Epub/Page.h>
#include <Epub/parsers/ChapterHtmlSlimParser.h>
#include <Memory.h>
#include <Section.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

// Section grants this access class the private LUT types so the allocator
// contract can be pinned without widening the public API.
class SectionLutTestAccess {
 public:
  using Lut = Section::Lut;
  using LutAllocator = Section::LutAllocator;
  using Entry = Section::PageLutEntry;
  using LutStorage = Section::LutStorage;
  static constexpr size_t kMaxLutPages = Section::kMaxLutPages;
  static constexpr size_t kLutArenaBytes = Section::kLutArenaBytes;
  static constexpr size_t kLutSegmentBytes = Section::kLutSegmentBytes;
  static constexpr size_t kLutSegmentCount = Section::kLutSegmentCount;
  static_assert(std::is_empty_v<Section::BuildDeleter>);

  static PoolArena makeArena(const LutStorage& blocks) { return Section::makeLutArena(blocks); }
  static Section::BuildPtr makeBuild(Section::LutFactory factory) { return Section::makeBuild(factory); }
};

static_assert(std::is_same_v<SectionLutTestAccess::Lut::allocator_type, SectionLutTestAccess::LutAllocator>);
static_assert(SectionLutTestAccess::kMaxLutPages == 1024);

namespace {

PoolBytes failLutReserve(size_t) { return nullptr; }

}  // namespace

TEST(SectionBoundedLut, ReservedArenaCoversTheWholePageCap) {
  SectionLutTestAccess::LutStorage blocks;
  for (auto& block : blocks) {
    block = poolMakeBytes(SectionLutTestAccess::kLutSegmentBytes);
    ASSERT_NE(block, nullptr);
  }
  PoolArena arena = SectionLutTestAccess::makeArena(blocks);
  SectionLutTestAccess::Lut lut{SectionLutTestAccess::LutAllocator{&arena}};

  for (size_t i = 0; i < SectionLutTestAccess::kMaxLutPages; ++i) {
    lut.push_back({static_cast<uint32_t>(i), 0, 0, static_cast<uint32_t>(i)});
  }

  EXPECT_EQ(lut.size(), SectionLutTestAccess::kMaxLutPages);
  EXPECT_EQ(arena.failures, 0u);
  EXPECT_LT(arena.usedBytes(), arena.capacityBytes());
  EXPECT_EQ(SectionLutTestAccess::kLutSegmentCount * SectionLutTestAccess::kLutSegmentBytes,
            SectionLutTestAccess::kLutArenaBytes);
}

TEST(SectionBoundedLut, AllocationPastTheArenaReturnsNull) {
  constexpr size_t kArenaBytes = 256;
  PoolBytes storage = poolMakeBytes(kArenaBytes);
  ASSERT_NE(storage, nullptr);
  PoolArena arena;
  arena.addBlock(storage.get(), kArenaBytes);
  BoundedPoolAllocator<uint32_t> allocator{&arena};

  EXPECT_NE(allocator.allocate(32), nullptr);
  EXPECT_EQ(allocator.allocate(64), nullptr);
  EXPECT_GT(arena.failures, 0u);
}

TEST(SectionBoundedLut, ExhaustedReserveFailsBuildWithoutConstructingTheDeque) {
  EXPECT_EQ(SectionLutTestAccess::makeBuild(&failLutReserve), nullptr);
}
