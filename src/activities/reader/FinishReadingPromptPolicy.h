#pragma once

// Pure decision logic for the finish-reading prompt modal
// (docs/design/2026-10-20-finish-reading-prompt.md, Amendment 2/ADR-8). Shared
// by EpubReaderActivity and XtcReaderActivity: the caller owns every side effect
// (latching stats, opening the modal, checking overlay/end-of-book state);
// evaluate() itself is stateless and host-testable.

#include <cstdint>

namespace finish_prompt {

// The two independently dismissible bands: 5% left and the late band (last two
// chapters, or the 1% fallback when a book has no chapter metadata).
struct DismissedBands {
  bool five = false;
  bool late = false;
};

// All inputs are caller-supplied. enteredLastTwoChapters is reader-owned
// (EPUB spine / XTC chapter index); hasChapterMetadata selects the 1% fallback
// when the reader cannot supply a chapter boundary.
struct Input {
  float progressPercent = 0.0f;  // 0-100 UNROUNDED
  bool settingEnabled = false;
  bool bookCompleted = false;
  bool hasChapterMetadata = false;
  bool enteredLastTwoChapters = false;
  DismissedBands dismissed{};
};

enum class Decision {
  None,      // no eligible band: below the 5% zone, setting off, completed, or 99.5% boundary
  Fire5,     // >= 95% read, below the completion boundary
  FireLate,  // last two chapters (or >= 99% read without chapter metadata)
  Latched,   // both per-band latches are set — no band can fire again
};

// A band at/past the 99.5% completion boundary is never fired: the caller's
// goHomeOrShowCompletionAchievement() path owns that range (final page /
// "Mark as finished?" prompt), so the two prompts can never stack.
Decision evaluate(const Input& input);

// A two-item spine has no meaningful "last two chapters": its boundary would
// be the first item (page 0), which would prompt on the first page turn.
// Readers use the 1% progress fallback below three items.
bool hasUsableChapterBoundary(int itemCount);

}  // namespace finish_prompt
