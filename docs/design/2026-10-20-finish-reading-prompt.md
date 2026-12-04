# Finish-Reading Prompt Modal (5% left / last two chapters)

**Date:** 2026-10-20
**Status:** Accepted — design agreed with the owner; implementation delegated to pi.
**Current contract:** Amendment 2 (2026-12-03) below supersedes the original
10% / 5% / 1% bands; the earlier ADR text is retained as history.

## Summary

While reading, when the book progress first crosses 10%, then 5%, then 1%
remaining, show a small modal asking *"Did you finish the book?"*
"Keep reading" dismisses it; the dismissed prompt **never re-fires** for that
book (no later thresholds either — one latch per book).
"Yes, finished" sets progress to 100%, records the book as completed through
the existing completion path, and shows the **existing** achievement
(congratulation) screen. A reader setting (default ON) enables/disables the
prompt.

The feature reuses existing machinery end to end; the only genuinely new
pieces are the threshold detector, the modal activity, the per-book dismissal
latch, and one settings toggle.

## Motivation

Today the reader only asks about completion *reactively*: when the user leaves
the reader at the final page or ≥99.5% progress
(`goHomeOrShowCompletionAchievement()`,
`src/activities/reader/EpubReaderActivity.cpp:551-587`), a
`ConfirmationActivity` with `STR_MARK_FINISHED_PROMPT` offers to mark the book
finished. Readers who stop a few pages early — or who jump away from the last
chapter — never see it, and their stats show an unfinished book forever.

Proactively asking near the end ("almost there… did you finish?") catches those
readers at the moment the book actually ends for them, without changing the
existing 100% behaviour.

## Decisions (ADR records)

### ADR-1: Reuse the existing completion + achievement path — do not build a new congrats screen

The congrats screen already exists: `BookStatsActivity` with
`InitialPage::Achievement`
(`src/activities/reader/EpubReaderActivity.cpp:604-614`), reached when
`stats.isCompleted && stats.completionAchievementPending`. "Yes, finished" MUST
route through exactly the same calls the existing prompt confirmation uses:

- `setBookCompleted(true)` (`EpubReaderActivity.cpp:626`) — sets
  `isCompleted`/`completionAchievementPending`, stamps `finishedDate`, applies
  the `removeReadBooksFromRecents` and `moveFinishedToReadFolder` side effects.
- `saveFinishedProgress()` — persists the terminal progress record
  (`EpubReaderActivity.cpp:583` precedent) so 100% survives on disk.
- Then replace the reader with `BookStatsActivity` (Achievement page) exactly
  as `goHomeOrShowCompletionAchievement()` does at lines 604-614.

**Forbidden:** drawing a new congratulation frame, duplicating the
finished-book side effects, or bypassing `setBookCompleted()`.

### ADR-2: One dismissal latch, no re-fire — ever

