# Wake → first readable page: fast-resume round 2

Date: 2026-12-14
Owner: Antoine Aflalo (Belphemur)
Status: Accepted — implementation on `wt/wake-resume-bench`
Related: `docs/analysis/2026-12-13-wake-resume-stage-map.md`,
`2026-10-22-hint-probe-boot-family.md`,
`2026-10-22-hint-probe-scheduling.md`, `2026-12-11-fibp-short-chain-prefetch.md`

## 1. Scope and ranking input

Target: X4 Pro TTF wake (`x4pro_profile`, `BOOK_PROFILE` + `CROSSPOINT_TTF_READER`
+ FreeType + PSRAM). Cold boot, silent reboot, non-TTF (C3/no-PSRAM) boards,
Quick Resume frame save/restore, FIBP worker scheduling, cache-path keying and
font-probe measurement methodology are unchanged. Every new code path is
compiled out or unreachable on the C3 `default` build.

At branch HEAD `2a9d76594` the owner-soak addendum in the stage map still says
"Pending device soak"; `git log -- docs/analysis/2026-12-13-wake-resume-stage-map.md`
contains only the analysis and benchmark commits. **No `[PROF]` device numbers
are available**, so the ranking below keeps the stage map §4 order and states
the assumption: warm catalog/chapter caches, a real family reload owed at
each chip reset, and a boot_display/first_render cost dominated by SD/probe
work rather than the host-measured layout pass. The host benchmark is ordering
only: `fibp_build` ~21.5 ms (off the warm wake path), `first_page_layout`
~1.78 ms, warm opens 27–36 µs, face construction 14 µs.

| §4 rank | Lever | Treatment here |
| --- | --- | --- |
| 1 | `boot_display` font/probe | **Implement** a persisted, content-keyed hint verdict so an unchanged family does not re-measure on every reset. Shallow-window probe and retry semantics stay intact for every miss. |
| 2 | `first_render` chapter-cache reopen | **Partial**: remove one redundant SD `exists()` probe from every chapter-cache entry. Raster, panel refresh, cache build and worker handoff are untouched. |
| 3 | `reader_open` / `loadBook` | **Partial**: remove one redundant cache-directory `exists()` probe after a successful load. EPUB object, `Epub::load()`, catalog, progress and prefetch reserves are untouched. |
| 4–7 | state reads, catalog, progress, `font_ensure` | **Defer**: no measured device evidence; adding finer telemetry first is the stage map's own instruction. |

This is deliberately small. Without soak numbers there is no evidence for
reordering §4 or for restructuring the open pipeline; the levers remove work
that is provably duplicated on every wake and leave the expensive, validated
paths alone.

## 2. Lever 1 — persisted hint verdict (source reuse, not a new verdict key)

### Mechanism

`setupDisplayAndFonts()` still calls `fontLoader.begin()`, then
`selectFamily(SETTINGS.ttfFontFamilyName)`, then `ttfUiFallback.update()`
(`src/main.cpp:1073-1090`). The boot `ensureLoaded()` still loads the exact
faces the reader will serve: the `families_[0]` wrong-family defect in
`2026-10-22-hint-probe-boot-family.md` stays fixed. A new file-scope store
(`src/HintVerdictStore.h`, fixed 20-byte big/little-explicit record) keeps the
last **successful** verdict across chip resets:

```
key       = fingerprint_ captured at the load tail under REQUESTED options
sizePt    = body point size the probe rasterized at
policyTag = FNV over consumer-stack/budget/probe-stack constants and
            requested hinting/interpreter version
mask      = per-face degrade bits
```

`BookFontLoader::begin()` restores the record after releasing resident state;
a fresh `ensureLoaded()` computes its fingerprint exactly as before and calls
the existing `reuseHintVerdicts()` (`src/BookFontLoader.cpp:898`). A match with
the same size and policy tag applies the same degrades and clears
`hintProbePending_`; no probe task is spawned. A miss computes a fresh verdict
and `recordHintVerdict()` publishes the new record atomically (temp file +
`Storage.replaceFile`). Unmeasurable attempts are never published: they still
degrade fail-closed, arm exactly one retry, and the reader's first-render
`ensureHintProbeSettled()` consumes that retry as before.

### Hint-probe constraint analysis (owner standing constraint)

1. **No deep-heap probe.** The probe still runs at the load tail of the boot
   `ensureLoaded()`, before book/catalog/section allocations. This change only
   removes the probe when an identical verdict already exists; it never moves
   an owed probe into `loadBook()` or the settings screen. The rejected
   "pre-load inside reader begin" candidate in
   `2026-10-22-hint-probe-boot-family.md` §3 remains rejected.
2. **Verdict-key semantics unchanged.** The key is the exact face-content
   fingerprint (path hash, bytes/size/mtime, TTC face index, role coverage,
   `FTU1`, requested hinting options) plus the existing size axis. No
   family-name or load-session shortcut. `policyTag` is an extra *validity*
   gate, not a relaxation: a change to the stack budget, probe size, hint
   mode or backend identity invalidates the record and forces a fresh
   measurement.
3. **Stack and measurement constants untouched.** `kHintConsumerStackBytes`,
   `kHintProbeStackBudgetBytes`, `kHintProbeTaskStackBytes`, the probe
   codepoints, timeout, one-fresh-task-per-face rule and
   `SET_LOOP_TASK_STACK_SIZE` stay as they are.
