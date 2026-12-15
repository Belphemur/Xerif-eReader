# Wake → first readable page: stage map (X4 Pro TTF reader)

Round 1 of the wake-resume campaign. This document records the code path and
the telemetry added to measure it; it makes no timing claims. All durations
come from the owner's device soak (see §3 for the extraction recipe). No
optimization is implemented here, and no new design record is needed: this is
instrumentation of an existing path.

Scope: the X4 Pro dev env `x4pro_profile` (`platformio.ini:659-697`) defines
`-DBOOK_PROFILE -DLOG_LEVEL=2 -DENABLE_SERIAL_LOG` together with
`CROSSPOINT_TTF_READER`, `BOARD_HAS_PSRAM`, and the native-TTF flags. Deep-sleep
wake is a chip reset: `enterDeepSleep()` (`src/main.cpp:880`) →
`powerManager.startDeepSleep()` → reset → `setup()` (`src/main.cpp:1106`) →
`goToReader(APP_STATE.openEpubPath)` (`src/main.cpp:1546`). The whole open
pipeline runs again; Quick Resume changes the panel/frame handling, not the
open pipeline.

## 1. Stage map (post-instrumentation anchors)

`start` / `dur` pairs share one `phase` name; a line carrying only `dur` is a
milestone whose implicit start is chip reset or setup entry (noted below).

