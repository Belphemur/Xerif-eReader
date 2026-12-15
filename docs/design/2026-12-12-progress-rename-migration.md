---
title: Legacy progress migration by folder rename — instant, with a hash spinner and a rename bar
date: 2026-12-12
status: Draft for owner review (implementation proceeding)
owner: Antoine Aflalo (Belphemur)
target_env: x4pro (ESP32-S3, BOARD_HAS_PSRAM + CROSSPOINT_TTF_READER + CROSSPOINT_FONT_BACKEND_FT)
related:
  - docs/design/2026-10-08-ttf-position-restore-without-full-reindex.md (the migration this replaces)
  - docs/design/2026-12-11-fibp-short-chain-prefetch.md (same-session precedent for record format)
authors:
  - design: "Antoine Aflalo (Belphemur), Hermes Agent"
  - implementation: pi
---

# Legacy progress migration by folder rename — instant, with a hash spinner and a rename bar

## 1. Problem statement

Owner directive (2026-12-12), refined live in two steps:

1. *"When we migrate a book to the new format of progress etc… we need to show
   some kind of loading bar. Today we see nothing and it looks like the device
   is fully locked."*
2. *"I think we should just rename the folder instead once we have computed
   the hash if there are no conflicts."*
3. *"So small progress bar computing the hash then progress when renaming."*

The final shape: **rename instead of copy** — the migration becomes two
operations with honest, cheap progress: a hash computation (small bar) and a
folder rename (bar to 100%).

## 2. Root-cause analysis (file:line)

- The migration runs inline in the reader open path
  (`EpubReaderActivity.cpp:943`) BEFORE the Indexing popup (line 948), which
  is gated on `uncached` (`book.bin` missing, line 945). A migrating book has
  its `book.bin` intact ⇒ `uncached == false` ⇒ **no popup at all**.
- Inside that window the migration copies the whole legacy cache tree
  file-by-file (`copyCacheTree`, `ProgressManager.cpp:107-135`; staged writes
  + fsync per file via `copyCacheFile`) and then atomically writes +
  read-back-verifies `progress.bin` (`:439-447`). On a book with a
  multi-MB cache that is seconds of SD I/O with zero pixels changing.
- **Why rename is safe here**: legacy and new cache dirs live under the same
  parent (`/.crosspoint`), so a directory rename is a same-filesystem
  metadata operation — no data movement. The codebase already renames whole
  cache dirs on book move (`EpubReaderActivity.cpp:278-287`) and
  `HalStorage.h:63` exposes `Storage.rename(oldPath, newPath)`.
- The key construction is single-sourced (`lib/Epub/CachePath.h`):
  `makeEpubCachePath` = `epubCacheKey(filepath)` (the std::hash of the path)
  + `fileSize` + `mtime`; `makeLegacyEpubCachePath` = same hash, no suffix.
  The two names differ only in the `_<size>_<mtime>` suffix — a rename,
  not a rebuild.

## 3. What changes semantically (the conflict contract)

Rename is only correct when the destination does not exist (FAT rename
refuses to replace — `HalStorage.h:64-68` documents this for files, and the
book-move path treats a failed rename as non-fatal). The migration becomes:

1. Compute the new key: `epubCacheKey(bookPath)` + `fileSize` + `mtime` of
   the book file (one `Storage.open` + stat — the only real work before the
   rename).
2. `Storage.exists(newPath)`:
   - **absent** → rename `legacyPath → newPath`. The legacy dir (including
     its `progress.bin`) MOVES — nothing is copied, nothing is duplicated,
     and the legacy dir no longer exists after success.
   - **present** → the existing copy-tree fallback (current
     `copyCacheFile`-based merge, progress-record-last) keeps BOTH trees,
     as today. This is the only path with a real wait, and it is the rare
     one (a pre-existing new-key dir from a previous partial migration or a
     same-content collision). Exception: a destination holding only Home's
     regenerated cover/thumbnail artifacts (`thumb_<h>.bmp`, `cover_c*_<h>.pxc`,
     cover temps — no `book.bin`, section caches or `progress.bin`) is not
     real state; it is discarded and the rename path still runs.

