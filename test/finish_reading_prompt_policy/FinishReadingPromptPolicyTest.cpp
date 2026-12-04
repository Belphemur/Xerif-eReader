// FinishReadingPromptPolicyTest — host suites for the pure finish-reading
// decision helper (docs/design/2026-10-20-finish-reading-prompt.md, Amendment 2).
// The helper is stateless: unrounded progress + reader-supplied chapter
// boundary + per-band latches + setting -> decision. Runtime callers own
// overlay, end-of-book, and page-turn-render gating; those live on device.

#include <gtest/gtest.h>

#include "activities/reader/FinishReadingPromptPolicy.h"

namespace {

using finish_prompt::Decision;
using finish_prompt::evaluate;
using finish_prompt::Input;

Input at(const float progress, const bool hasChapters = false, const bool enteredLastTwo = false) {
  return Input{.progressPercent = progress,
               .settingEnabled = true,
               .bookCompleted = false,
               .hasChapterMetadata = hasChapters,
               .enteredLastTwoChapters = enteredLastTwo};
}

TEST(FinishReadingPromptPolicyTest, BelowFiveZoneNeverFires) {
  // The retired 10% band must not fire: only 5% left and the late band remain.
  for (float progress = 0.0f; progress < 95.0f; ++progress) {
    EXPECT_EQ(evaluate(at(progress)), Decision::None) << "progress=" << progress;
  }
  EXPECT_EQ(evaluate(at(94.9f)), Decision::None);
}

TEST(FinishReadingPromptPolicyTest, FiveBandUsesUnroundedBoundary) {
  EXPECT_EQ(evaluate(at(95.0f)), Decision::Fire5);
  EXPECT_EQ(evaluate(at(98.4f)), Decision::Fire5);
  EXPECT_EQ(evaluate(at(98.9f)), Decision::Fire5);
  // Chapter-trigger books do not fire Fire5 below 95% even if they are in the
  // last two chapters — the late band owns that trigger.
  EXPECT_EQ(evaluate(at(94.9f, true, true)), Decision::FireLate);
}

TEST(FinishReadingPromptPolicyTest, LateBandUsesReaderChapterBoundary) {
  // Reader-supplied chapter bit is authoritative and independent of percent.
  EXPECT_EQ(evaluate(at(60.0f, true, true)), Decision::FireLate);
  EXPECT_EQ(evaluate(at(60.0f, true, false)), Decision::None);
  EXPECT_EQ(evaluate(at(60.0f, false, true)), Decision::None);
  // Both bands available on one frame: the chapter boundary wins, and the 5%
  // dismissal state is not touched by the policy.
  EXPECT_EQ(evaluate(at(95.0f, true, true)), Decision::FireLate);
}

TEST(FinishReadingPromptPolicyTest, LateBandFallsBackToOnePercentWithoutChapters) {
  // Legacy Fire1 band survives only as the no-chapters fallback of the late
  // trigger; it is still strictly below the 99.5% completion boundary.
  EXPECT_EQ(evaluate(at(98.9f, false, false)), Decision::Fire5);
  EXPECT_EQ(evaluate(at(99.0f)), Decision::FireLate);
  EXPECT_EQ(evaluate(at(99.4f)), Decision::FireLate);
  for (float progress = 99.0f; progress < 99.5f; progress += 0.1f) {
    EXPECT_EQ(evaluate(at(progress)), Decision::FireLate) << "progress=" << progress;
  }
}

TEST(FinishReadingPromptPolicyTest, CompletionBoundaryNeverFires) {
  // ADR-6: the existing end-of-book flow owns >= 99.5%, with or without
  // chapter metadata, so the two prompts cannot stack.
  for (float progress = 99.5f; progress <= 100.0f; progress += 0.1f) {
    EXPECT_EQ(evaluate(at(progress)), Decision::None) << "progress=" << progress;
    EXPECT_EQ(evaluate(at(progress, true, true)), Decision::None) << "progress=" << progress;
  }
  EXPECT_EQ(evaluate(at(100.0f)), Decision::None);
  EXPECT_EQ(evaluate(at(100.0f, true, true)), Decision::None);
}

TEST(FinishReadingPromptPolicyTest, PerBandLatchesAreIndependent) {
  Input fiveDismissed = at(99.2f);
  fiveDismissed.dismissed.five = true;
  EXPECT_EQ(evaluate(fiveDismissed), Decision::FireLate);
  Input fiveOnly = at(97.0f, true, false);
  fiveOnly.dismissed.five = true;
  EXPECT_EQ(evaluate(fiveOnly), Decision::None);

  Input lateDismissed = at(97.0f, true, true);
  lateDismissed.dismissed.late = true;
  EXPECT_EQ(evaluate(lateDismissed), Decision::Fire5);
  Input lateOnly = at(99.2f);
  lateOnly.dismissed.late = true;
  EXPECT_EQ(evaluate(lateOnly), Decision::Fire5);

  Input bothDismissed = at(97.0f);
  bothDismissed.dismissed = {true, true};
  EXPECT_EQ(evaluate(bothDismissed), Decision::Latched);
}

TEST(FinishReadingPromptPolicyTest, DismissedFiveStillSeesChapterBoundary) {
  // Amendment 2/ADR-7: a 5% dismissal no longer silences the late band.
  Input input = at(99.2f);
  input.dismissed.five = true;
  EXPECT_EQ(evaluate(input), Decision::FireLate) << "no chapters: 1% fallback";
  input.hasChapterMetadata = true;
  input.enteredLastTwoChapters = true;
  EXPECT_EQ(evaluate(input), Decision::FireLate) << "chapter boundary";
  input.progressPercent = 95.0f;
  EXPECT_EQ(evaluate(input), Decision::FireLate) << "both bands reached";
}

TEST(FinishReadingPromptPolicyTest, DismissedLateStillSeesFivePercentBand) {
  Input input = at(97.0f, true, true);
  input.dismissed.late = true;
  EXPECT_EQ(evaluate(input), Decision::Fire5);
}

TEST(FinishReadingPromptPolicyTest, TwoItemSpineHasNoLateBoundary) {
  for (int count : {0, 1, 2, -1}) {
    EXPECT_FALSE(finish_prompt::hasUsableChapterBoundary(count)) << "count=" << count;
  }
  EXPECT_TRUE(finish_prompt::hasUsableChapterBoundary(3));
  EXPECT_TRUE(finish_prompt::hasUsableChapterBoundary(20));

  // A two-item spine cannot arm the late band even at page 0; the 1% fallback
  // still owns the late trigger when chapter metadata is unusable.
  const Input twoItems = at(50.0f, finish_prompt::hasUsableChapterBoundary(2), true);
  EXPECT_FALSE(twoItems.hasChapterMetadata);
  EXPECT_EQ(evaluate(twoItems), Decision::None);
}

TEST(FinishReadingPromptPolicyTest, CompletedBookNeverFires) {
  for (float progress = 0.0f; progress <= 100.0f; ++progress) {
    Input input = at(progress, true, true);
    input.bookCompleted = true;
    EXPECT_EQ(evaluate(input), Decision::None) << "progress=" << progress;
    input.dismissed = {true, true};
    EXPECT_EQ(evaluate(input), Decision::Latched) << "progress=" << progress;
  }
}

TEST(FinishReadingPromptPolicyTest, SettingOffNeverFires) {
  for (float progress = 0.0f; progress <= 100.0f; ++progress) {
    Input input = at(progress, true, true);
    input.settingEnabled = false;
    EXPECT_EQ(evaluate(input), Decision::None) << "progress=" << progress;
  }
}

TEST(FinishReadingPromptPolicyTest, LatchBeatsSettingAndCompletion) {
  // Both latches remain the strongest signal: callers use the verdict to skip
  // re-persisting a dismissed book even when the toggle or completion changed.
  Input input = at(97.0f, true, true);
  input.dismissed = {true, true};
  input.settingEnabled = false;
  EXPECT_EQ(evaluate(input), Decision::Latched);
  input.settingEnabled = true;
  input.bookCompleted = true;
  EXPECT_EQ(evaluate(input), Decision::Latched);
  input.progressPercent = 100.0f;
  EXPECT_EQ(evaluate(input), Decision::Latched);
}

}  // namespace