| Phase | Anchor | What it brackets | Expected cost class |
| --- | --- | --- | --- |
| `wake_to_setup` | `src/main.cpp:1106-1134` | Setup entry → first serial-ready log line. The 250 ms USB-serial wait in `src/main.cpp:1121-1128` is inside this stage on dev builds. `dur=` is setup-entry-relative; the log line's own `[ms]` prefix is reset-relative. | Serial/startup fixed cost |
| `wake_reason` | `src/main.cpp:1197-1201` | Setup entry → wake-reason read, annotated with `gpio.getWakeupReason()` (`lib/hal/HalGPIO.cpp:473`). Same setup-entry origin as `wake_to_setup`; its `[ms]` prefix is reset-relative. Reads the existing value; no second read. | Milestone only |
| `boot_pre_display` | `src/main.cpp:1433` | Setup entry → display setup: `Storage.begin()`, APP_STATE/SETTINGS/RECENT_BOOKS/KOREADER/OPDS loads (`src/main.cpp:1277-1318`), clock/trusted-time, `bleturner::begin()` (`src/main.cpp:1324`). | SD I/O bound (small files) + CPU |
| `boot_display` | `src/main.cpp:1434-1441` → `setupDisplayAndFonts()` `src/main.cpp:1023-1091` | `display.begin(seamless)` (`src/main.cpp:1037`), renderer/font-cache registration, `sdFontSystem.begin()` (`:1065`), `fontLoader.begin()` + `selectFamily()` (`:1073-1084`), `ttfUiFallback.update()` (`:1090`) and the first `ensureLoaded()` it triggers. | CPU + SD font reads + PSRAM allocation + hint-probe task |
| `reader_open` | `src/main.cpp:1543-1548` → `ActivityManager::goToReader()` `src/activities/ActivityManager.cpp:380`, `replaceActivity()` `:282-294` | Reader construction, `onEnter()`, `loadBook()` and all nested open stages. At boot there is no current activity, so `replaceActivity()` calls `onEnter()` synchronously (`src/activities/ActivityManager.cpp:293`); this is the outer stage, not a disjoint slice. | SD I/O + CPU (container) |
| `reader_ctor` | `src/activities/reader/ReaderActivity.cpp:36-57` | `ReaderActivity::create()` allocation + `EpubReaderActivity`/`XtcReaderActivity` constructor only. | CPU/allocation |
| `font_ensure` | `src/activities/reader/ReaderActivity.cpp:100-111` | `sdFontSystem.ensureLoaded(renderer)` in `ReaderActivity::onEnter()`, before `loadBook()`. The other call site (`src/activities/reader/EpubReaderActivity.cpp:7922-7926`) belongs to an in-reader font change, not wake. On TTF boards the cpfont body is compiled out (`src/SdCardFontSystem.cpp:103-112`), leaving only a possible registry re-discovery. | Usually low on X4 Pro |
| `loadBook` (existing) | `src/activities/reader/EpubReaderActivity.cpp:953-969`, EPUB load at `:961` | EPUB object, legacy-cache migration, `Epub::load()`. Existing line uses `load_dur=`; its value is milliseconds despite the `us` label — read it as ms. | SD I/O + DRAM |
| `ttf_open` | `src/activities/reader/EpubReaderActivity.cpp:1035-1046` → `src/activities/reader/TtfBookRuntime.cpp:82-138` | `ttf_->open()` only: book source, arena allocation, catalog open from SD, and catalog build if the cached catalog is absent/stale (`TtfBookRuntime.cpp:99-137`). The existing `TTFB Catalog open` line at `:137` remains. `ok=` reports the call result. | SD I/O + CPU |
| `progress_load` | `src/activities/reader/EpubReaderActivity.cpp:1080-1088` | `progressManager.openBookTtf()` plus `loaded=` verdict. | SD I/O (small) |
| `chapter_cache` (existing) | `src/activities/reader/TtfBookRuntime.cpp:156-176`; first wake call at `src/activities/reader/EpubReaderActivity.cpp:4184` | One chapter-cache open/close, reported with `ms=` and `readAt=` by the existing unconditional `TTFB openChapterCache` line. Not duplicated by this round. | SD I/O bound |
| `first_render` | `src/activities/reader/EpubReaderActivity.cpp:3069-3088` → `renderBookTtf()` `:4004`, `ttfCommitFrame()` `:4713` | First render pass that reaches `lastRenderCompleteMs != 0` (`EpubReaderActivity.cpp:4771`, `:4813`): layout generation, cache/probe, page paint, chrome, and display commit. The `dur=` milestone is emitted at the `lastRenderCompleteMs` assignment (not after post-commit wrapper work); its `[ms]` prefix is reset-relative. | CPU (FT raster) + display refresh bound |
| `renderContents` (existing) | `src/activities/reader/EpubReaderActivity.cpp:3576-3583` | Legacy bitmap path only. `ERS Rendered page in %dms` is `LOG_DBG`, but `LOG_LEVEL=2` **does** emit it in this dev env (`lib/Logging/Logging.h:63-66`). The TTF wake path has no equivalent, which is why `first_render` was added. | Legacy cross-check |
| `prefetch_cache_hit` (existing) | `src/activities/reader/EpubReaderActivity.cpp:1346` | Legacy `Section` prefetch only; `LOG_DBG`, emitted at `LOG_LEVEL=2`. The TTF path uses `openPrefetch()` (`src/activities/reader/TtfBookRuntime.cpp:416`), not this log. | Cross-check only |

Nested phases overlap (`reader_open` contains `reader_ctor`, `font_ensure`,
`loadBook`, `ttf_open`, and `progress_load`); do not sum them as disjoint.

## 2. Cost classes and mechanism

- **Serial/startup** (`wake_to_setup`, `wake_reason`): setup-entry-relative
  `dur=` timing; line prefixes are reset-relative `millis()`. The first line
  can only appear after `Serial.begin()` and the dev USB-serial wait
  (`src/main.cpp:1121-1134`). It brackets setup entry→serial availability, not
  reset→serial or the physical button press itself; the button edge that
  caused `WakeupReason::PowerButton` is classified at `src/main.cpp:1197`.
- **SD I/O bound** (`boot_pre_display`, `loadBook`, `ttf_open`,
  `progress_load`, `chapter_cache`): every wake reloads persisted state and
  reopens the book/catalog/progress/page-cache files. `openChapterCache()`
  explicitly counts `readAt` calls per call
  (`src/activities/reader/TtfBookRuntime.cpp:156-164`); the catalog is opened
  from the SD cache and rebuilt only when absent/stale (`:99-137`).