4. **Corrupt/stale storage fails open to the old path.** Any read, size or
   decode mismatch, missing SD card, or write failure leaves the in-memory
   behaviour identical to HEAD: probe at boot, retry at first render if the
   shallow window cannot spawn.
5. **Cache generations stay consistent.** Because degrades are applied before
   `layoutGenerationHash()` reads `fontFingerprint()`, a restored verdict
   produces the same generation as a freshly measured one for the same faces;
   the reader sees no new re-index on wake.

### Why not the brief's "defer the probe completion"

A background probe that starts at boot and is joined after first paint would
run concurrently with `EpubReaderActivity::loadBook()`'s
`fontLoader.applyRenderMode()` (`src/activities/reader/EpubReaderActivity.cpp`,
after `ttf_->open()`), which calls `setRenderOptions()` on the same faces the
probe rasterizes; a reload also deletes those faces. Without an SDK face
mutex this is a use-after-free/data-race class, and changing the SDK is out of
scope. Rendering first paint before the verdict would put an unmeasured
hinting depth on the 48 KB loop stack — exactly the failure the probe exists
to prevent. Persisting a *measured* verdict avoids both while still removing
the wake-time probe. The deviation is intentional and is recorded here rather
than hidden as an "async probe".

## 3. Lever 2 — one SD stat per chapter entry

`TtfBookRuntime::openChapterCacheInner()` currently calls
`cacheStorage_.exists(cacheName_)` (`src/activities/reader/TtfBookRuntime.cpp:175`)
and then `PageCacheReader::open()` on the same name. `PageCacheReader::open()`
already calls `storage.fileSize(name)`, returns `NotFound` for a missing/short
file, and validates magic/version/generation/footer before serving any page
(`freeink-sdk/libs/book/FreeInkBook/src/cache/PageCache.cpp:489`). The
pre-check is therefore a duplicate SD operation on every wake chapter entry.
Remove only that pre-check; keep the existing unconditional
`openChapterCache ... ms=... readAt=...` telemetry so the soak can still
separate SD cost from raster/refresh. No FIBP state (`shouldChainPrefetch`,
`chainDepth_`, the one-entry window), session, worker claim or cache keying
changes.

Host pin: `PageCacheReader::open()` on a missing cache returns `NotFound`
without calling `CacheStorage::exists()`; existing warm/partial/stale tests
still pass.

## 4. Lever 3 — one SD stat per successful `loadBook()`

`Epub::load()` calls `setupCacheDir()` on the cache-build path
(`lib/Epub/Epub.cpp:687`) and the warm cache path can only have succeeded with
the directory already present. `EpubReaderActivity::loadBook()` calls
`epub->setupCacheDir()` again after a successful load
(`src/activities/reader/EpubReaderActivity.cpp:992`), which performs another
`Storage.exists(dir)` on every wake. Remove the post-load call only; keep the
`uncached` check and its indexing popup, legacy-cache migration, cover worker,
TTF runtime reserves and progress open untouched. Cold EPUB and TXT/MD builds
still get their directory from `Epub::load()` / `Txt` build paths.

## 5. Rejected alternatives

| Alternative | Why rejected |
| --- | --- |
| Async probe joined after first paint | Concurrent `setRenderOptions()`/face deletion vs rasterization; would need an SDK face mutex. First paint would use an unmeasured hinting depth. |
| Move boot load into reader entry | Shifts cost between stages without reducing it, and re-creates the fragmented-window finding the boot family ADR rejected. |
| Cache verdict by family name / load count | Unsound: hinted depth is a property of exact face bytes and body size; see `2026-10-22-hint-probe-boot-family.md` §2. |
| PSRAM probe task stack | Recorded non-goal of `2026-10-22-hint-probe-scheduling.md` §2; not renegotiated. |
| Skip boot UI-fallback registration | Only moves FT face construction to `ReaderActivity::onEnter()`; total wake cost unchanged and CJK UI text could regress on the first paint. |
| Persist/alter book cache paths or generations | Cache-path identity changes reset reading positions — data-loss class and explicit non-goal. |
| Change Quick Resume frame handling | Non-goal; the retained panel image already avoids a full clear. |

## 6. Verification plan

Per lever: backgrounded `pio run -e x4pro_profile` and `pio run -e default`
(SUCCESS line in a task log), full host ctest, scoped cppcheck and
`./bin/clang-format-fix`; the first-render lever also runs the
`test/ttf_reader_runtime` suite. Final gate: full ctest, bare formatter,
`./bin/cppcheck-check`, design index `--check`, and an audit that FIBP
scheduling, Quick Resume save/restore and `ensureLoaded` fingerprint reuse
remain untouched.

Owner device check (same book, warm chapter cache, Quick Resume on): flash
`x4pro_profile`; capture `[PROF]` lines before/after. Expected deltas are
`boot_display dur` down when the verdict record is present (probe lines absent
on the second and later wakes), one fewer `openChapterCache ... readAt=`
operation per chapter entry, and no change to `loadBook`, `ttf_open`,
`progress_load` or first-page raster. First wake after a firmware/face change
must still show the full probe and, only if unmeasurable, exactly one retry.
Verify hinting is visually unchanged, settings font change still re-probes,
and C3 `default` firmware boots as before.
