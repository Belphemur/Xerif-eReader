---
title: Short-chapter chain prefetch — keep indexing past a short next chapter
date: 2026-12-11
status: Draft for owner review
owner: Antoine Aflalo (Belphemur)
target_env: x4pro (ESP32-S3, BOARD_HAS_PSRAM + CROSSPOINT_TTF_READER + CROSSPOINT_FONT_BACKEND_FT)
related:
  - docs/design/2026-10-04-fibp-short-chapter-preflight-and-popup-min-pages.md (parent: short-chapter entry fire)
  - docs/design/2026-09-18-freetype-backend-as-built.md §7 (prefetch worker addendum)
  - docs/design/2026-11-26-ttf-image-next-chapter-sighting.md (commit pickup consumes chained caches)
authors:
  - design: "Antoine Aflalo (Belphemur), Hermes Agent"
  - implementation: pi
---

# Short-chapter chain prefetch — keep indexing past a short next chapter

## 1. Problem statement

Owner directive (2026-12-11): *"If the next chapter has less than 10 pages we
continue indexing the one after."*

The 2026-10-04 fix fires the prefetch **at entry** of a short chapter
(`kShortChapterImmediatePrefetchPages = 10`, fire at page 0). That gives the
worker "the whole chapter to complete" — but a short chapter's whole reading
time is a handful of page turns, and a chapter build takes seconds of wall
clock. When the worker finishes building the short next chapter C+1, its
one-spine window is exhausted and it **self-exits** ("fully indexed"). The
chapter after C+1 is now unclaimed, and the reader crossing short chapters in
succession gives its 15%-remaining trigger no lead time either: the worker must
respawn (task create/destroy cycle, 32 KB stack + TCB churn) and build a full
chapter against a reader that is already turning pages. That is the same
Indexing-popup-on-the-turn class the 2026-10-04 record fixed, one boundary
deeper — the entry fire moved the wall, it did not remove it for a *run* of
short chapters.

## 2. Root-cause analysis

- The plan window is capped to one spine ahead of the entered chapter
  (`fibp::kPrefetchLookaheadSpines = 1`, `FibpPrefetchPolicy.h` — a deliberate
  device-soak ruling against whole-book prefetch, PR #153 pathology: SD-write
  pressure and a task-watchdog abort on a 177-spine book). The cap is correct
  and stays.
- The run loop (`FibpPrefetchWorker.cpp`, plan path) exits when every planned
  spine has a cache or was attempted ("fully indexed → release the stack"). A
  completed short chapter satisfies the exit condition regardless of what sits
  beyond it.
- The information the directive needs is **already read after every completed
  build**: `buildSpine` opens the committed cache and calls
  `runtime_->availablePageCount(spine)` for the `[PREF] indexed … pages=N`
  telemetry line (FibpPrefetchWorker.cpp:769-774). No new SD I/O, no new
  probe, no reader-side polling — the chain decision is a pure function of a
  number the worker already computes.

## 3. Scope

- **In scope**: the worker's post-build decision (chain into the following
  spine when the just-built chapter is short); a pure chain predicate in
  `FibpPrefetchPolicy.h` with host tests; documentation lockstep.
- **Out of scope**: `kPrefetchLookaheadSpines` (stays 1), the reader-side
  trigger (`shouldPrefetchNext` — unchanged), the single-writer claim/resume
  handoff, the dedup (`lastPrefetchFiredSpine_`), the Indexing-popup gate,
  the legacy Section path, user-facing settings.

## 4. Design

### 4.A — Pure chain predicate (`FibpPrefetchPolicy.h`)

```cpp
// After a COMPLETED build: chain into the next spine only when the chapter we
// just indexed was SHORT (its own length leaves no reading time to hide the
// following build behind) and the chain budget is not spent. Chained chapters
// are settled caches, so their page counts are final by construction.
constexpr uint16_t kShortChapterChainMaxSpines = 3;  // owner-vetoable

inline bool shouldChainPrefetch(const uint16_t builtPages, const uint16_t chainDepth) {
  return builtPages > 0 &&
         builtPages < kShortChapterImmediatePrefetchPages &&
         chainDepth < kShortChapterChainMaxSpines;
}
```

### 4.B — Worker-loop extension (`FibpPrefetchWorker.cpp`, plan path)

After a `ChapterRun::Completed` build in the plan path, the worker reads the
settled page count of what it just built (refactor: publish the telemetry
count into the existing `lastPages_` member — currently written once at entry
and left at 0 — instead of leaving it a local) and:

- `fibp::shouldChainPrefetch(lastPages_, chainDepth_)` false → the loop
  proceeds exactly as today (exit conditions unchanged).
- true → append the next candidate spine (`builtSpine + 1`, wrapped
  book-order) as a **single-entry window** (`queue_` resized to it, cursor 0),
  increment `chainDepth_`, log one DBG line
  (`[PREF] chaining into s%u (prev pages=%u depth=%u)`), and `continue`.

Everything downstream of that `continue` is the existing machinery, applied
unchanged: cancel/generation checks at the loop head, the resume-claim
priority, the selection walk's skip rules (failed / entered / already-cached),
claim-before-cache-check, the heap floor wait, the params publish-wait, and
the per-page yield hook. The chain is not a new scheduling path; it is the
same loop fed one more spine.

### 4.C — Termination and bounds (the cost contract)

Every chain decision has a terminal state; none of the stop conditions can
run away:

| Stop condition | Mechanism |
|---|---|
| Built chapter ≥ 10 pages | predicate false — a long chapter's build breaks the chain naturally (its own 15%-trigger takes over when the reader enters it) |
| Chain budget | `chainDepth_` caps the worst case at `kShortChapterChainMaxSpines` extra builds per trigger window — a book of *all*-short chapters cannot re-create the PR #153 whole-book soak pathology |
| Build failed | `failed_[spine] = 1`; the selection walk skips it, the queue drains, the loop exits — no retry storm |
| Reader entered the chained spine | selection-walk skip (`candidate == notifiedSpine_`), loop exits; the reader's own entry trigger owns it from there |
| Cache already exists | selection-walk skip (`spineHasCache`) |
| Cancel / generation change | existing loop head + yield hook, unchanged |

Cost in wall-clock terms: at most `kShortChapterChainMaxSpines + 1` chapter
builds per fired trigger, all chained chapters guaranteed short (< 10 pages,
each a seconds-scale build), running inside the existing core-0 priority-1
task with the existing per-page yield and heap gate. Zero additional probes:
the chain decision reads a value already computed, never the SD card.

### 4.D — Interplay with existing contracts (checked, not assumed)

- **`lastPrefetchFiredSpine_` dedup**: untouched. The chain happens inside the
  worker task; no extra reader trigger fires, so the one-spawn-per-window
  dedup keeps its meaning.
- **`replan()`**: a chapter entry mid-chain rebuilds the one-spine window from
  the new notified spine and resets `chainDepth_` (reset it inside `replan`).
  Already-built chained spines have caches and are skipped on any later walk,
  so a discard-and-replan costs nothing.
- **Image-predecode commit pickup** (ADR 2026-11-26): chained spines commit
  caches through the same `buildSpine` path; the pickup samples the worker's
  `buildingSpine()` atomic on the idle build tick, which covers a chained
  spine exactly as it covers the planned one — when the chain builds C+2, that
  IS the worker's current building spine. No sighting-side change.
- **`ensureTask()` respawn**: unchanged — the chain keeps a live task alive
  longer, it does not add spawns.
- **`queue_.reserve`**: raise from `kPrefetchLookaheadSpines` to
  `kPrefetchLookaheadSpines + kShortChapterChainMaxSpines` (one line; keeps
  the vector amortization honest for the extended window).

## 5. Constants table

| Symbol | Location | Value | Rationale |
|---|---|---|---|
| `kShortChapterImmediatePrefetchPages` | FibpPrefetchPolicy.h | 10 | Unchanged — both the entry-fire rule and the chain threshold (same owner-stated boundary). |
| `kShortChapterChainMaxSpines` | FibpPrefetchPolicy.h (NEW) | 3 | Bounds the chain so an all-short-chapters book cannot re-create the whole-book soak pathology (PR #153). Owner-vetoable. |
| `kPrefetchLookaheadSpines` | FibpPrefetchPolicy.h | 1 | Unchanged. |

## 6. Test plan (host, `test/fibp_prefetch_policy/`)

`shouldChainPrefetch`:
- `EXPECT_TRUE(shouldChainPrefetch(2, 0))` — a 2-page built chapter chains.
- `EXPECT_TRUE(shouldChainPrefetch(9, 2))` — short at depth 2 still chains.
- `EXPECT_FALSE(shouldChainPrefetch(10, 0))` — 10 pages is "long enough"; chain stops (boundary shared with the entry-fire rule).
- `EXPECT_FALSE(shouldChainPrefetch(0, 0))` — a zero-page reading is not a chain trigger.
- `EXPECT_FALSE(shouldChainPrefetch(5, 3))` — budget spent.

Device soak markers:
- Two consecutive `[PREF] indexed <href> pages=…` lines inside ONE task
  lifetime (no `[PREF] Worker armed` between them) with a
  `[PREF] chaining into s…` DBG line between — the chain is observable as
  back-to-back indexed lines.
- Turning past the end of a short chapter into its successor: no Indexing
  popup, because the successor was already indexed during the chain.

## 7. Verification gates

```bash
cd _worktrees/fibp-short-chain
cd test && cmake -B build -DCROSSPOINT_BUILD_BENCH=OFF && cmake --build build && ctest --test-dir build --output-on-failure
export PATH="$HOME/.platformio/penv/bin:$PATH"
pio run -e x4pro          # the TTF/worker path
pio run -e default        # no-PSRAM floor: worker inert, still builds
mkdir -p .cppcheck-build && pio check -e cppcheck --fail-on-defect low --fail-on-defect medium --fail-on-defect high
./bin/clang-format-fix -g && git diff --exit-code
```

## 8. Documentation lockstep

- Rewrite `docs/design/2026-09-18-freetype-backend-as-built.md` §7's trigger
  paragraph to add the chain rule — and **fix the drifted constant in the same
  rewrite**: §7 still states `kPrefetchRemainingPercent = 10` while the code
  carries **15** (the image-predecode addendum widened the trigger for slow
  image preparation; ADR 2026-11-26 Addendum 2). One rewrite, both facts.
- This record's Status flips to `Accepted — implemented in PR #N` in the
  post-squash reconciliation pass, per the standing ADR workflow.

## 9. Decision log (append-only)

| Date | Decision | Rationale |
|---|---|---|
| 2026-12-11 | After a COMPLETED build of a chapter shorter than `kShortChapterImmediatePrefetchPages`, the worker continues into the following spine (bounded by `kShortChapterChainMaxSpines = 3`, owner-vetoable), reusing the entire existing loop machinery. | Owner directive: "If the next chapter has less than 10 pages we continue indexing the one after." The 2026-10-04 entry-fire moved the Indexing-popup wall one boundary deeper for a *run* of short chapters: after the short next chapter is built the window is exhausted and the worker self-exits, leaving the chapter after it with no lead time. The chain decision reads the settled page count the worker already computes for telemetry — zero new SD I/O, no reader-side polling, every stop condition terminal. |