- **CPU + allocation** (`boot_display`, `reader_ctor`, `font_ensure`):
  `setupDisplayAndFonts()` loads the selected native-TTF family before the UI
  sync; `ttfUiFallback.update()` calls `fontLoader.ensureLoaded()`, which can
  load up to four faces and settle the hint probe at that shallow-heap window
  (`src/BookFontLoader.cpp:804-911`, `src/TtfUiFallback.cpp:46-76`). The boot
  `selectFamily()` is deliberate (design
  `docs/design/2026-10-22-hint-probe-boot-family.md`): moving the probe into
  the fragmented post-open heap previously degraded hinting. Do not "fix"
  this without re-running that evidence.
- **Display refresh bound** (`first_render`): `renderBookTtf()` paints into
  the retained framebuffer and `ttfCommitFrame()` performs the gray/B&W plane
  walk and `displayWithRefreshCycle()`; async panels are joined by
  `renderer.waitRefreshComplete()` (`src/activities/reader/EpubReaderActivity.cpp:4801-4811`).
  The stage ends when `lastRenderCompleteMs` is set (`:4771` / `:4813`), the
  same flag the reader uses to gate idle work (`:1411`).

### Quick Resume / retained-frame interplay

At sleep, `enterDeepSleep()` sets `APP_STATE.showBootScreen = false`
(`src/main.cpp:905`) and, for Quick Resume modes, saves the complete
framebuffer plus an Adler-32 trailer to `/.crosspoint/sleep_frame.bin`
(`src/main.cpp:540-606`, save call `:918`). `SleepActivity::onEnter()`
returns through `renderLastScreenSleepScreen()` for Quick Resume
(`src/activities/boot_sleep/SleepActivity.cpp:1025-1034`, `:1722`), leaving
the panel image in place. At wake, `BootResume::SplashlessWake` restores that
file with `loadSleepFrameBuffer()` (`src/main.cpp:1465-1483`, implementation
`:608-640`): a full-frame SD read plus checksum validation. On X4 Pro the
panel keeps its frame across reset, so the restored buffer is the baseline for
one fast first paint; the explicit `allowFastInitialReaderRefresh = true` is
X3-only (`src/main.cpp:1472-1477`). If no valid frame exists,
`needsWakeRefresh = true` (`:1478-1482`) and the first Home/reader paint must
clean the panel. Either way, the EPUB/TTF/progress/chapter open still runs in
full on every wake — Quick Resume does not short-circuit those stages.

## 3. What the instrumentation measures / soak parsing

New lines use `LOG_INF("PROF", ...)`:
`phase=<snake_name> start` at the bracket opening, then
`phase=<snake_name> dur=<ms> [fields]` at the close (`first_render` is a
milestone emitted at its commit assignment). Milestone lines carry only `dur`
and are identified in §1. All new lines are inside
`#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)`; they use only stack
`uint32_t`/`bool` temporaries, do not allocate, and change no control flow.
They themselves add no SD I/O, but `logPrintf()` also forwards every line to
the optional SD log sink when `SETTINGS.sdDebugLog` is enabled
(`lib/Logging/Logging.cpp:85`), where a buffer-full append can synchronously
write and sync the log file (`lib/Logging/LogFileSink.cpp:39,164-170`). Keep
**SD Debug Log disabled** during a soak so the measured stages are free of
that SD work. `ttf_->open(...)` was assigned to a local `bool` solely to time
the call without running its branch work inside the measured window.

`logPrintf()` prefixes each message with `[<millis>] [INF] [PROF] `
(`lib/Logging/Logging.cpp:43-84`), so a serial soak can be reduced to:

