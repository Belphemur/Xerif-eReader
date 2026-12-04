#include "FinishReadingPromptPolicy.h"

namespace finish_prompt {

Decision evaluate(const Input& input) {
  // Amendment 2/ADR-7: latches are per band. Both set means no prompt can ever
  // fire for this book until a completion-state change clears them; the verdict
  // is reported even when the setting is off or the book is completed so
  // callers never re-latch on save.
  if (input.dismissed.five && input.dismissed.late) return Decision::Latched;
  // A completed book is owned by the existing achievement flow (ADR-5).
  if (input.bookCompleted) return Decision::None;
  // ADR-3: the setting gates only the new proactive modals.
  if (!input.settingEnabled) return Decision::None;
  // ADR-6: at/past 99.5% the end-of-book flow owns completion, so the readout
  // never claims "1% left" on the last readable page. Unrounded input keeps a
  // 99.49% page in the late band.
  if (input.progressPercent >= 99.5f) return Decision::None;

  // ADR-8: chapter detection is reader-owned; without chapter metadata the
  // late band falls back to the legacy >= 99% progress boundary.
  const bool lateReached = input.hasChapterMetadata ? input.enteredLastTwoChapters : input.progressPercent >= 99.0f;
  // When both bands are available on one settled frame the later (more
  // specific) chapter boundary wins; the 5% latch is untouched and can still
  // fire on a subsequent forward turn.
  if (lateReached && !input.dismissed.late) return Decision::FireLate;
  if (input.progressPercent >= 95.0f && !input.dismissed.five) return Decision::Fire5;
  return Decision::None;
}

bool hasUsableChapterBoundary(const int itemCount) { return itemCount >= 3; }

}  // namespace finish_prompt