### Data-contract deltas vs. the 2026-12-11 D1 record — and why they hold

- **"Legacy dir kept for retries" is replaced by "legacy dir is the new
  dir" on the rename path.** The retry contract existed because the copy
  could half-fail. A directory rename is one metadata operation: it either
  fully happened (the new dir IS the old data, byte-identical) or it did not
  (the legacy dir is untouched and the next open retries). SdFat's
  create-then-remove sequence is not power-loss atomic; the interrupted
  two-name alias is an accepted, documented residual (see §9). There is no
  half-copied state to preserve a legacy dir against. The probe + record-salvage paths that
  pointed at the legacy dir (`Epub::findCachePath` fallback,
  `EpubReaderActivity.cpp:44`) remain correct for the COPY path and for
  books that never migrated.
- **`progress.bin` publish order**: on the rename path the already-decoded
  record moves with the directory and is verified in place — no second
  write, so there is no window where the legacy source is gone and the record
  is mid-replace. On the copy path the record is still written last and
  atomically (staged temp + publish), as today.
- **Unread-book `_0_0` identity case** (`Epub.cpp:41-45`): the identity-read
  path returns the legacy dir when the identity read failed; those books are
  untouched by this change (no rename ever targets them — no identity, no
  new key).
- **Copy fallback keeps every existing guarantee**: staged writes,
  progress-record-last, verify, legacy-dir-as-victim rules — unchanged code
  path, only entered on conflict.

## 4. UI design (owner-directed, as implemented)

One migration popup, no separate hash phase. The cache key and the
side-effect-free eligibility probe run first (`makeEpubCachePath`: one file
stat + one std::hash — sub-100 ms), because the popup gate needs that key.
A hash bar drawn after that work would be dishonest, so the popup covers the
operation that actually costs time:

1. **Popup + 0% frame**: drawn only when `willMigrateLegacyCache()` reports a
   due migration; an ordinary open paints nothing. The outline-only bar at
   0% is the pre-work frame (`tr(STR_MIGRATING_POSITION)`).
2. **Rename path**: one directory rename; the bar reaches 100% only after
   `migrateLegacyEpubCache()` returns true (moved record verified in place).
   A failed migration never paints 100%.
3. **Copy fallback**: real per-chunk bytes through the existing
   `fillPopupProgress`. Intermediate updates are throttled and deduplicated
   where `displayWindow` actually limits the panel scan; on whole-panel-scan
   drivers only the initial 0% and the final verified 100% frames are painted.

Placement: at the current call site, gated by the side-effect-free probe
`willMigrateLegacyCache(...)` (factored from the eligibility checks in
`migrateLegacyEpubCache`) so a non-migrating open pays zero pixels. One full
refresh at popup close (before `load()`), matching the Indexing-popup cadence;
the rename popup shows for one partial update, so the anti-flash rule holds.

## 5. Scope

- **In scope**: rename-first migration with copy fallback on conflict; the
  eligibility probe; the migration popup (0% + rename/fallback progress);
  one I18n key if `STR_INDEXING` is not reused; host tests for the
  rename/fallback decision table.
- **Out of scope**: the record decode/salvage contracts (unchanged), the
  Indexing popup, `Epub::findCachePath` fallback behavior, stats/bookmark
  sidecar handling, any user-facing setting.

## 6. Test plan (host)

- Decision table: new dir absent + legacy record canonical ⇒ rename attempted
  and legacy dir gone, new dir holds `book.bin` + `progress.bin` + stats.
  New dir present ⇒ copy fallback runs, BOTH trees exist afterward. Legacy
  record unreadable ⇒ no migration, no rename, no popup work.
- Rename-failure injection (stubbed `Storage.rename` returning false) ⇒
  falls back to the copy path (never a silent loss of position), legacy dir
  intact.
- Copy-path callback (kept for the fallback): monotonic `bytesDone`,
  final `bytesDone == bytesTotal`; no-callback callers unchanged.