```sh
grep -E \
  '\[PROF\] phase=(wake_to_setup|wake_reason|boot_pre_display|boot_display|reader_open|reader_ctor|font_ensure|ttf_open|progress_load|first_render|loadBook|prefetch_cache_hit)|\[TTFB\] (Catalog open|openChapterCache)' \
  serial.log
```

This single filter keeps both `[PROF]` lines and the required `[TTFB]` lines
(`Catalog open`, `openChapterCache`). Normalize the reset-relative timestamp
for a timeline:

```sh
awk '/\[(INF|DBG)\] \[(PROF|TTFB)\] /{ms=$1; gsub(/[^0-9]/,"",ms); $1=""; \
     sub(/^ *\[(INF|DBG)\] /,""); printf "%8s %s\n",ms,$0}' serial.log
```

Read the result as follows:

1. `wake_to_setup dur` = setup entry → first serial line; `wake_reason` shares
   that setup-entry origin and adds the classified wake cause. The line's
   `<ms>` prefix is a separate reset-relative timestamp.
2. Pair `phase=X start` with the next `phase=X dur=...` for a stage cost.
   `boot_pre_display` and `wake_to_setup` are milestones, not pairs.
3. `<ms>` on the `phase=first_render dur=...` line = reset → first readable
   page (emitted when `lastRenderCompleteMs` is set); its `dur=` = time from
   the first render-wrapper entry to that commit.
4. `reader_open` is the outer container; subtract/compare nested phases
   rather than adding them.
5. Existing `TTFB Catalog open`, `TTFB openChapterCache ... ms=... readAt=...`,
   `PROF phase=loadBook ...`, and (legacy path)
   `PROF phase=prefetch_cache_hit ...` are kept verbatim and can be joined by
   timestamp.

Owner soak procedure: flash `.pio/build/x4pro_profile/firmware.bin`, confirm
**SD Debug Log is disabled** (`SETTINGS.sdDebugLog = 0`),
start the serial capture before pressing Power, wake from a book with Quick
Resume enabled and with a warm chapter cache, then paste the filtered log into
the addendum below. No measured values are asserted in this report.

### Owner soak addendum (to be pasted by the owner)

_Pending device soak. Insert filtered `[PROF]` lines here; round 2 will use
these timings to choose a target stage._

## 4. Candidate optimizations for round 2 (ranked proposal)

Ranking = expected cost class × frequency on this path (every wake), using
only the stage coverage above. These are proposals for the owner to vet, not
changes made in this round.

1. **`boot_display` font load / probe** — `src/main.cpp:1065-1090`,
   `src/BookFontLoader.cpp:804-911`, `src/TtfUiFallback.cpp:46-76`.
   Runs on every wake, includes up to four face loads (SD reads + PSRAM/DRAM
   arenas) and a blocking hint-probe completion. Highest expected impact if
   `boot_display dur` dominates. Constraint from evidence: the probe is
   intentionally at this shallow-heap window and the reader family is selected
   before it; any redesign must re-check the verdict-key and stack findings in
   `docs/design/2026-10-22-hint-probe-boot-family.md`.
2. **`first_render` chapter-cache reopen + raster + panel refresh** —
   `src/activities/reader/EpubReaderActivity.cpp:4004`, `:4133`, `:4184`,
   `:4707`, `:4801-4811`; `src/activities/reader/TtfBookRuntime.cpp:156-176`.
   Every wake pays one chapter-cache open and one full page paint/refresh.
   The existing `openChapterCache ... ms=... readAt=...` line separates SD
   cost from raster/refresh cost inside `first_render`.
3. **`reader_open` / `loadBook` EPUB open** —
   `src/activities/reader/EpubReaderActivity.cpp:898-966`. Every wake rebuilds
   the `Epub` object, probes/migrates the cache directory, and calls
   `Epub::load()`; the existing `PROF phase=loadBook` line quantifies it.
   DRAM pressure here also affects the later prefetch worker reservation
   (`EpubReaderActivity.cpp:900-926`).
