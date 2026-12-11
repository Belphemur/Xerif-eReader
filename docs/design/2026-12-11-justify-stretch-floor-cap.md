# Justify stretch: gap floor + stretch cap (sparse-line spacing fix)

Status: Accepted — pending implementation

Date: 2026-12-11

## Context

In justified paragraphs, lines with few stretchable gaps receive the entire
line's spare width divided across one or two spaces, producing huge inter-word
gaps (owner report 2026-12-11, screenshot of a sparse justified line).

Root cause, `lib/Epub/Epub/ParsedText.cpp`:

- `computeJustifyExtra()` (lines 141-149) returns `spareSpace / gapCount`
  uncapped. Its comment explains the cap was removed deliberately to fix a
  "mismatched alignment" bug: a sparse line with a large per-gap stretch used
  to return 0 and render left/right-aligned instead of justified. The trade
  was correctness of alignment class for huge-gap ugliness.
- `MIN_JUSTIFY_GAPS = 1` (line 36): a line with a single stretchable gap is
  stretched at all.
- Call sites: `ParsedText.cpp:1638-1640` (standard LTR/RTL path) and
  `ParsedText.cpp:1727-1729` (visual-reorder/RTL path, including the ruby
  edge-gap accounting at 1745-1768 and the CJK no-space gap at 1770-1782).

## Decision

Two levers, in DRY > SOLID > KISS order:

**D1 — Gap floor (raise `MIN_JUSTIFY_GAPS` to 3).** A non-last line with
fewer than 3 stretchable gaps is NOT justified: it renders ragged
(left-aligned LTR, right-aligned RTL), exactly like last lines already do
(`!isLastLine` gate at 1638). This is the typographically correct behavior for
sparse lines; the old "mismatched alignment" concern does not apply because
the line is deliberately ragged (same class as last lines), not
accidentally half-justified.

**D2 — Stretch cap (per-gap stretch bounded at 2x natural space).** When
justification DOES apply, `computeJustifyExtra` returns
`min(spareSpace / gapCount, 2 * naturalSpaceAdvance)` where
`naturalSpaceAdvance` is the scaled space advance of the line's own font and
`wordSpacingPercent` (the same `scaleSpace()` product used for natural gaps).
Leftover spare stays as right-edge slack (LTR) / left-edge slack (RTL) — the
line is nominally justified but the worst lines degrade gracefully instead of
distributing absurd gaps.

Rationale:

- D1 handles the common worst case (2-3 words on a wide page) by not
  justifying at all; D2 backstops lines that DO justify (e.g. 4 gaps with one
  oversized spare) so no single gap ever exceeds twice a normal space.
- Cap of 2x is the browser/KOReader convention; kept as a compile-time
  constant, not a setting (scope discipline: no new user-facing setting for a
  rendering-quality heuristic).
- Both levers live inside `computeJustifyExtra` and its two call sites — no
  new code paths, no new allocations, no state.

## Consequences

- **Cache version bump: `SECTION_FILE_VERSION` 80 → 81** (Section.cpp:163) —
  page layout changes, so cached section files must invalidate, per the
  convention in the header comment block (Section.cpp:60-146). The partial
  sentinel at Section.cpp:180 derives automatically
  (`0xFE - (81 - 28) = 0xC9`) — update the comment example to match.
- The rationale comment inside `computeJustifyExtra` (143-147) must be
  REWRITTEN to describe the new floor+cap contract, not kept describing the
  uncapped behavior it no longer has.
- The settings preview path (`TextSettingsActivity` preview
  `src/activities/settings/TextSettingsPreview.cpp`) renders through the same
  layout code, so preview and reader stay consistent automatically — verify
  the preview shows the new behavior rather than patching it separately.
- `isLastLine` lines are untouched (they never stretched).

## Binding contract points

1. `MIN_JUSTIFY_GAPS = 3` (ParsedText.cpp:36).
2. `computeJustifyExtra` gains the 2x cap; needs the natural space advance
   passed in (call sites already compute `scaleSpace(...)` products — reuse
   them, do not add renderer calls inside the helper).
3. Both call sites (1638, 1727) pass the same natural-space value their own
   gap accounting uses; the visual-reorder path uses its own reordered gap
   set — same cap constant, computed per-line.
4. `SECTION_FILE_VERSION = 81` with comment; partial-sentinel comment updated.
5. Existing tests that pin uncapped stretch on sparse lines are rewritten to
   pin the NEW contract (floor + cap), not deleted.

## Verification plan

- Host unit tests covering: sparse line (1-2 gaps) renders ragged; line with
  cap exceeded gets capped gaps + slack; dense line unchanged vs old behavior.
- Full gate order: build → host ctest → device env builds (default + picco
  envs), reconciled from `--list`, not log tails.
- Simulator/manual check of a sparse paragraph before device flash.

## Decision log

- DRY: both levers share `computeJustifyExtra` — no per-call-site copies of
  the rule.
- KISS: constants not settings; no new UI.
- The old rationale comment is replaced, not preserved — it describes a
  removed behavior.

## Change notes

- 2026-12-11 (review): corrected the partial-sentinel arithmetic example from
  `0xFB` to `0xC9` in this record and in `Section.cpp`; the derived runtime
  formula was and remains authoritative.
- 2026-12-11 (review): D2's `2 * naturalSpaceAdvance` caps the **added**
  stretch, not the finished gap. An ordinary gap can therefore end at three
  times its natural width when spare space allows; the remaining spare stays
  as edge slack. This is the owner-approved 2x cap value.
- 2026-12-11 (review, as-built scope): the preview statement in Consequences
  applies to the bitmap-engine preview, which shares `ParsedText` with the
  reader. The native-font path (`TtfBookRuntime` / `TextSettingsPreview` via
  FreeInkBook `ChapterLayout`) does not use `ParsedText` and is unchanged by
  this PR; applying both levers there with its own cache invalidation is
  follow-up work outside the approved scope.
