#pragma once

#include <cstdint>
#include <optional>

// Position within the current chapter for reader chrome (menu header, go-to
// percent, progress sync). The section is released while child screens are
// up, so EpubReaderActivity::chapterPosition() falls back to the values cached
// before that reset; this type only carries the numbers and their display
// rules, so the cached position renders exactly like the live one.
struct ChapterPosition {
  int pageIndex = 0;   // 0-based page within the chapter
  int totalPages = 0;  // best-known chapter page count, 0 while unknown

  // 1-based page number as shown to the reader.
  constexpr int displayPage() const { return pageIndex + 1; }
  constexpr bool hasTotal() const { return totalPages > 0; }
  // Fraction of the chapter read, 0 while the total is unknown.
  constexpr float chapterFraction() const {
    return hasTotal() ? static_cast<float>(pageIndex) / static_cast<float>(totalPages) : 0.0f;
  }
};

// Toolbar chapter-scrub landing edge: backwards into a chapter starts at its
// end, forwards at its start. `fromEnd` selects the TTF LastPage target; the
// page index is the classic path's non-blocking answer from an on-disk count.
namespace chapter_boundary {
struct Landing {
  bool fromEnd = false;
  int pageIndex = 0;
};

inline Landing previousChapterLanding(const int currentPageIndex,
                                      const std::optional<uint16_t>& cachedTargetPageCount) {
  if (currentPageIndex > 0) return {false, 0};
  if (cachedTargetPageCount && *cachedTargetPageCount > 0) return {true, *cachedTargetPageCount - 1};
  return {true, 0};
}

constexpr int nextChapterLanding() { return 0; }
}  // namespace chapter_boundary