4. **`boot_pre_display` persisted-state reads** — `src/main.cpp:1277-1324`
   (APP_STATE, SETTINGS, recents, stores, theme, BLE). Aggregate is measured;
   if high, round 2 can add finer-grained telemetry before changing anything.
5. **`ttf_open` catalog** — `src/activities/reader/TtfBookRuntime.cpp:82-138`.
   SD read of the catalog cache (and a build if stale) plus arena setup. The
   existing `TTFB Catalog open` line already distinguishes this from the
   enclosing `ttf_open` bracket.
6. **`progress_load`** — `src/activities/reader/EpubReaderActivity.cpp:1080-1088`.
   One small progress record read; unlikely to dominate, but now measured.
7. **`font_ensure` on the X4 Pro TTF path** — `src/activities/reader/ReaderActivity.cpp:100-111`,
   `src/SdCardFontSystem.cpp:103-112`. The cpfont body is gated out on TTF
   boards, so this should be near-no-op; do not optimize on intuition if the
   `dur` line is small.

### Cross-check: stages already fast by design

- **FIBP background build / cache hit**: the worker's stack is reserved before
  the EPUB open (`src/activities/reader/EpubReaderActivity.cpp:900-926`),
  started/notified from `updateFibpWorker()` (`:5789-5865`), and
  `openPrefetch()` serves a prebuilt spine cache
  (`src/activities/reader/TtfBookRuntime.cpp:416`). Its 15%-remaining trigger
  and the prerender/fast-display passes (`:4136-4146`) already avoid a
  foreground chapter build in the common case. Do not re-implement chapter
  prefetch in round 2 without soak evidence that the cache is cold.
- **Legacy prefetch telemetry**: `PROF phase=prefetch_cache_hit`
  (`src/activities/reader/EpubReaderActivity.cpp:1346`) belongs to the
  `Section` path; its presence/absence says nothing about TTF FIBP.
- **Font-loader reuse**: `ensureLoaded()` short-circuits a clean loaded family
  (`src/BookFontLoader.cpp:804-806`), hint verdicts are re-applied for the same
  face fingerprint (`:896-911`), and `ttfUiFallback` has a fingerprint-level
  negative cache (`src/TtfUiFallback.cpp:66-84`). Repeated calls are already
  cheap; a large `font_ensure` or `boot_display` value would mean a real
  reload/probe, not a missing cache for its own sake.
- **Quick Resume frame**: the retained panel image and single fast first paint
  (`src/main.cpp:1465-1483`) already avoid a full clear on the normal wake.
  Only a `needsWakeRefresh` wake (missing/corrupt frame) should take the clean
  path; do not optimize the clear path based on cold-boot logs.

## Host synthetic benchmarks (2026-12-14 follow-up)

`test/wake_resume_bench/WakeResumeBench` is an opt-in host executable
(`-DCROSSPOINT_BUILD_BENCH=ON`, never a ctest case). It links the real
FreeInkBook layout/page-cache/catalog sources and the FreeType backend, exactly
as `test/fibp_bench/` does, and measures wall-clock `std::chrono` durations.

Methodology: the committed `test/epubs/font-prewarm-benchmark.epub` fixture and
its largest spine item (`OEBPS/mixed.xhtml`, spine 1, 25 pages at 480x800 with
an 18 px base size) stand in for the resume chapter. The face-load stage loads
Atkinson Hyperlegible Next (`test/fixtures/fonts/...`) and DejaVu Sans
(`freeink-sdk/libs/font/FreeInkFont/test/fixtures/fonts/DejaVuSans.ttf`), the
same fixture files used by `hint_mem_bench`. Cache files go to a per-run
`ScopedTempDir` through a disk-backed `CacheStorage`, so catalog and `.fibp`
opens read real files. Every reported stage performs one discarded warmup
repetition, then N=5 timed repetitions; medians/min/max are microseconds.
`catalog_build` is a one-time cold-path setup (reps=1). `fibp_build` runs a
real `ChapterLayout` pass into `PageCacheWriter`; each timed repetition writes
its own cache file, and `fibp_cache_open` times only `PageCacheReader::open()`
on those finished warm files. `first_page_layout` reuses one warm FT face and
FontChain, lays out the chapter, renders its first page into a 480x800 1-bit
framebuffer from the `PageSink` callback, and stops after that page; display
refresh, SD drivers, PSRAM and FreeRTOS scheduling are absent.