- All existing ProgressManager host specs stay green (record contracts
  untouched).

## 7. Verification gates

```bash
cd _worktrees/progress-rename-migration/test && cmake -B build -DCROSSPOINT_BUILD_BENCH=OFF && cmake --build build && ctest --test-dir build --output-on-failure
export PATH="$HOME/.platformio/penv/bin:$PATH"
pio run -e x4pro && pio run -e default
mkdir -p .cppcheck-build && pio check -e cppcheck --fail-on-defect low --fail-on-defect medium --fail-on-defect high
./bin/clang-format-fix -g && git diff --exit-code
python3 scripts/build_design_index.py && python3 scripts/build_design_index.py --check
```

## 8. Documentation lockstep

- The 2026-10-08 position-restore record gains one line: since 2026-12-12 the
  eligible-cache migration is a directory rename (copy fallback on
  conflict), shown behind a hash + rename popup.
- This record flips to `Accepted — implemented in PR #N` post-squash.

## 9. Decision log (append-only)

| Date | Decision | Rationale |
|---|---|---|
| 2026-12-12 | Rename the legacy dir into the new key when the destination is absent; copy-merge stays as the conflict fallback. | Owner: "just rename the folder… if there are no conflicts." Same-filesystem dir rename is atomic and instant — the freeze cannot exist on this path, and the codebase already renames whole cache dirs (book-move path). |
| 2026-12-12 | The legacy dir is NOT kept after a successful rename. | The retry contract existed for a half-copied tree; a rename has no half-state. Keeping it would duplicate the cache (double SD usage) — exactly what the copy path wastes. |
| 2026-12-12 | Progress = hash phase (small bar/label) + rename phase (0→100% on the single call); only the copy fallback animates per-file. | Owner: "small progress bar computing the hash then progress when renaming." Honest progress over fake granularity. |
| 2026-12-12 | Popup gated on a side-effect-free `willMigrateLegacyCache` probe; one full refresh at close. | A non-migrating open must not flash; anti-flash rule. |
| 2026-12-12 | Copy fallback keeps every 2026-12-11 guarantee (staged writes, record-last, verify, legacy victim rules). | The fallback is the same code that ships today; only its trigger narrows to the conflict case. |
| 2026-12-15 | A destination containing only regenerated thumbnail/cover artifacts is discarded before the rename instead of forcing the copy fallback. | Home's Continue-Reading thumbnail path creates the new-key directory before the reader opens, which turned every such open into a full copy. Those files carry no reading state; any real file (`book.bin`, section cache, `progress.bin`) still takes the copy-merge conflict path. |
| 2026-12-15 | The popup covers migration only; there is no hash-phase indicator. | The key and probe run before a popup can be gated on them (sub-100 ms), so a hash bar would appear after the work. One honest phase: 0% frame, rename/fallback progress, 100% only on a verified migration result. |
| 2026-12-15 | Accept SdFat's non-atomic directory-rename window as a documented residual. | `FatFile::rename` creates the new directory entry (`FatFile.cpp:980`) before removing the old one (`:1035`), so power loss between them leaves `epub_<hash>` and `epub_<hash>_<size>_<mtime>` aliasing one cluster. Next open still restores the position: `Epub::findCachePath` returns the new key (identity readable), `progress.bin` now exists there (no re-migration), and both names read the same valid bytes. Firmware deletion paths (`clearBookCache`, `removeBookFile`, FileBrowser book delete, web book delete) resolve the identity-derived new key through `Epub::findCachePath`, never the stale legacy name; `ClearCacheActivity` sweeps all cache dirs with clear-all intent. Residual risk: a manual deletion/cleanup of the stale legacy name on the card (direct FileBrowser directory delete under `/.crosspoint` or host SD cleanup) can free the shared cluster chain and destroy the live cache (book re-indexes; saved position can be lost). Closing that window needs a FAT-level entry unlink or a copy-backup recovery, contrary to the owner's instant-rename directive, so it is accepted rather than reverted to copying. |
