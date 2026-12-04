#pragma once

#include <array>
#include <cstdint>
#include <set>
#include <string>

#include "ReadingStatsUtils.h"

// Sentinel for an unknown last-read progress percentage (v6 byte 108).
constexpr uint8_t UNKNOWN_BOOK_PROGRESS_PERCENT = 0xFF;

// Per-book reading statistics, persisted to <cachePath>/stats_v8.bin (135-byte
// versioned record inside the book's cache dir; see
// docs/design/reading-stats-binary-files.md). The record's lifetime matches the
// cache dir exactly: created with it, deleted with it, and moved with it on
// move-to-/read — no key migration or orphan cleanup needed.
struct BookReadingStats {
  uint16_t sessionCount = 0;
  uint32_t totalReadingSeconds = 0;
  uint32_t totalPagesTurned = 0;
  bool isCompleted = false;
  // Bytes 12-15 of the on-disk v5 record held a legacy
  // {avgSecondsPerForwardPage, paceSampleCount} pair. The v6 layout marks
  // those bytes reserved (0): reading speed is now sourced exclusively from
  // the WPM window below, and the legacy fields are no longer persisted in
  // the in-memory struct.
  uint32_t estimatedTimeLeftSeconds = 0;
  bool startDateManual = false;
  bool finishedDateManual = false;
  ReadingStatsDate startDate;
  ReadingStatsDate finishedDate;
  std::array<uint32_t, READING_TIME_BUCKET_COUNT> timeOfDaySeconds{};
  std::array<uint32_t, READING_DAY_OF_WEEK_COUNT> dayOfWeekSeconds{};
  // Rolling reading-speed window in words per minute (v6 fields).
  WpmWindow wpm;
  // Rolling session-duration window in seconds, trimmed mean (v7 fields).
  SessionWindow sessionWindow;
  // Last known book progress as a percentage (v6 byte 108): 0-100, or
  // UNKNOWN_BOOK_PROGRESS_PERCENT when no valid snapshot exists yet.
  uint8_t lastBookProgressPercent = UNKNOWN_BOOK_PROGRESS_PERCENT;
  // Completion-flow state (v8 byte 134). Pending is set when completion is
  // first recorded and consumed by the achievement screen; dismissed is the
  // no-repeat latch for a declined 100% exit prompt. The two finish-reading
  // latches (Amendment 2/ADR-7) are independent per band: a 5% dismissal does
  // not silence the last-chapters prompt. Both clear only on a completion-
  // state change; neither has a forward-page-turn reset.
  bool completionAchievementPending = false;
  bool completionPromptDismissedAtHundred = false;
  bool finishPromptDismissedFive = false;
  bool finishPromptDismissedLate = false;

  static BookReadingStats load(const std::string& cachePath);
  void save(const std::string& cachePath) const;
  static bool remove(const std::string& cachePath);

  void recordForwardPageRead(uint32_t seconds, uint16_t wordsOnPage);
  void recordReadingSpan(const ReadingStatsDateTime& localStart, uint32_t seconds);
  void recordSession(uint32_t seconds);
  // Zeros the WPM and session-duration windows; sessions, totals, dates,
  // buckets and the legacy seconds-per-page average survive.
  void clearWpmStats();
  static void formatDuration(uint32_t seconds, char* buf, size_t len);

 private:
  // Paths whose on-disk records were written by a newer firmware: saves for
  // those paths are refused until the record is removed, so this build can
  // never clobber future-format data. Other books remain saveable.
  static std::set<std::string> s_blockDestructiveSavePaths;
};