Raw output (verbatim, `./build/wrb/wake_resume_bench/WakeResumeBench`):

```text
bench stage=catalog_build median_us=214 min_us=214 max_us=214 reps=1
bench stage=catalog_open_zip median_us=3 min_us=3 max_us=6 reps=5
bench stage=catalog_open_book median_us=36 min_us=35 max_us=70 reps=5
bench stage=font_face_load median_us=14 min_us=10 max_us=15 reps=5
bench stage=fibp_build median_us=21542 min_us=21397 max_us=22946 reps=5
bench stage=fibp_cache_open median_us=27 min_us=21 max_us=40 reps=5
bench stage=first_page_layout median_us=1780 min_us=1746 max_us=1869 reps=5
fixture: epub=/home/balor/workspace/eink/crosspoint-x-reader/_worktrees/wake-resume-bench/test/../test/epubs/font-prewarm-benchmark.epub chapter=OEBPS/mixed.xhtml spine=1 pages=25 font=/home/balor/workspace/eink/crosspoint-x-reader/_worktrees/wake-resume-bench/test/../test/fixtures/fonts/atkinson-hyperlegible-next/AtkinsonHyperlegibleNext-Regular.otf ink_bits=54851
```

Interpretation is **ordering only**. These are x86/DDR and host-filesystem
numbers; they are not device estimates and cannot be added to the device stage
map. The host ordering is: full chapter `fibp_build` (cold path) far above
first-page layout+paint, which is far above warm catalog/`.fibp` opens, which
are above face-load and raw ZIP-directory open. `catalog_build` is measured for
completeness but is not a wake stage when the catalog cache is warm. An earlier
run of the same binary differed in catalog-open and build medians (145/16/145
vs 214/36/214 us respectively) while preserving the same ordering; treat such
host scatter as noise, not a regression.

Device-soak cross-check candidates, in stage-map terms:

- `ttf_open` catalog portion — compare host `catalog_open_book` against the
  existing `TTFB Catalog open` line; SD read count and arena quality dominate
  on device.
- `chapter_cache` — compare host `fibp_cache_open` against
  `TTFB openChapterCache ... ms=... readAt=...`; the host filesystem hides SD
  seek/open cost.
- `first_render` — the host `first_page_layout` bounds the layout+raster part,
  not the retained-frame paint or `ttfCommitFrame()` refresh. Keep the device
  `dur=` line authoritative.
- `boot_display` — the host `font_face_load` is only FT face construction; it
  does not cover four-face family loading, SD reads, PSRAM arenas or the hint
  probe. A large device `boot_display dur` still needs the device evidence.
- `fibp_build` / `catalog_build` are cold-path references: device wake should
  hit warm caches, so a device soak showing cold builds would invalidate the
  warm-prefetch assumption in §4 rather than validate these host numbers.

Not benchmarkable on host: `wake_to_setup`, `wake_reason`, `boot_pre_display`,
`reader_ctor`, `font_ensure`, `loadBook`, `ttf_open`'s SD source/arena work,
`progress_load`, Quick Resume `sleep_frame.bin` restore, the first panel
refresh/commit inside `first_render`, and prefetch-worker scheduling. They
depend on reset/serial timing, firmware HAL/SD/PSRAM behavior, display refresh
or FreeRTOS, none of which this host executable instantiates.
