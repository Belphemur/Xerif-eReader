# Cover Cache Lifecycle — Show the Old, Regenerate in the Background on Open

**Date:** 2026-12-02
**Author:** Antoine Aflalo (Belphemur)
**Status:** Accepted — owner directive ("we should be sure we show the older
version if present and regenerate in the background as a new task when opening
the epub"); implemented in PR #352 (`feat/decryption-seam`).
**Amends:** `2026-12-01-home-thumb-atkinson.md` (bake choice unchanged; this
record replaces its "both home loaders ... regenerates" timing with the
split below) and the cache-management parts of
`2026-11-25-image-pipeline-adr.md` §Decision.

## TL;DR

When a book's combined cover cache is stale or invalid (e.g. after a revision
letter bump, or a CrossPoint 2.0 leftover), the home grid must never go blank
and never stall:

1. **Show the old** — home paints the best available older cover immediately
   (a valid combined cache first; otherwise the legacy `thumb_<height>.bmp`
   with its published template). No loading popup, no synchronous decode on
   the home path, ever.
2. **Regenerate on open** — opening the EPUB schedules one deferred
   background task that rebuilds the combined cache for the current theme
   height and persists the produced template into `RECENT_BOOKS`, so the
   *next* home render shows the regenerated cover.
3. **Stale means absent** — a cache file that fails validation
   (`coverBitmapIsValid`) is discarded (`discardInvalidCoverCache`) at the
   decision point that rejected it, so it can never satisfy an `exists()`
   shortcut again.
4. **No churn** — regeneration fires only when validation fails. A valid
   cache is never rewritten.

## Context

Issue #351 follow-ups: devices upgrading from Xerif 2.18 (letter-`'c'`
combined caches) or CrossPoint 2.0 (bare `thumb_<h>.bmp`, no combined cache)
showed permanent blank home covers. Two holes caused it:

- The home grid path early-returned on a bare `thumb_<h>.bmp` without
  publishing a template, leaving `recent.json` pointing at a dead
  `cover_c...pxc` path that paint then rejected → placeholder forever.
- Nothing ever deleted an invalid combined cache, so it kept satisfying
  `exists()` shortcuts at every layer.

The first fix round made the home loaders validate + regenerate
synchronously (loading popup during grid load). The owner moved the fork:
display must never block on a cover decode, and regeneration belongs to the
open path as background work — the same ownership split the reading engine
already uses for chapter preflight (`FibpPrefetchWorker`).

## Decision

1. **Home is paint-only.** On every board, the home cover probe resolves a
   path and publishes a template (`rememberCoverTemplate` →
   `RECENT_BOOKS.updateBook`); it performs no generation. On PSRAM:
   `Epub::ensureUsableThumb(height, cropped)` validates the combined cache,
   discards it when invalid, publishes the legacy template when the legacy
   BMP exists — and does **not** run the migration decode inline; the
   `showLoadingOnce` + `generateThumbBmpFromSource` block is removed from the
   home path. Non-PSRAM keeps the plain `thumb_<h>.bmp` existence check.
2. **Open schedules the background regeneration.** When the reader activity
   opens a book whose combined cache is missing or invalid (validation
   already done by the same `ensureUsableThumb` probe — no second stat), it
   starts one deferred worker on the pattern of `FibpPrefetchWorker`
   (`src/activities/reader/FibpPrefetchWorker.h`): off-main-thread, snapshot
   via `begin()`, lifetime owned by the activity, cancelled on activity
   exit. The worker loads metadata, generates the combined cache at the
   current theme height + cropped flag through the existing
   `generateCoverCache` machinery, and on success persists the produced
   template to `RECENT_BOOKS`.
3. **Worker cost contract (wall-clock, terminal):** at most one generation
   attempt per book open; the worker run ends on success (template
   published), on generation failure (existing cover/template stays — never
   cleared to blank), or when the activity exits (cancel). No retry loop, no
   idle-tick probing, no periodic sweep.
4. **Discard on rejection stays.** `discardInvalidCoverCache` runs wherever
   `coverBitmapIsValid` rejects an existing file (grid probe, open-path
   probe, generation entry). A stale file is deleted, not worked around.

## Resolved questions (owner-settled; veto reopens only that fork)

- **Where does regeneration run?** On the open path, background — not on
  home, not synchronously. Cost of waiting one open: the cover upgrades on
  the next home render instead of mid-grid-load.
- **Who owns the worker lifetime?** The reader activity, mirroring
  `FibpPrefetchWorker` (no new scheduler class; cost: two small per-activity
  hooks instead of a global queue).
- **Retry on failure?** No — one attempt per open (cost: a corrupted source
  cover retries only next open; prevents an unbounded decode loop on a
  damaged EPUB).
- **Does the worker rebuild the 2-bit sleep section?** Yes — the combined
  cache is written as one file by `assembleCoverCache`; there is no
  thumb-only write to size down to.

## Consequences

- A 2.18/CP 2.0-era device: first home load paints the old cover instantly;
  after the user opens any affected book once, that book's cover is
  regenerated for the next render. Blank covers are structurally impossible
  while any older artifact exists.
- `recent.json` never points at a dead combined path for more than one
  render: the grid probe publishes the legacy template on the spot.
- The cache letter bump (`'c'`→`'d'`) stays the invalidation mechanism;
  this record only changes what happens after invalidation.
- Non-PSRAM boards and TXT-companion books keep their current behavior
  byte-for-byte.

## Non-goals

- A global "revalidate all caches at boot" sweep (would decode/stat every
  book at startup; regeneration stays demand-driven per open).
- Migrating CP 2.0 BMPs into combined caches without the open event (the
  legacy BMP keeps serving indefinitely; nothing forces an upgrade).
- Progress UI for the background regeneration (it is silent; the cover
  simply appears on the next home render).
