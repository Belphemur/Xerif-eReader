#pragma once

#include <string>
#include <vector>

#include "BookReadingStats.h"
#include "FinishedBooksIndex.h"
#include "GlobalReadingStats.h"

class GfxRenderer;
class MappedInputManager;

// Touch hit band of the Achievement page's Continue button. Renderer and loop
// share this geometry so a tap always lands on the drawn control.
struct AchievementContinueButton {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;

  bool contains(const int px, const int py) const {
    return width > 0 && height > 0 && px >= x && py >= y && px < x + width && py < y + height;
  }
};

constexpr size_t FINISHED_BOOKS_ENTRIES_PER_PAGE = 4;

// Card-grid renderers for the reading-stats screens, ported from crossink's
// BookStatsView. Each function clears the screen and draws the full body; the
// caller draws the screen title and the button hints on top.
namespace BookStatsView {

AchievementContinueButton achievementContinueButtonRect(const GfxRenderer& renderer, bool showButtonHints);

void renderPerBookStatsPage(GfxRenderer& renderer, const MappedInputManager* mappedInput, const std::string& bookTitle,
                            const BookReadingStats& stats, float progressPercent, bool hasEstimatedTimeLeft,
                            uint32_t estimatedTimeLeftSeconds, bool showButtonHints);

void renderGlobalStatsPage(GfxRenderer& renderer, const MappedInputManager* mappedInput, const char* screenTitle,
                           const GlobalReadingStats& stats, bool showButtonHints);

void renderNoRtcCombinedStatsPage(const GfxRenderer& renderer, const MappedInputManager* mappedInput,
                                  const std::string& bookTitle, const BookReadingStats& bookStats,
                                  float progressPercent, bool hasEstimatedTimeLeft, uint32_t estimatedTimeLeftSeconds,
                                  const GlobalReadingStats& deviceStats, const GlobalReadingStats* allDevicesStats,
                                  bool showButtonHints);

void renderReadingRhythmPage(GfxRenderer& renderer, const MappedInputManager* mappedInput,
                             const GlobalReadingStats& stats, bool showButtonHints, bool showMoreButton);

void renderFinishedBooksPage(GfxRenderer& renderer, const MappedInputManager* mappedInput,
                             const std::vector<FinishedBookEntry>& finishedBooks, const GlobalReadingStats& globalStats,
                             size_t pageIndex, bool showButtonHints, bool showPreviousPage, bool showNextPage,
                             bool showMoreButton);

void renderEditBookDatesPage(GfxRenderer& renderer, const MappedInputManager* mappedInput, const std::string& bookTitle,
                             const BookReadingStats& stats, int selectedField, bool showButtonHints);

void renderReadingAchievementPage(GfxRenderer& renderer, const MappedInputManager* mappedInput,
                                  const std::string& bookTitle, const std::string& bookAuthor,
                                  const BookReadingStats& stats, const GlobalReadingStats& globalStats,
                                  bool showButtonHints, bool hasHandoff = false);

}  // namespace BookStatsView
