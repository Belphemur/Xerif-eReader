# Progress continuity across cache-key change + chapter-boundary paging

Status: Accepted — pending implementation

Date: 2026-12-11

## Context

Owner firmware report 2026-12-11 (two regressions, root-caused with
file:line evidence in the prior session):

**F1 — reading position reset to chapter 1 after firmware update.**
Upstream commit `e652cc247` (#4766, "harden epub caching to prevent
collisions", merged 2026-12-10) changed the per-book cache directory key:

- Before: `/.crosspoint/epub_<hash-of-path>` (old `Epub::Epub` ctor)
- After: `/.crosspoint/epub_<hash>_<fileSize>_<mtime>`
  (`lib/Epub/CachePath.h:12-25`, `Epub.cpp:32-35`)

`progress.bin` lives inside the per-book cache dir
(`src/ProgressManager.cpp:651` opens
`<cachePath>/progress.bin`). The new key therefore points every existing
book at a brand-new empty directory: no `progress.bin` → the reader takes
the "opened for first time" path
(`EpubReaderActivity.cpp:1145-1152`) and opens at the text reference.
The old record is orphaned on disk, never migrated, never deleted. No
migration path exists anywhere for the old scheme (verified: no probe in
`src/util/BookCacheUtils.cpp` or the reader open path). Owner directive:
"we should always strive to stay at the same place" — reindexing/layout
version bumps must never cost position.

**F2 — Previous at chapter start lands on the START of the previous
chapter.** `EpubReaderActivity.cpp:7524-7525`:
`Event::PrevChapter → gotoSpine(currentSpineIndex - 1)`, and
`gotoSpine` (7480-7489) unconditionally sets `nextPageNumber = 0`
(7486). Expected: at page 0 of chapter N, Previous opens the LAST page
of chapter N-1 (KOReader/Paperwhite semantics).

## Decision

**D1 — One-time legacy progress migration.** On book open, after the
progress record fails to load from the new key's `progress.bin`, probe the
LEGACY cache path (`cacheDir + "/epub_" + hash-of-path`, the pre-#4766
shape) and if it contains a `progress.bin`:

1. Copy the record's position into the current open (spineIndex,
   pageNumber, pageCount, visibleTextOffset/charOffset per its byte
   length — `progress_record::decode` handles all three shapes), so the
   open restores exactly as the old firmware would have.
2. Copy the whole legacy cache dir tree to the new cache path if the
   legacy dir exists and the new dir does NOT yet exist — this carries
   the section/FIBP caches and cover across too, so the book does not
   rebuild from scratch. Mark/leave the legacy dir in place OR remove it
   after a successful copy — the copy must be verified (both dirs exist
   and new `progress.bin` re-reads equal) before any removal; on any
   copy failure, keep both and proceed with the position restore only.
3. The migration must be crash-safe: the new dir is created by the
   normal open path; copy into temp then rename, or copy files
   individually with the position restore committed last. A crash mid-
   migration leaves the legacy dir untouched (source of truth), so the
   next open retries.

DRY: put the legacy-path computation next to `makeEpubCachePath` in
`lib/Epub/CachePath.h` (single source of truth for the scheme) and the
copy/restore logic in the existing book-cache utility layer
(`src/util/BookCacheUtils.cpp` or ProgressManager — implementer's call,
recorded in the final report). The migration runs at most once per book
(new dir's `progress.bin` exists afterward → probe skipped).

Note: `std::hash<std::string>` is the SAME function in both schemes, so
the legacy path for a given book is deterministic — no per-book marker
file needed to know migration happened; the new record's existence is
the marker.

**D2 — Chapter-boundary paging semantics.** In the
`Event::PrevChapter` handler: when `nextPageNumber == 0` (page 0 of the
current chapter), navigate to spine N-1 with a pending LastPage target
(`PendingTarget::LastPage`, already resolved by
`ttf_resolve::evaluate` to the last built page once the chapter's build
has a total) instead of `gotoSpine(...)` resetting to page 0. For the
classic (non-TTF) path, the equivalent mechanism is setting the page
number to the target chapter's last page once its section cache is
known (use the on-disk cached page count if the section is cached;
otherwise page 0 and let the section's own end-of-section page-turn
path handle it — do NOT block on a build). Symmetric fix for
`NextChapter` when at the last page of a chapter N (target: page 0 of
N+1 is already correct — verify and only change what is broken).

The design intent: paging direction determines the landing edge. Forward
into a chapter → its start; backward into a chapter → its end.

## Consequences

- No new settings. No user-visible migration UI — silent restore.
- The legacy-dir probe cost is one `Storage.exists()`/readdir on the
  book-open path, only when the new record is absent (first open after
  upgrade, or genuinely new books — for genuinely new books the legacy
  dir does not exist and the probe fails fast).
- Deleting the orphaned legacy dirs after migration reclaims SD space;
  if copy-then-delete is chosen, the final report records which.
- Downgrade concern (new firmware writes 16-byte TTF records into the
  NEW dir): unaffected — the legacy dir is only read, and only when the
  new record is absent.

## Binding contract points

1. `makeEpubCachePath` gains a sibling `makeLegacyEpubCachePath` in
   `lib/Epub/CachePath.h`; every consumer of the legacy shape uses the
   helper, no hand-built `"epub_" + hash` strings.
2. Migration triggers ONLY when the new cache dir has no `progress.bin`
   AND the legacy dir has one; restore uses the legacy record's own
   decoded shape (base/offset/generation all accepted).
3. Chapter-boundary Previous lands on the previous chapter's last page;
   unit tests pin both TTF and classic paths.
4. Upstream-conflict surface: `Epub.cpp` ctor and `BookCacheUtils.cpp`
   are upstream-touched files (this is an upstream regression) — keep
   the fork delta minimal and isolated so the next upstream merge is a
   clean conflict.

## Verification plan

- Host tests: migration unit test (legacy dir with a 10-byte record +
  new dir absent → position restored, dirs' post-state per decision);
  boundary test for Prev-at-start (TTF resolve lands on last page of
  N-1); boundary test that mid-chapter Previous still goes to page 0 of
  N-1's start… (no: mid-chapter Previous via chapter-scrub keeps its
  current semantics — only the AT-page-0 case changes).
- Gate order: host ctest full → clang-format → cppcheck → device builds
  (default, picco) → reconcile against lists, never log tails.
- Device (owner): re-flash, open the previously-read book, confirm
  position restored once (chapter+page), then confirm second open is
  instant (caches carried).

## Decision log

- DRY: legacy path lives beside the new path in CachePath.h.
- Crash-safety over speed: legacy dir is never the victim of a partial
  migration.
- Upstream-regression posture: minimal fork delta in upstream-touched
  files, documented here so the next sync knows what is fork-only.
- Upstream sync 2026-12-12 (#4789, `e204e6860`): upstream added
  `Epub::findCachePath()` that deletes `sections/` and renames the path-only
  folder to the size+date key. That destroys D1's retry source, so the fork
  adopts the API shape and call sites but implements the lookup read-only;
  D1 remains the only legacy-cache migration. The fallback to a path-only
  cache for an unreadable book is kept.