User decision (2026-10-20): once the modal is answered "Keep reading" (or
dismissed via Back / tap-outside), **no further threshold prompts are shown for
that book**. The 5% and 1% modals do not appear after a 10% dismissal. The
latch is per book and permanent (until the book's completion state is reset).

Storage follows the existing per-book one-shot precedent
`stats.completionPromptDismissedAtHundred`
(`EpubReaderActivity.cpp:563-576`, reset in `setBookCompleted()` at line 631):
add a `finishPromptDismissed` flag to `BookReadingStats`, persisted via
`stats.save(epub->getCachePath())` — no progress.bin format change, no sidecar
file. "Yes, finished" does not need to set the latch: completion state itself
prevents any further prompt.

### ADR-3: The setting gates only the new threshold modals

New toggle `finishReadingPrompt` (default **1** = enabled), following the
`moveFinishedToReadFolder` pattern (`src/CrossPointSettings.h:428`, registered
in `src/SettingsList.cpp:234` as a `SettingInfo::Toggle` under
`STR_CAT_READER`). New I18n key for the label.

- Setting OFF → the 10/5/1 modals never appear. The **existing** at-100%
  `STR_MARK_FINISHED_PROMPT` confirmation and the End-of-Book screen
  (`EndOfBookOptions.cpp`, `STR_END_OF_BOOK`) are untouched by this setting —
  they predate the feature and are gated by their own logic.
- Setting changes take effect on the next page turn; no live-reload of an open
  modal is needed.

### ADR-4: Modal UI — shared OptionPopup chrome, drawn over the live page

Same chrome family as `UiSliderDialog`
(`src/components/UiSliderDialog.h`): bordered popup panel centered at ¾ screen
width, small bold centered title caption, large centered hero readout
(NOTOSANS_18 slot), body-text question line, and either a two-button pill row
(touch boards) or two centered hint lines (button boards). Drawn over the
current page — no full-page clear, same as the slider dialog. Tap outside /
Back = dismiss (latch set, no completion).

```
┌──────────────────────────────────────┐   ← reader page dimmed behind
│   ┌───────────────────────────────┐  │
│   │  ALMOST THERE                 │  │  ← title caption (small, bold, centered)
│   │        10%                    │  │  ← hero readout (large sans, centered)
│   │   left to read                │  │
│   │  Did you finish the book?     │  │  ← body question (theme.bodyText)
│   │ ┌──────────┐    ┌──────────┐  │  │
│   │ │  Yes,    │    │  Keep    │  │  │  ← touch: option-button pills
│   │ │ finished │    │ reading  │  │  │
│   │ └──────────┘    └──────────┘  │  │
│   └───────────────────────────────┘  │
└──────────────────────────────────────┘
```

Button-board variant replaces the button row with hint lines (UiSliderDialog
hint-line pattern, `UiSliderDialog.h:125-137`):

```
│   │  Front: Keep reading          │  │  ← hint line 1 (smallText, centered)
│   │  Side:  Keep reading          │  │  ← hint line 2
```

Every physical key answers "Keep reading": the side keys are the reader's
page-turn keys and the front row includes Back/Confirm, so mapping any of them
to "Yes, finished" would let a habitual key press — or the release of a key
still held from the page turn that raised the prompt — silently complete the
book. "Yes, finished" is touch-only; button-board completion stays with the
existing end-of-book flow (final page / "Mark as finished?" prompt).

Readout escalates across firings: `10%` → `5%` → `1%` (only one is ever shown
per book given ADR-2's latch; the escalation exists for a book that is
re-opened after the latch state was reset by a completed-state change).

New I18n keys (translation workflow: add English entries to
`lib/I18n/translations/english.yaml`, then regenerate with
`scripts/gen_i18n.py`; `lib/I18n/I18nKeys.h` and `lib/I18n/I18nStrings.*` are
generated outputs — never edit or stage them directly):
`STR_ALMOST_THERE`, `STR_DID_YOU_FINISH`, `STR_YES_FINISHED`,
`STR_KEEP_READING`, plus the settings label. The "left to read" suffix may
fold into the readout string to keep translation flexible.

### ADR-5: Threshold detection — on page turn, using the existing progress computation

Evaluate after each committed page turn (where
`computeBookProgressPercent()` is already available,
`EpubReaderActivity.cpp:557`) and after a jump that lands in the zone:

- Fire when `computeBookProgressPercent(...) >= 90` and
  `computeBookProgressPercent(...) < 99.5` (equivalently ≤10% remaining but
  still above the ADR-6 completion boundary) and the modal was never answered
  for this book and the setting is on and `!stats.isCompleted`. The upper
  bound is the ADR-6 hand-off: at or past 99.5% the existing end-of-book flow
  (final page / "Mark as finished?" prompt) solely owns completion, so the
  threshold modal never fires there (FinishReadingPromptPolicy.cpp returns
  None for the ≥99.5% range).
- The readout shows the **crossed** band's value (10/5/1) chosen as the
  highest threshold not yet crossed; with the single latch (ADR-2) each book
  sees at most one firing.
- Only fire on forward progress: a backward jump re-entering the zone after a
  dismissal does not re-fire (latch); a backward jump *before* any dismissal
  does not fire either — firing resumes when progress moves forward again.
- Do not fire while any overlay/other modal is open, while the End-of-Book
  screen is active (`endOfBookMenuActive()`), or during a page-turn render
  window — queue the prompt for the next settled frame (standing rule: UI must
  never feel dead; modal opening must not race the render lock).

### ADR-6: Interaction with the existing end-of-book flow

- If the modal is open and the user keeps reading past the true final page, the
  normal `atEndOfBook` handling (`EpubReaderActivity.cpp:1435-1455`,
  `goHomeOrShowCompletionAchievement()`) proceeds unchanged; close the modal
  first.
- The modal is an *additional* trigger of the same completion path, not a
  replacement: the existing 100% `ConfirmationActivity` prompt
  (`EpubReaderActivity.cpp:565`) stays as is.

## Alternatives considered

1. **Re-firing escalating prompts (10 → 5 → 1) per book.** Rejected by owner:
   nagging; one dismissal silences the book (ADR-2).
2. **Sidecar file / progress.bin format bump for the latch.** Rejected:
   `BookReadingStats` already persists per-book flags through
   `stats.save(epub->getCachePath())`; a new format version invites cache
   invalidation (see `.agents/rules/generated-files-cache.md` versioning rules).
3. **Gating the existing 100% prompt with the new setting.** Rejected: changes
   long-standing behaviour under a differently-named setting; scope discipline
   (SCOPE.md) — the setting describes only the new proactive modal.
4. **New congratulation screen.** Rejected by owner: the achievement page
   already exists and must keep being used (ADR-1).

## Verification

### Amendment (2026-10-20, same day): XTC reader coverage

The end-of-book completion UX is implemented in **both** reader activities
(user directive 2026-09-12, PR #114 pattern): `EpubReaderActivity` AND
`XtcReaderActivity` (`src/activities/reader/XtcReaderActivity.cpp:91-121` has
the same `goHomeOrShowCompletionAchievement()` / `setBookCompleted()` /
`completionPromptDismissedAtHundred` flow). The threshold modal therefore
applies to **XTC books too**:

- ADR-5's detection runs in both readers; XTC progress percent comes from the
  XTC reader's own progress computation (`xtc->calculateProgress(page)`,
  `src/util/BookProgress.cpp:54` is the home-screen equivalent).
- The dismissal latch (ADR-2) lives in the shared `BookReadingStats`, so it is
  naturally per-book across both engines. IMPORTANT divergence from the
  existing flag: `completionPromptDismissedAtHundred` is reset on every
  forward page turn (`XtcReaderActivity.cpp:447,473`) so the at-100% prompt
  can re-ask later — `finishPromptDismissed` MUST NOT get that reset. The
  owner decision is "no re-fire": once dismissed, the book never prompts again
  through this modal. The latch clears only where `setBookCompleted()` clears
  the existing flag (`EpubReaderActivity.cpp:631`,
  `XtcReaderActivity.cpp:149`), i.e. on a completion-state change.
- ADR-1's reuse applies unchanged: XTC's `setBookCompleted()` feeds the same
  `BookStatsActivity` Achievement screen.

Implementation must keep the two readers symmetric: one shared modal
activity/threshold helper, called from both — not two divergent copies.

- Host tests: threshold detector as a pure helper (progress percent →
  {none, fire 10/5/1, latched}) in the existing host test style
  (`test/`, build only the touched suites).
- Manual on device: open a book near the end, page to the 10% boundary → modal
  appears once; "Keep reading" → page on past 5% and 1% → no modal; reopen the
  book → still no modal; toggle setting off → no modal at any boundary.
- "Yes, finished" → progress 100% in the library, book moved to `/Read/` if
  that setting is on, achievement screen shown once
  (`completionAchievementPending` cleared after display).
- `pio run -e x4pro` clean; no untracked `platformio.local.ini`; `gh` resolves
  against `Belphemur/Xerif-eReader`.

# Amendment 2 (2026-12-03): End-of-book finish-flow rework

**Status:** Accepted — design agreed with the owner 2026-12-03; implementation
delegated to pi. Owner answered four decision prompts (all timed out →
recorded defaults applied, flagged to the owner in chat the same day).

## Summary

Reworks the end-of-book experience in three linked changes:

1. The finish-reading prompt now fires at **5% left** and again on entering
   the **last 2 chapters** (the 10% band is retired; the 1% band survives
   only as the no-chapters fallback for the chapter trigger).
2. The prompt's pills read **Continue / End** instead of "Yes, finished" /
   "Keep reading" (long translations truncated on device).
3. Picking a next book (or Home) on the **End-of-Book screen** now routes
   through the **congratulations (achievement) screen** — the book is
   reliably marked read with a visible confirmation — and the achievement
   page gains a bottom-right **Continue** button that delivers the picked
   target.

```
reading ──5% left──▶ [prompt: Continue / End]  ──End──▶ setBookCompleted(true)
   │                        │ Continue                        │
   │                 (dismissed, latched)             congrats screen
   │                                                   │  Continue
   └──enters last 2 chapters──▶ [prompt again]          ▼
   (or 1% band when no chapters)              picked target (book or Home)
```

EOB screen pick (OpenBook / Home row) replaces the straight
`goToReader()/onGoHome()` with: completion flow → congrats → Continue →
picked target.

## Decisions

### ADR-7: Per-band latches replace the single dismissal latch

`stats.finishPromptDismissed` (one bool, one dismissal silences the book —
old ADR-2) becomes per-band latches. The 5% band and the late-band
(chapter-boundary; 1% fallback) are independent: dismissing the 5% prompt
does NOT silence the late prompt. Each band dismisses once per book until a
completion-state change clears the latches (unchanged clear sites:
`setBookCompleted()` in both readers, `BookStatsActivity::applyCompletedState()`,
disk re-import in `EpubReaderActivity::applyBookStatsEditsFromDisk()`).

**Storage**: extend `BookReadingStats` following the existing persisted-flag
pattern. Migration: an on-disk record with the legacy single latch set maps
to BOTH bands latched (a reader who said "keep reading" before this change
does not suddenly get re-prompted). Binary-format change follows
`.agents/rules/generated-files-cache.md` versioning rules.

**As implemented (2026-12-03):** the two latches reuse spare bits 3/4 of the
existing 135-byte v8 flags byte; legacy bit 2 is read-only and maps to both
latches on load. No version bump is needed because the record size and all
existing fields are unchanged. Older firmware ignores the new bits, so a
firmware downgrade can re-offer a dismissed prompt; downgrade is not a
supported contract for this change.

### ADR-8: Bands — 5% left, then the last-2-chapters boundary

`finish_prompt::evaluate()` loses the 10% band:

- `Fire5` — >= 95% read, below the 99.5% completion boundary (unchanged rule).
- `FireLate` — NEW: the reader has entered the last 2 chapters (second-to-last
  onward). Detection is reader-owned:
  - EPUB: `currentSpineIndex` within the last 2 spine items;
  - XTC: `currentPage` within the last 2 entries of `xtc->getChapters()`;
  - no chapter metadata → the chapter trigger falls back to the legacy
    `Fire1` band (>= 99% read, below 99.5%).
- The evaluation discipline of ADR-5 is unchanged: settled frame only, forward
  progress only, all existing guards (overlay None, not mid-build, not
  at/past final section, not `endOfBookMenuActive()`, page-unchanged perf
  guard). `evaluate()` stays pure and host-testable; the chapter-boundary
  bit is a caller-supplied input (reader computes it from its own model).

Supersession note: old ADR-2's "no further threshold prompts after a
dismissal" is superseded by ADR-7 for bands after the dismissed one. The
"dismissal is per book, cleared on completion-state change" storage rule is
retained per-band.

**Review correction (2026-12-04):** a two-item spine or two-valid-chapter XTC
book has no meaningful late boundary — the second-to-last item is the first
one and would fire on the first forward page turn. Readers now pass chapter
metadata only with at least three items (XTC also requires the second-to-last
start after page 0); smaller books keep the 1% fallback. The XTC probe reads at
most 512 chapter records per book, treats a truncated scan as no boundary,
closes its file handle on every path, and uses `readChapters()`' NUL-first-name
terminator rule.

### ADR-9: Prompt copy — Continue / End

Touch pills: **Continue** (dismiss; per-band latch) / **End** (confirm →
exactly the existing completion path: `setBookCompleted(true)` +
terminal-progress persist + `goHomeOrShowCompletionAchievement()`; ADR-1
still binding — no new congrats screen, no duplicated side effects).

Button boards: hint lines read "Front: Continue" / "Side: Continue"; every
physical key still answers Continue; **End remains touch-only** so no
habitual key press can complete a book (ADR-4 safety contract unchanged).

**As implemented (2026-12-03):** handoff instances show "Continue" in the
Achievement button hints instead of "Home"; stats-menu instances keep "Home"
unchanged.

New I18n keys `STR_CONTINUE`, `STR_END` (english.yaml + `scripts/gen_i18n.py`
regeneration; generated files never hand-edited). `STR_YES_FINISHED` /
`STR_KEEP_READING` are deleted from the sources IF nothing else references
them after the rework (grep first), then all languages regenerate.

### ADR-10: End-of-Book pick routes through the achievement screen (mark-as-read guarantee)

When the user picks a next book (OpenBook) or Home (GoHome) from the
End-of-Book screen, the finished book first goes through
`goHomeOrShowCompletionAchievement()` — the same completion path as today —
with the picked target carried as a pending handoff:

- Order: EOB screen → pick → congrats screen (when new completion) →
  Continue → open the picked book (via `activityManager.goToReader(path)`)
  or go home.
- The congrats screen replaces the reader in the activity stack, so the
  handoff target is carried at `BookStatsActivity` construction and executed
  by the surviving component through ActivityManager; the destroyed reader
  is never referenced after `replaceActivity`.
- **Reread case** (owner default, 2026-12-03): when the completion is NOT
  new this session (the achievement would not show under today's
  `completionAchievementPending` rule), the congrats screen is skipped and
  the pick routes directly to the target.

### ADR-11: Achievement screen gains a Continue button

The Achievement page (`renderReadingAchievementPage`) renders a **Continue**
button at the bottom right. Touch: tapping Continue exits the page and
delivers the handoff target. Button boards: any key exits (existing
behavior); button hints follow the cleaner of (Home, Continue) — the
implementer picks one and records it. Instances launched from the stats
menus (Summary page, no handoff) keep today's behavior: any key exits, no
Continue button.

**Review correction (2026-12-04):** Up and Left releases also deliver the
handoff on the achievement page. Stats-menu instances keep their historical
key set; the extra keys do not change that path.

## Verification

- Host tests: `FinishReadingPromptPolicyTest` rewritten for the new bands +
  per-band latches; keep the 99.5% completion-boundary and setting-gate pins;
  add chapter-boundary and fallback cases.
- Device soak (owner): page into 5% → prompt; Continue → later prompt at
  last-2-chapters; End → congrats; EOB pick → congrats once (reread: no
  congrats); Continue on congrats opens the pick / home.
- `pio run -e x4pro` clean; full host ctest green; PR against
  Belphemur/Xerif-eReader develop.
