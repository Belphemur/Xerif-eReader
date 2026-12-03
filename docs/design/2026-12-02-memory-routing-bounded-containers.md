# Memory routing — one allocation funnel, bounded containers (analysis-driven)

Status: Accepted — implemented in PR #361 (squash bd523e460)

Date: 2026-12-02

## Context

A supervised read-only audit (job `psram-audit`, 2026-12-02, session
`2026-12-02T17-11-57-355Z_01a237bd-d4aa-73f5-8e3e-ff8a07e6a443`, report embedded
in the Appendix) inventoried `src/` and `lib/` and found:

- 85 raw allocation call sites plus 5 `HalMemory::allocatePsram()` sites.
- 106 `BOARD_HAS_PSRAM` conditionals; only **8 lines in 3 sites** are
  allocation-specific. The rest are design gates (a feature exists only on
  PSRAM boards) and must stay even after allocation routing is unified.
- On S3, `malloc`/`new` above 4 KiB already routes to PSRAM via the pinned
  sdkconfig (`CONFIG_SPIRAM_USE_MALLOC=1`,
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`, evidenced at
  `lib/BlePageTurner/src/RadioPolicy.h:63-76`). The real DRAM relief is in
  **sub-4 KiB buffers and count-scaling container nodes**, which are
  DRAM-resident today: a 512 B deque node or a 12 B-per-page LUT entry never
  reaches the PSRAM threshold, so long chapters and large fonts slowly eat
  internal DRAM and raise fragmentation/exhaustion risk on the hot render path.

The board-fact correction from the audit also lands here: picco
(`platformio.ini:991-1004`) **does** define `BOARD_HAS_PSRAM`; the no-PSRAM
baseline is the C3 `[env:default]` (`platformio.ini:422-435`). Local
no-PSRAM gates for this campaign therefore build `default`, not picco.

The owner directive (2026-12-02): implement the findings that make sense, with
good tests, judged against the DRY > SOLID > KISS philosophy, reducing
fragmentation/exhaustion risk with minimal performance impact.

## Decision

D1. **Route the three allocation-gating `#ifdef BOARD_HAS_PSRAM` sites through
`Memory.h`** (F1 `Epub::ZipFileCache` `Epub.cpp:573-584/1882-1896`,
F2 `Section::BuildContext` `Section.cpp:414-433`, F3 `HomeActivity` cover
snapshot `HomeActivity.cpp:409-451`). DRAM relief is zero (buffers are already
PSRAM-resident); the win is the owner's single-allocation-API mandate — one
funnel, one caps-aware free path, no hand-written `heap_caps_*`/`free` pairs.
Deleter shape follows the repo's stateless-struct-deleter pattern
(`psram-allocator-patterns` reference: EBO, no function-pointer deleters,
alloc/free pool-match). Where a site's fallback-to-DRAM via the pool pair would
change semantics (F1 wants PSRAM-only residency), keep the residency intent
explicit in the code and note it in tests.

D2. **Fix the sibling divergence F4** (`Epub.cpp:1536` encrypted-item
`malloc` vs its `poolMalloc` sibling at `ZipFile.cpp:476`): route through
`poolMakeBytes`. Sub-4 KiB decrypted items move off DRAM; >4 KiB behavior is
unchanged (sdkconfig already routes them). No size cap is added here — that is
a separate CWE-400 decision, not smuggled into a routing fix.

D3. **Funnel `InflateReader`'s 32 KiB ring (F5)** through
`poolMakeBytes`/`poolFree`, keeping the explicit `memset`
(`InflateReader.cpp:31`) because pool bytes are uninitialized.

D4. **Bound and route the count-scaling DRAM containers** — the actual
fragmentation/exhaustion finding:
- F6 `Section::BuildContext::lut` deque (`Section.h:42-55`): switch to
  `std::deque<PageLutEntry, PoolAllocator<PageLutEntry>>` **with a hard
  reserved bound** (`ReservedPoolAllocator` + a checked `tryAllocate` /
  pre-reserve contract, `Memory.h:112-200`). The null-on-OOM allocator return
  must never reach a container insert under `-fno-exceptions`; the bound is the
  SOLID guard that makes the routing safe, not an optional nicety.
- F7 `SdCardFont` typed arrays: one atomic migration of the file's
  `new (std::nothrow) T[]`/`delete[]` pairs to a single
  `makePoolArray<T>` helper backed by `poolMakeAlignedBytes`, all free paths in
  the same change (partial migration is the mismatched-deleter bug class the
  audit flagged).
- F8 `ChapterHtmlSlimParser::anchorData` deque: same bounded
  `PoolAllocator` treatment as F6, or explicitly deferred if the bounded
  anchor contract cannot be settled — defer with a note rather than ship an
  unbounded null-return allocator.

Hot-path exclusions are binding: no PSRAM residency added to
`FontDecompressor::getBitmap` buffers, `TtfImageCache` error-diffusion rows,
`GfxRenderer` BW chunks, or XTC page buffers (F10–F13), and worker stacks/TCBs
stay internal-DRAM (F20). Those sites stay as-is by design; the Appendix's
leave-alone table is the authority.

D5. **The audit report is the evidence record.** The full report lives in the
Appendix of this file; per-finding file:line citations refer to the tree at
develop `33bf24db5`.

## Alternatives considered

- **Convert everything the audit lists** (all 23 findings): rejected — the
  leave-alone sites are hot-path or hardware-mandated; converting them trades
  page-turn latency for API uniformity. KISS: deletion/abstention over
  re-architecture where the mechanism is already correct.
- **Vector-with-reserve instead of bounded deque (F6)**: rejected — a 24 KB
  contiguous block is unaffordable on C3 DRAM; the deque's small-node shape is
  the deliberate design (header comment at `Section.h:44-47`). The bound fixes
  the actual risk (unbounded growth + null allocator return), the container
  shape stays.
- **`makeUniqueNoThrowPsram` everywhere including F16
  `HalMemory::allocatePsram` sites**: deferred — those sites' no-DRAM-fallback
  contract is load-bearing (worker scratch, gray planes degrade instead of
  draining DRAM); migrating them is mandate-consistency only and deserves its
  own pass after the bounded-container work proves out.

## Consequences

- DRAM relief on X4 Pro is concentrated in F6/F7/F8: ~12 KB per 1000-page
  chapter build (F6), 2–48 KB per loaded font/style (F7), tens of KB for
  anchor-heavy chapters (F8). F1–F5 give 0 new relief but remove 8 lines of
  allocation-specific `#ifdef` and three hand-written cap-matched free paths.
- Non-PSRAM C3 behavior must be unchanged where it is correct today (SD
  streaming fallbacks, BMP-only sleep art, synchronous covers). The C3
  `default` env build is the local gate for every PSRAM-conditional edit
  (psram-conditional-ci-class rule), plus x4pro.
- Verification contract (from the audit's §4, binding for the implementation
  round): build both board classes sequentially, full host `ctest`, gate/
  allocator parity read as one unit, both free paths per converted allocation,
  explicit zero-init where pool bytes replace zeroed memory, OOM-injection
  proof for F6/F8 (null allocator must surface as a clean build-failure/status,
  never abort), and serial `[MEM]` delta evidence for F6/F7 on device.
- Design doc lands on develop BEFORE the implementation worktree is created;
  the as-built reconciliation pass follows the squash per the
  xerif-adr-records rule.

## Appendix — psram-audit report (verbatim)

# PSRAM / `Memory.h` allocation audit — read-only

Scope: `src/` and `lib/` only (the `freeink-sdk` submodule was not audited except for
cross-boundary notes). No files in the repository were changed; no builds, formatting,
flash, commits, pushes or PRs were run. Session facts: Linux, branch `invest/psram-audit`,
clean `git status --short`, SDK gitlink `5b6412a29d9f09a1f9472d307e31c5be7d4fb18f`.

## Board-fact correction (affects the brief's premise)

The brief says "picco/C3-class = no PSRAM". Repository evidence differs:

* `platformio.ini:991-1004` defines `[env:picco]` with
  `board = esp32-s3-devkitc1-n16r8`, `board_build.mcu = esp32s3`, `dio_opi` memory and
  `-DBOARD_HAS_PSRAM`. `picco-gh_release` and `picco-gh_release_rc` carry the same flag
  (`platformio.ini:1015-1028`, `1037-1050`).
* The actual no-PSRAM C3 baseline is `[env:default]` (`platformio.ini:422-435`, extended
  from `firmware_tuned_c3`, `FREEINK_DEVICE_X3/X4`, `FREEINK_BOOK_SMALL`) and the matching
  `[env:cppcheck]` (`platformio.ini:446-460`); neither defines `BOARD_HAS_PSRAM`.
* S3 PSRAM envs that do define it include `x4pro` (`platformio.ini:555-567`), `x4c`
  (`platformio.ini:698-707`), `metalio_eink4` (`platformio.ini:638-649`), `papermono`
  (`platformio.ini:838-848`) and the release variants.

Short audit rule used below: **PSRAM-class** = an env with `BOARD_HAS_PSRAM`;
**non-PSRAM** = C3 `default`. Where the brief calls picco non-PSRAM, the report cites the
build flag instead of silently adopting the premise.

Evidence for "raw `malloc`/`new` above 4 KiB is already PSRAM-backed on S3" is in-tree at
`lib/BlePageTurner/src/RadioPolicy.h:63-76`: the pinned sdkconfig sets
`CONFIG_SPIRAM_USE_MALLOC=1`, `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096`. Consequently a
`poolMalloc` conversion of an already-large buffer gives **zero additional DRAM relief**;
its value is one allocation funnel, explicit fallback and cap-matched free. The real DRAM
relief is in sub-4 KiB and count-scaling containers.

## 1. Executive summary

Inventory counts (first-party source only; excluding `lib/Memory/Memory.h` internals,
vendored `expat`/`uzlib`/`inflate/src` allocators, tests, comments and false positives
such as the word "new" in a log message at `src/BookFontLoader.cpp:1622`):

* **85 raw allocation call sites**: 19 `malloc(`, 0 `calloc`, 0 raw `realloc`,
  6 `heap_caps_malloc(`, 6 `heap_caps_aligned_alloc(`, 41 `new (std::nothrow)`,
  13 throwing `new`. No raw `strdup`/`ps_malloc`/`heap_caps_realloc` sites exist.
* **5 `HalMemory::allocatePsram()` call sites** (`lib/hal/HalMemory.cpp:22-25` is the
  funnel implementation, not a call site): `src/components/HomeCoverCache.cpp:20`,
  `src/activities/reader/EpubReaderActivity.cpp:6380`,
  `src/activities/reader/ImagePredecodeWorker.cpp:48` and `:76`,
  `lib/EpdFont/SdCardFont.cpp:1578`. Total first-party allocation funnels: **90**.
* One bespoke allocator family worth separate mention: `fiFontMalloc`/`fiFontRealloc`
  behind a size header in `lib/EpdFont/ComplexShaper.cpp:76-123` (budgets and cache sizes
  are PSRAM-gated at `lib/EpdFont/ComplexShaper.cpp:33-56`, `:144-150`, `:213-219`).
* **106 preprocessor `BOARD_HAS_PSRAM` conditionals** and **37 runtime PSRAM references**
  (`psramFound`, `ESP.getFreePsram/MaxAllocPsram`, `HalMemory::getPsramHeap`). All are
  classified in §3 and §4.
* Of the 106 conditionals, **8 lines in 3 sites are allocation-specific** and can lose
  their `#ifdef` once allocation routing moves into `Memory.h`:
  `lib/Epub/Epub.cpp:573`, `:1882`, `lib/Epub/Epub.h:210`, `:219` (one site);
  `lib/Epub/Epub/Section.cpp:414`, `:422`; `src/activities/home/HomeActivity.cpp:409`, `:440`.
  Others that contain allocations are **design gates** (feature/algorithm exists only on
  PSRAM boards); their `#ifdef` must stay even if the allocation inside is routed through
  `Memory.h`.
* Verdicts below: **7 worth doing**, **5 marginal**, **11 leave-alone**.

Ordered by expected DRAM relief on X4 Pro (honest: most entries are route-only because
the current path already lands in PSRAM):

1. `Section::BuildContext::lut` deque nodes — ~12 B/page in ~512 B DRAM chunks
   (`lib/Epub/Epub/Section.h:42-55`); up to ~12 KB DRAM per 1000 pages recoverable.
2. `SdCardFont` typed arrays — count-scaling, up to 48 KB per shared interval table
   (`lib/EpdFont/SdCardFont.cpp:140-145`, `:963`, `:980`).
3. `ChapterHtmlSlimParser::anchorData` deque — count-scaling per anchor
   (`lib/Epub/Epub/parsers/ChapterHtmlSlimParser.h:212-216`); marginal because of OOM
   semantics.
4. Encrypted EPUB item buffer — sub-4 KiB part moves off DRAM; larger part already PSRAM
   (`lib/Epub/Epub.cpp:1536` versus `lib/ZipFile/ZipFile.cpp:476`).
5. Three allocation-specific `#ifdef` sites and `InflateReader`'s 32 KiB ring — 0 new
   relief, but remove duplicated caps routing and make non-PSRAM fallback explicit.

Already-routed sites explicitly **not** re-audited as candidates: PR #359 pool pair
(`lib/Memory/Memory.h:92-108`, `:112-200`, `:237-244`, `:253-266`), issue-354 CSS parser
pool routing (`lib/Epub/Epub/css/CssParser.cpp:17-50`, `:676-727`,
`lib/Epub/Epub/css/CssParser.h:73`), the ZipFile entry map
(`lib/ZipFile/ZipFile.h:21-30`), in-memory HTML/CSS buffers
(`lib/Epub/Epub/Section.cpp:489-527`, `lib/Epub/Epub.cpp:443-452`), and progress state
(`src/ProgressManager.cpp:58-65`). They are cited where an ungated sibling diverges.

## 2. Numbered findings

Each finding states current shape, classification, proposed API, X4 Pro relief, risk and
verdict. "Relief 0" means the buffer is already PSRAM-resident today; the candidate is
about the owner's single-allocation-API mandate, not a new memory saving.

### F1 — `Epub::ZipFileCache` object: raw SPIRAM `malloc` + hand-written PSRAM deleter
* **Where:** `lib/Epub/Epub.cpp:573-584` (allocation, placement new, `zipCache_->load()`),
  `lib/Epub/Epub.cpp:1882-1896` (`deleteSelfPsram`), `lib/Epub/Epub.h:210-240` (deleter
  alias/member). The map inside is already pool-backed
  (`lib/ZipFile/ZipFile.h:21-30`, measured ~56 KB/465 entries).
* **Current shape:** `#ifdef BOARD_HAS_PSRAM` → `heap_caps_malloc(sizeof(ZipFileCache),
  MALLOC_CAP_SPIRAM)`; on OOM it logs and continues without cache (`Epub.cpp:580-583`).
  The object's map nodes and key strings already use `PoolAllocator`.
* **Classification:** allocation-gating ifdef (wrapped in a design gate: only PSRAM boards
  build a central-directory cache).
* **Proposed API:** `makeUniqueNoThrowPsram<ZipFileCache>()` (`lib/Memory/Memory.h:56-90`)
  or `poolMakeAlignedBytes(alignof(ZipFileCache), sizeof(...))` + placement new + the
  existing `PoolDeleter` (`lib/Memory/Memory.h:208-244`); remove the `#ifdef` around the
  deleter declarations but keep the design gate around `load()` on C3.
* **Relief:** 0 — the object is ~tens of bytes, already in PSRAM; the expensive map is
  already routed.
* **Risk:** `unique_ptr` deleter type changes (`ZipFileCacheDeleter` at `Epub.h:219-220`);
  do not switch to `poolMakeBytes` alone if PSRAM-only residency is wanted, because the
  pool pair falls back to DRAM (`Memory.h:96-99`). Preserve "cache unavailable ⇒ continue
  without cache" (`Epub.cpp:580-583`). No zero-init dependency (constructor sets
  `loaded_ = false`, `Epub.h:174`).
* **Verdict:** **worth** (mandate/DRY; not a DRAM win).

### F2 — `Section::BuildContext`: raw SPIRAM object + compile-time deleter
* **Where:** `lib/Epub/Epub/Section.cpp:414-420` (`BuildDeleter::operator()`),
  `:422-433` (`makeBuild`), `lib/Epub/Epub/Section.h:40-87` (context/deleter definition).
* **Current shape:** PSRAM branch uses `heap_caps_malloc` + placement new; C3 branch uses
  `new (std::nothrow)`; deleter branches `heap_caps_free` vs `::operator delete`.
* **Classification:** allocation-gating ifdef (the surrounding in-memory-parse path is a
  separate design gate at `Section.cpp:463`, `:489-527`, `:665-676`).
* **Proposed API:** `makeUniqueNoThrowPsram<BuildContext>()` inside the `.cpp`, where the
  type is complete, or `poolMakeAlignedBytes(alignof(BuildContext), sizeof(BuildContext))`
  + placement new + stateless `PoolDeleter`; make `BuildDeleter::operator()` call
  `poolFree` unconditionally. `BuildContext` is non-trivial (`std::deque`, strings,
  `PoolBytes`, `unique_ptr<Parser>`), so C3 still needs placement new over an un-gated
  pool block, not a bare cast.
* **Relief:** 0 new for the object; its internal deque is covered by F6.
* **Risk:** destructor visibility (the parser member is only complete in `Section.cpp`,
  `Section.h:70-75`); reverse declaration order must remain (buffers before parser,
  `Section.h:44-47`); pool bytes are not zero-initialized — `BuildContext` initializers
  are explicit today, which already satisfies the pool contract.
* **Verdict:** **worth** (removes one of the three purely allocation-driven ifdefs).

### F3 — Home cover snapshot buffer: `heap_caps_malloc` vs `malloc`, paired `free`
* **Where:** `src/activities/home/HomeActivity.cpp:409-427` (allocate/copy),
  `:440-451` (free), `:50-54` of the class (member lifetime; comment at `:424-426`
  records the cap-matched-free requirement).
* **Current shape:** `#ifdef BOARD_HAS_PSRAM` selects `heap_caps_malloc(needed,
  MALLOC_CAP_SPIRAM)`, else plain `malloc`; the matching `#ifdef` selects
  `heap_caps_free`/`free`. `needed` is a cover-region byte count
  (`HomeActivity.cpp:405-408`), up to one panel framebuffer (~48 KB at 800×480/8).
* **Classification:** allocation-gating ifdef (both branches do the same work).
* **Proposed API:** `PoolBytes coverBuffer = poolMakeBytes(needed)`; `poolFree` via the
  `PoolDeleter` (`lib/Memory/Memory.h:208-217`), deleting both `#ifdef`s.
* **Relief:** 0 — already PSRAM on X4 Pro; unchanged DRAM on C3.
* **Risk:** on PSRAM exhaustion the pool pair falls back to internal DRAM
  (`Memory.h:96-99`); that is faster, not slower, for `copyRegionToBuffer` but changes the
  "PSRAM-only" comment at `HomeActivity.cpp:410-412`. Must update the member type and the
  `coverBufferSize`/`coverBufferStored` bookkeeping together.
* **Verdict:** **worth** (mechanical, removes a duplicated cap-free path).

### F4 — Encrypted EPUB item buffer uses raw `malloc` while its sibling uses `poolMalloc`
* **Where:** `lib/Epub/Epub.cpp:1536-1562` (`malloc(total)`, `free(content)` on decrypt
  or sink failure). Sibling: `lib/Epub/Epub.cpp:1564-1567` delegates to
  `ZipFile::readFileToMemory`, whose buffer is `poolMalloc` (`lib/ZipFile/ZipFile.cpp:476`).
* **Current shape:** `plainSize + trailingNullByte` raw malloc; callers wrap the returned
  pointer in `PoolBytes` (e.g. `lib/Epub/Epub.cpp:443-451`,
  `lib/Epub/Epub/Section.cpp:498-524`), so the free route is already pool-shaped.
* **Classification:** raw allocation, no PSRAM ifdef. Sibling-path divergence, exactly
  the class flagged in the psram-optimizer guidance.
* **Proposed API:** `PoolBytes content = poolMakeBytes(total > 0 ? total : 1)`; return
  `content.release()` to keep the existing `uint8_t*` ABI, or change the function to
  return `PoolBytes` and remove every manual free.
* **Relief:** for blocks >4 KiB, 0 (sdkconfig already routes `malloc` to PSRAM,
  `lib/BlePageTurner/src/RadioPolicy.h:63-66`); sub-4 KiB buffers move from DRAM to
  PSRAM. The allocation is transient (one chapter/CSS/image item).
* **Risk:** no size cap is applied to `decryptor->decryptedSize(path)` at
  `Epub.cpp:1531-1536`; adding a cap here would be a separate CWE-400 change and must not
  be smuggled into a routing fix. Preserve the `trailingNullByte` write
  (`Epub.cpp:1557-1559`) and null-on-OOM behaviour; pool memory is uninitialized but the
  sink fully fills it before use.
* **Verdict:** **worth** (one-line routing fix with real API-consistency value).

### F5 — `InflateReader` 32 KiB ring: explicit `heap_caps_malloc` + manual fallback/free
* **Where:** `lib/InflateReader/InflateReader.cpp:25-32` (SPIRAM attempt then `malloc`),
  `:53-60` (`heap_caps_free`/`free` in `deinit`), `:31` (`memset` of the ring).
* **Current shape:** `#ifdef ESP_PLATFORM` picks `MALLOC_CAP_SPIRAM`, else plain `malloc`,
  with a runtime null fallback; `deinit()` mirrors the split.
* **Classification:** allocation-route ifdef (not a design gate: both paths are the same
  32 KiB dictionary ring).
* **Proposed API:** `poolMakeBytes(INFLATE_DICT_SIZE)` held as `PoolBytes` (or keep the
  raw member and call `poolMalloc`/`poolFree`, which already try SPIRAM then internal RAM
  on PSRAM builds and plain `malloc` elsewhere — `lib/Memory/Memory.h:92-108`).
* **Relief:** 0 on X4 Pro (already SPIRAM); C3 stays DRAM/malloc. Lifetime is per stream
  init, freed in `deinit()`.
* **Risk:** keep the `memset` at `InflateReader.cpp:31` — pool memory is not zeroed. Keep
  the standard-layout cast contract (`InflateReader.cpp:20-22`) by retaining `uint8_t*`.
* **Verdict:** **worth** (pure funnel consolidation).

### F6 — Section LUT deque: count-scaling DRAM nodes inside a PSRAM-resident object
* **Where:** `lib/Epub/Epub/Section.h:42-55` (`std::deque<PageLutEntry> lut`),
  `lib/Epub/Epub/Section.cpp:651` (one `push_back` per completed page).
  `PageLutEntry` is 12 bytes (`Section.h:33-38`); the header comment explicitly says a
  deque is used because a vector doubling past 1024 pages needs 24 KB contiguous.
* **Current shape:** default `std::allocator`; the owning `BuildContext` is PSRAM
  (`Section.cpp:422-430`) but deque node blocks are ~512 B each, i.e. below the S3
  internal-only threshold (`lib/BlePageTurner/src/RadioPolicy.h:63-66`) and therefore
  DRAM-resident.
* **Classification:** growable container, not an ifdef. Session-lifetime during one
  chapter build; count scales with page count.
* **Proposed API:** `std::deque<PageLutEntry, PoolAllocator<PageLutEntry>>`, or a fixed
  bound with `ReservedPoolAllocator` and a checked `tryAllocate` block
  (`lib/Memory/Memory.h:112-200`). A `std::vector<..., ReservedPoolAllocator<...>>` is the
  alternative if a hard max page count exists; a 24 KB contiguous block is affordable in
  PSRAM but not in C3 DRAM.
* **Relief:** roughly 12 B/page, in ~512 B nodes: ~12 KB DRAM per 1000-page chapter;
  grows with the largest book the owner actually reads.
* **Risk:** `PoolAllocator::allocate()` returns null on OOM
  (`Memory.h:136-143`), and a standard container cannot be handed a null node under
  `-fno-exceptions` — so this change **must** include a checked bound/reserve, not an
  unchecked allocator swap. Do not apply it to a hot render-path reader of the LUT; the
  LUT is used at build/commit time.
* **Verdict:** **worth investigating** (largest real DRAM relief, but needs the bounded
  allocation contract designed first).

### F7 — `SdCardFont` typed arrays: raw `new (std::nothrow) T[]` with `delete[]`
* **Where:** helper `ensureArrayCapacity` at `lib/EpdFont/SdCardFont.cpp:157-168`; direct
  arrays at `:963` (`PerStyle::BmpInterval16[]`), `:980` (`EpdUnicodeInterval[]`),
  `:1137` (`uint32_t[512]`), `:1355` (`unionCps`), `:1851` (`CpIdx[]`), `:1891`
  (`AdvanceEntry[]`), `:2169` (`tempBitmap`). Shared interval tables can be 48 KB
  (`SdCardFont.cpp:140-145`).
* **Current shape:** nothrow `new[]` (zero-init absent for these plain types), matched by
  `delete[]` in the corresponding free paths (e.g. `SdCardFont.cpp:170-177`). Large blocks
  land in PSRAM via sdkconfig (`RadioPolicy.h:63-66`); small tables stay DRAM.
* **Classification:** raw allocation; count-scaling per font/style; lifetime ranges from
  one page prewarm to loaded-font session.
* **Proposed API:** one helper `makePoolArray<T>` returning
  `std::unique_ptr<T[], PoolDeleter>` backed by
  `poolMakeAlignedBytes(alignof(T), count * sizeof(T))` (pattern documented in
  `lib/Epub/Epub/css/CssParser.cpp:17-24`); replace every paired `delete[]` in the same
  file.
* **Relief:** 0 for tables already >4 KiB; sub-4 KiB codepoint/mapping/staged arrays move
  to PSRAM. Typical totals: 2-8 KB for codepoint/mapping arrays, up to 48 KB for a broad
  CJK interval table.
* **Risk:** migrate **all** sibling free paths or the deleter mismatches; pool bytes are
  uninitialized (fine here — every array is filled before read, e.g. `SdCardFont.cpp:965-985`).
  `slot.glyphs`-style hot glyph lookup tables on the render path must not be moved to
  PSRAM; these arrays are load/prewarm-time.
* **Verdict:** **worth** only as one atomic migration; otherwise **marginal**.

### F8 — Parser anchor deque: count-scaling default-allocated nodes
* **Where:** `lib/Epub/Epub/parsers/ChapterHtmlSlimParser.h:212-216`
  (`std::deque<std::pair<std::string, uint16_t>> anchorData`), with the same small-block
  rationale as F6; `tocAnchors` at `:217`.
* **Current shape:** default allocator inside the parser (itself in PSRAM on X4 Pro via
  `Section.cpp:422-430`); each node holds a `std::string`, so per-anchor cost is well
  above the 12 B of F6.
* **Classification:** growable container, build-time, count-scaling.
* **Proposed API:** `PoolAllocator` plus a checked capacity, as in F6.
* **Relief:** proportional to anchor count (hundreds of anchors ⇒ tens of KB DRAM).
* **Risk:** same null-allocation/abort hazard as F6; string nodes and the parser's
  pointer/reference lifetime rules (`lib/Epub/Epub/Section.h:44-47`) must not change.
* **Verdict:** **marginal** until a bounded anchor contract exists.

### F9 — `ComplexShaper` budgeted allocator is not a drop-in `PoolAllocator`
* **Where:** `lib/EpdFont/ComplexShaper.cpp:33-56` (PSRAM budgets/caps), `:76-123`
  (`budgetedMalloc`, `budgetedRealloc`, `budgetedFree` with a `size_t` header), `:144-150`
  (32 KB vs 4 KB cache arena), `:213-219` (2048-entry vs 384-entry memo), `:518`, `:697-698`.
* **Current shape:** `fiFontMalloc`/`fiFontRealloc`/`fiFontFree` (SDK FontAlloc discipline)
  wrapped in a running-total budget and explicit DRAM reserve on C3.
* **Classification:** design-gating ifdef plus a bespoke allocator, not an
  allocation-only ifdef.
* **Proposed API:** none. `Memory.h` has no `realloc`, and the size header/budgeted
  accounting is incompatible with `PoolAllocator` without redesign.
* **Relief:** n/a; the 1 MB PSRAM budget already keeps large shaping blocks off DRAM.
* **Risk:** replacing it would lose the exact running total, C3 internal reserve and
  face-eviction policy (`ComplexShaper.cpp:60-75`, `:147-149`).
* **Verdict:** **leave-alone**.

### F10 — `FontDecompressor` render-path buffers
* **Where:** `lib/EpdFont/FontDecompressor.cpp:51` (hot-group growth), `:363` (page
  glyph-byte buffer), `:364` (page glyph-index table), `:473` (per-group decompress temp).
  `lib/EpdFont/FontDecompressor.h:63-72` states `getBitmap()` runs on the render path and
  these are deliberately non-throwing high-water malloc buffers.
* **Classification:** raw allocations, hot render path; no PSRAM ifdef.
* **Proposed API:** none (do not move hot lookup tables or dither buffers to PSRAM).
* **Relief:** n/a; >4 KiB buffers already use PSRAM via sdkconfig; the `PageGlyphEntry`
  index table is deliberately small and fast.
* **Risk:** `PoolAllocator`'s null-on-OOM semantics would be worse than current graceful
  failure; PSRAM reads on every glyph lookup would be slower.
* **Verdict:** **leave-alone**.

### F11 — XTC page buffer
* **Where:** `src/activities/reader/XtcReaderActivity.cpp:404-414` (size computed from
  panel geometry and bit depth, then `malloc(pageBufferSize)`), freed on all paths below.
* **Classification:** raw allocation, hot render path, 48-96 KB per page depending on
  bit depth.
* **Proposed API:** none for this audit. It is already PSRAM-backed on S3 through the
  >4 KiB malloc policy (`RadioPolicy.h:63-66`).
* **Relief:** 0; changing the route risks page-turn latency.
* **Verdict:** **leave-alone**.

### F12 — `GfxRenderer` BW snapshot chunks
* **Where:** `lib/GfxRenderer/GfxRenderer.h:48` (`BW_BUFFER_CHUNK_SIZE = 8000`), `:62`
  (`std::vector<uint8_t*> bwBufferChunks`), `lib/GfxRenderer/GfxRenderer.cpp:3199-3221`
  (one `malloc(chunkSize)` per chunk).
* **Classification:** raw allocations, deliberate fragmentation avoidance for a
  half-frame/full-frame snapshot on the render path; ~6 × 8000 B at 800×480.
* **Proposed API:** none. `poolMakeBytes` would try PSRAM first for each 8 KB chunk and
  change residency of a hot grayscale-overlay snapshot.
* **Relief:** 0 recommended; current chunking is the DRAM-fragmentation mitigation.
* **Verdict:** **leave-alone**.

### F13 — `TtfImageCache` error-diffusion rows
* **Where:** `src/activities/reader/TtfImageCache.h:99-116` (`err`, `errNext`,
  `new (std::nothrow) int16_t[w + 2]`, followed by `memset`).
* **Classification:** raw allocation in a hot per-row tone bake; ~1.9 KB each at
  width 480, 2 allocations per bake.
* **Proposed API:** none. If a future mandate pass touches it, use
  `poolMakeAlignedBytes` **and keep the explicit `memset`** (pool bytes are not zeroed).
* **Relief:** small; hot-path PSRAM latency would be a regression.
* **Verdict:** **leave-alone**.

### F14 — ZipFile streaming/EOCD scratch buffers
* **Where:** `lib/ZipFile/ZipFile.cpp:308` (1 KB EOCD tail scan), `:494` (1 KB inflate
  input), `:667`, `:697`, `:703` (chunkSize buffers; 1 KB on C3, 8 KB on non-X4C PSRAM
  builds per `lib/Epub/Epub.cpp:32-38`).
* **Classification:** raw allocations, transient, on the SD/inflate read path used by
  section build and image decode.
* **Proposed API:** potentially `poolMakeBytes`, but 8 KB is already PSRAM on S3 and
  1 KB DRAM buffers are intentionally cheap and local.
* **Relief:** negligible; 1 KB buffers would move to PSRAM for no measurable DRAM gain.
* **Verdict:** **leave-alone** (marginal at best).

### F15 — ZipFile A/B forensic allocations
* **Where:** `lib/ZipFile/ZipFile.cpp:552-553`, `:582`, with the PSRAM-specific probe at
  `:575-618`, all under `LOG_LEVEL >= 2` (`:518-522`) and described as development-only,
  "compiles out of production firmware".
* **Classification:** diagnostic/design-gated ifdef. The DRAM allocations are
  deliberately DRAM — the experiment compares DRAM and PSRAM outputs.
* **Proposed API:** none; routing these through the pool would invalidate the probe.
* **Relief:** n/a.
* **Verdict:** **leave-alone**.

### F16 — `HalMemory::allocatePsram()` call sites (PSRAM-only funnel outside `Memory.h`)
* **Where:** `src/components/HomeCoverCache.cpp:20` (screen-lifetime cover cache, size at
  `:14-16`, roughly one framebuffer + 7 × max(width,height)),
  `src/activities/reader/EpubReaderActivity.cpp:6380` (2 × `planeBytes`, ~96 KB at
  800×480/8), `src/activities/reader/ImagePredecodeWorker.cpp:48` (scratch framebuffer,
  `display.getBufferSize()`), `:76` (`kDecodeArenaBytes = 128 * 1024`,
  `src/activities/reader/TtfImageEngine.h:174`), `lib/EpdFont/SdCardFont.cpp:1578`
  (16 KB bitmap read buffer, `lib/EpdFont/SdCardFont.h:169-171`).
  Funnel contract: `lib/hal/HalMemory.h:20-22`, `lib/hal/HalMemory.cpp:22-25`.
* **Current shape:** `HalMemory::PsramBuffer` RAII around
  `heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)`, explicitly **no DRAM
  fallback**; several sites are inside design gates (workers, tiled grayscale, batched
  font reads).
* **Classification:** allocation call sites inside design gates; the ifdefs themselves
  gate algorithms, not just the allocation.
* **Proposed API:** `makeUniqueNoThrowPsram<uint8_t[]>(n)` /
  `makeUniqueNoThrowPsram<T>(...)` from `lib/Memory/Memory.h:56-90` to keep PSRAM-only
  semantics. Do **not** use the pool pair where the no-DRAM-fallback contract is
  load-bearing (worker scratch, gray planes).
* **Relief:** 0 — all are already in PSRAM.
* **Risk:** RAII type changes (`HalMemory::PsramBuffer` → function-pointer-deleter
  `unique_ptr`); on PSRAM exhaustion these paths intentionally degrade/disable instead of
  draining DRAM. Remove the `#ifdef` only if the algorithm is truly wanted on C3 (it is
  not for the worker/gray-pair sites).
* **Verdict:** **marginal** (owner-mandate consistency only).

### F17 — Picco USB-charge sleep-frame snapshot
* **Where:** `src/main.cpp:846-856`, inside `#if FREEINK_DEVICE_PICCO` (`src/main.cpp:823`);
  allocation uses `heap_caps_malloc(frameSize, MALLOC_CAP_SPIRAM)` and
  `heap_caps_free` at `:856`. Picco does define `BOARD_HAS_PSRAM`
  (`platformio.ini:1004`), despite the brief.
* **Classification:** raw allocation under a device gate, not a PSRAM ifdef.
* **Proposed API:** `poolMakeBytes(frameSize)`; relief 0 (already PSRAM).
* **Risk:** pool fallback would let the snapshot succeed on a PSRAM-less build of this
  code, which is arguably better, but "charge strip" behaviour would then differ from
  today's null-snapshot fallback. Keep the memcpy/restore order and null checks intact.
* **Verdict:** **marginal**.

### F18 — `InflateStream` state and 32 KiB window
* **Where:** `lib/inflate/src/InflateStream.cpp:38-64` (`buildscratch::claim(needed)`
  first; else `malloc(sizeof(tinfl_decompressor))` at `:50` and `malloc(WINDOW_SIZE)` at
  `:56`; matching `free` in `deinit()` at `:78-83`).
* **Classification:** raw allocations, transient, inflate/build path.
* **Proposed API:** `poolMakeAlignedBytes(8, STATE_ALIGNED)` for the state and
  `poolMakeBytes(WINDOW_SIZE)` for the window, only in the non-`buildscratch` branch;
  the `buildscratch` loan is a deliberate framebuffer-reuse path and should remain.
* **Relief:** 0 for the >4 KiB state/window on S3; no change to the loan path.
* **Risk:** `tinfl_decompressor` is intentionally an incomplete type in this header
  (`InflateStream.cpp:47-49`), so keep byte pointers and the 8-byte alignment. The gate
  at `:41-43` (`HalMemory::getDefaultHeap`, `getPsramHeap`) is logging only.
* **Verdict:** **marginal** (mandate-only, and the split with the scratch arena adds churn).

### F19 — 4 KiB flash/copy chunks
* **Where:** `src/network/FirmwareFlasher.cpp:169`, `:362` (`new (std::nothrow)
  uint8_t[CHUNK]`, `CHUNK = 4096` at `:25`), `lib/EpdFont/FlashBlobCache.cpp:198`
  (`new (std::nothrow) uint8_t[kCopyChunk]`, 4096 at `:77`).
* **Classification:** raw allocations, transient, cold I/O paths, exactly at the S3
  internal-only threshold.
* **Proposed API:** `poolMakeBytes(4096)`; on X4 Pro the pool tries PSRAM first, which
  changes placement from today's DRAM-first malloc by a few KB.
* **Relief:** ≤4 KB transient per operation; no session-lifetime saving.
* **Risk:** flash-write and flash-mapping paths are timing/robustness sensitive; do not
  combine with error-handling changes.
* **Verdict:** **marginal**.

### F20 — Worker stacks, task objects and queue storage (must stay internal DRAM)
* **Where:** `src/activities/reader/ImagePredecodeWorker.cpp:21` (queue,
  `MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`), `:36` (16 KB task stack, same caps),
  `src/activities/reader/ImagePredecodeWorker.h:182` (worker object + `StaticTask_t` TCB,
  DRAM-capped; static assert at `:158-166`),
  `src/activities/reader/FibpPrefetchWorker.cpp:391`, `:433` (32 KB stacks),
  `src/activities/reader/FibpPrefetchWorker.h:338` (worker object with TCB member,
  `:158-166`, `:318-327`).
* **Classification:** raw aligned allocations, deliberately DRAM-only. Session-lifetime
  stack buffers reused across respawns.
* **Proposed API:** none via the existing pool: `poolMakeAlignedBytes` tries PSRAM first
  (`lib/Memory/Memory.h:237-244`), which is invalid for FreeRTOS stacks/TCBs. A future
  `Memory.h` addition would have to expose an explicit internal-DRAM-only aligned wrapper.
* **Relief:** none desired — moving these to PSRAM is a correctness regression.
* **Risk:** task stacks and TCBs in PSRAM fault on the Xtensa windowed ABI; keep the
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` static asserts and hard caps.
* **Verdict:** **leave-alone**.

### F21 — `ImageBlock` cached-row read buffer
* **Where:** `lib/Epub/Epub/blocks/ImageBlock.cpp:241-249` (4 KB batched row buffer,
  one-row fallback). The PSRAM-decode branch at `:402-412` is already a design gate using
  `PoolBytes` via `Epub::extractItemToPsram`.
* **Classification:** raw allocation, hot image render path; ~4 KB transient.
* **Proposed API:** none; 4 KB is at the DRAM/PSRAM preference boundary and this buffer
  is read densely per row during paint.
* **Relief:** negligible; likely latency regression if moved.
* **Verdict:** **leave-alone**.

### F22 — Grayscale dual-plane feature gates and `GfxRenderer` gray-pair
* **Where:** `lib/GfxRenderer/GfxRenderer.h:94-99`, `:294-298`;
  `lib/GfxRenderer/GfxRenderer.cpp:778-784`, `:815-824`, `:1324-1334`, `:2035-2037`,
  `:2055-2061`, `:2064-2068`. `src/activities/reader/EpubReaderActivity.cpp:5133-5141`
  gates a full-frame dual allocation and already uses `poolMakeBytes` at `:5142-5143`.
  The tiled gray-plane allocation is F16 (`EpubReaderActivity.cpp:6376-6431`).
* **Classification:** design gating of a hot two-plane render walk, not allocation gating.
* **Proposed API:** none. Removing the ifdef would add an extra pointer write to every
  `drawPixel`/glyph call on C3 and change hot render-path behaviour.
* **Relief:** n/a.
* **Verdict:** **leave-alone**.

### F23 — Small object `new` sites (decoders, UI objects, parser nodes)
* **Where (nothrow):** `src/BookFontLoader.cpp:1859`, `:1902`, `:2030` (`NativeFace`),
  `src/network/CrossPointWebServer.cpp:528` (`WebSocketsServer`),
  `src/activities/plugins/PluginCatalogActivity.cpp:696` (`SecureHttpClient`),
  `src/activities/network/CrossPointWebServerActivity.cpp:348` (`DNSServer`),
  `src/activities/reader/ImagePredecodeWorker.h:215` (worker stub factory),
  `lib/GfxRenderer/Bitmap.cpp:177`, `:185` (ditherers),
  `lib/EpdFont/SdCardFont.cpp:650`, `lib/EpdFont/SdCardFontManager.cpp:49`,
  `lib/EpdFont/ComplexShaper.cpp:518`, `:697-698`,
  `lib/Epub/Epub/Section.cpp:432` (covered by F2),
  `lib/Epub/Epub/converters/PngToFramebufferConverter.cpp:336`, `:365`, `:391`, `:423`
  (`PNG`), `lib/Epub/Epub/converters/JpegToFramebufferConverter.cpp:75`, `:427`, `:460`,
  `:493`, `:524` (`JPEGDEC`/source),
  `lib/Epub/Epub/blocks/ImageBlock.cpp:492`, `lib/Epub/Epub/blocks/TextBlock.cpp:602`,
  `lib/Epub/Epub/parsers/ChapterHtmlSlimParser.cpp:982`, `:1011`.
* **Where (throwing, all small/one-shot):** `lib/Epub/Epub/converters/ImageDecoderFactory.cpp:39`,
  `:44`, `lib/Epub/Epub/converters/PngToFramebufferConverter.cpp:56`,
  `lib/Epub/Epub/parsers/ChapterHtmlSlimParser.cpp:566`, `:746`, `:782`, `:2029`,
  `:3411`, `:3473`, `src/activities/network/CalibreConnectActivity.cpp:95`,
  `src/activities/reader/EpubReaderActivity.cpp:343` (intentional leak),
  `:3186` (`Section`), `src/network/CrossPointWebServer.cpp:456` (`RouteHandler`).
* **Classification:** object allocations, tiny relative to their internal buffers;
  no PSRAM ifdef. Decoders are used on hot image/render paths.
* **Proposed API:** none in this audit; `makeUniqueNoThrow<T>` is already the owner's
  helper where null-on-OOM matters (`lib/Memory/Memory.h:39-53`).
* **Relief:** negligible; no session-lifetime data structure is created by these `new`s.
* **Risk:** converting throwing `new` to a nothrow pool object would require new OOM
  branches everywhere; not justified by a memory audit.
* **Verdict:** **leave-alone**.

## 3. Sites where `#ifdef BOARD_HAS_PSRAM` is correct as-is (design gating)

All 106 preprocessor conditionals are grouped below. The allocation-specific ones are
cross-referenced to F1/F2/F3/F16; every other group is a design or API-internal gate that
must **not** be removed merely because `Memory.h` can route an allocation.

| Site (all `file:line` occurrences) | Classification and why it stays |
| --- | --- |
| `lib/EpdFont/ComplexShaper.cpp:33`, `:50`, `:144`, `:213` | **Design**: shaping budget, source-size cap, cache-arena and memo sizes differ by board (see F9). |
| `lib/EpdFont/SdCardFont.cpp:267`, `:284`, `:1577`, `:1594`; `lib/EpdFont/SdCardFont.h:3`, `:169` | **Design**: 16 KB PSRAM read buffer only exists to enable batched bitmap reads; the algorithm and its `batchStart`/`batchEnd` state at `:1579-1594` are PSRAM-only. The allocation inside is F16; keep the gate. |
| `lib/Epub/Epub/blocks/ImageBlock.cpp:402` | **Design**: PSRAM decode from an in-memory item versus legacy SD staging; the fallback is the point. |
| `lib/Epub/Epub.cpp:35` | **Design**: 8 KiB vs 1 KiB inflate stream chunk (I/O/perf), not an allocation route. |
| `lib/Epub/Epub.cpp:287` | **Design**: CSS discovery from the PSRAM ZIP cache versus `ZipFile` enumeration/scan. |
| `lib/Epub/Epub.cpp:410` | **Design + already-routed gate**: chooses `poolMaxAllocFor` for the in-memory CSS path and `ESP.getFreeHeap()` for the DRAM streaming path; issue-354/PR #359 territory. |
| `lib/Epub/Epub.cpp:443` | **Design + already-routed**: decompress CSS into `PoolBytes` and parse from memory; no temp file. Sibling encrypted-buffer allocation is F4. |
| `lib/Epub/Epub.cpp:573`, `:1882`; `lib/Epub/Epub.h:210`, `:219` | **Allocation-gating** — F1. |
| `lib/Epub/Epub.cpp:907`, `:1063`, `:1154`, `:1299`, `:1319`, `:1345`, `:1403`, `:1418`, `:1599`, `:1681`, `:1827`, `:1834`; `lib/Epub/Epub.h:103`, `:139`, `:170` | **Design**: combined cover-cache API/validation/use, PSRAM cover staging, and ZIP-cache fast paths; all have explicit SD fallbacks for C3. |
| `lib/Epub/Epub/parsers/ChapterHtmlSlimParser.cpp:1845` | **Design**: probe image dimensions from a `PoolBytes` buffer, else stage to SD. |
| `lib/Epub/Epub/Section.cpp:12` | **Build compatibility**: include gate for `ESP_PLATFORM || BOARD_HAS_PSRAM`; not an allocation. |
| `lib/Epub/Epub/Section.cpp:414`, `:422` | **Allocation-gating** — F2. |
| `lib/Epub/Epub/Section.cpp:463`, `:489`, `:665` | **Design + already-routed**: `htmlMem` declaration, in-memory HTML parse with 3 MB cap, and handoff to the parser. Do not re-audit. |
| `lib/GfxRenderer/GfxRenderer.cpp:778`, `:815`, `:1324`, `:2035`, `:2055`, `:2064`; `lib/GfxRenderer/GfxRenderer.h:94`, `:294` | **Design, hot path**: gray-pair dual-target walk; an extra branch per pixel/glyph would cost every C3 render. F22. |
| `lib/hal/HalPowerManager.h:40` | **Hardware**: 80 MHz idle floor on PSRAM boards because APB/SDMMC follows the CPU clock; not memory allocation. |
| `lib/ImageBake/ImageBakeSink.h:10` | **Design**: quality blue-noise bake vs legacy Bayer/Atkinson (`IMAGEBAKE_QUALITY_ENGINE`, `:11-20`). |
| `lib/Memory/Memory.h:96`, `:105`, `:237`, `:259` | **API internals**: the single place where PSRAM-versus-DRAM routing is *supposed* to live; leave untouched. |
| `lib/ZipFile/ZipFile.cpp:575` | **Diagnostic**: PSRAM-vs-DRAM A/B probe under `LOG_LEVEL >= 2`; deliberately uses plain `malloc` for the DRAM half (F15). |
| `src/activities/boot_sleep/SleepActivity.cpp:533`, `:1177`, `:1193`, `:1604`; `src/activities/boot_sleep/SleepActivity.h:25` | **Design**: PNG sleep art through the quality engine versus BMP-only re-encode, and combined cover-cache generation; documented Amendment B.1/B.2. |
| `src/activities/home/HomeActivity.cpp:58`, `:153`, `:201`, `:216` | **Design**: validation of combined cover files, crop semantics, and "show old thumb / defer regeneration to reader worker" policy; there is no reader regeneration worker on non-PSRAM builds (`:210`). |
| `src/activities/home/HomeActivity.cpp:409`, `:440` | **Allocation-gating** — F3. |
| `src/activities/reader/CoverCacheRegenWorker.cpp:3`, `src/activities/reader/CoverCacheRegenWorker.h:12` | **Design**: whole deferred-regeneration worker exists only on PSRAM boards. |
| `src/activities/reader/EpubReaderActivity.cpp:326`, `:415`, `:958`, `:966`, `:1016`, `:1271`, `:2441`, `:2672`, `:6047` | **Design**: PSRAM extractor wiring, cover-worker lifetime, cache inventory, next-spine prefetch, deferred cache clear; no allocation choice is being made here. |
| `src/activities/reader/EpubReaderActivity.cpp:3948`, `:5262`, `:5317`, `:5368`, `:5394`, `:5468`, `:5482`, `:5511`, `:5549`, `:5602` | **Design (TTF/PSRAM)**: foreground decode-bus pause and full-spine sighting/predecode workers; feature only exists on PSRAM TTF boards. |
| `src/activities/reader/EpubReaderActivity.cpp:5133` | **Design gate plus already-routed allocation**: no DRAM heap gate on PSRAM; `poolMakeBytes` at `:5142-5143` already handles the route. |
| `src/activities/reader/EpubReaderActivity.cpp:6376`, `:6385`, `:6403`, `:6418`, `:6431` | **Design gate around one allocation**: reuse two PSRAM gray planes for the whole render; DRAM fallback path uses `makeUniqueNoThrow<uint8_t[]>` at `:6410-6411`. Allocation inside is F16. |
| `src/activities/reader/EpubReaderActivity.h:27`, `:50` | **Design**: members for the PSRAM-only cover worker and gray-plane buffer. |
| `src/activities/reader/FibpPrefetchWorker.h:38`; `src/activities/reader/ImagePredecodeWorker.cpp:3`; `src/activities/reader/ImagePredecodeWorker.h:33` | **Design**: whole prefetch/predecode worker feature exists only on PSRAM + TTF builds; F20 allocations inside stay DRAM/PSRAM by hardware requirement. |
| `src/activities/settings/FontDownloadActivity.cpp:53`, `src/activities/settings/TtfFontDownloadActivity.cpp:60` | **Design**: manifest DRAM budget folded into the TLS heap gate; C3 must reserve manifest bytes in DRAM. |
| `src/main.cpp:1111` | **Correct runtime init**: retry `psramInit()` when `psramFound()` is false (`:1121-1132`); must stay compile-gated to PSRAM builds. |
| `src/main.cpp:1852` | **Instrumentation**: periodic PSRAM log line only. |
| `src/MappedInputManager.h:61` | **Hardware behaviour**: async poll task only on PSRAM boards; unrelated to allocation. |
| `src/network/HttpDownloader.cpp:29`, `:54` | **Design**: 8 KiB write-coalescing buffer only where the pool can fund it; non-PSRAM uses a zero-capacity passthrough (`HttpDownloader.cpp:60-62`) and already calls `poolMakeBytes` at `:55`. |

Runtime PSRAM references (37 lines) are likewise not replacement targets:

* Boot/init: `src/main.cpp:1121` (`psramFound`), `:1129`, `:1132` (logging/baseline).
* Heap gates that choose a feature: `src/BookFontLoader.cpp:961`, `:1759`, `:1788`, `:2015`;
  `src/TtfUiFallback.cpp:90`; `src/components/UITheme.cpp:34`;
  `src/network/CrossPointWebServer.cpp:3478`; `src/activities/reader/TtfImageEngine.cpp:1005`;
  `src/activities/reader/FibpPrefetchWorker.cpp:65`.
* Gate implementation/instrumentation: `lib/Memory/Memory.h:261`,
  `lib/hal/HalMemory.cpp:18`, `lib/inflate/src/InflateStream.cpp:25`,
  `lib/Logging/Logging.h:107`.
* Serial/profile measurement only: `lib/Epub/Epub.cpp:555`;
  `lib/Epub/Epub/Section.cpp:215`, `:396`, `:403`, `:701`, `:723`, `:743`;
  `src/activities/reader/EpubReaderActivity.cpp:928`, `:936`, `:3137`, `:3191`, `:3235`,
  `:3512`, `:3515`, `:4762`, `:7297`;
  `src/activities/reader/ImagePredecodeWorker.cpp:302`,
  `src/activities/reader/TtfImageEngine.cpp:400`,
  `src/activities/settings/AboutActivity.cpp:225`,
  `src/main.cpp:1853`, `src/network/CrossPointWebServer.cpp:3414`.

## 4. Verification suggestions for a future fix PR

No gates were run for this read-only audit. A fix PR touching the worth/marginal findings
should verify:

1. **Build both board classes, sequentially**: `pio run -e default` (C3, no PSRAM) and
   `pio run -e x4pro` (S3, `BOARD_HAS_PSRAM`, `platformio.ini:567`). Do not run S3 envs in
   parallel: generated `build/board_features.h` is shared. Also build `picco` if F17 is
   touched, because the brief's assumption about that board is wrong.
2. **Host tests**: full `ctest`; specifically the CSS/parser suites for F2/F6/F8 and the
   inflate/ZipFile suites for F4/F5. Add pinning tests for any new allocator type, e.g.
   `static_assert(std::is_same_v<Container::allocator_type, PoolAllocator<T>>)` as the
   skill requires.
3. **Gate/allocator parity**: for F4 and every pool conversion, read the gate and the
   allocation as one unit (`poolMaxAllocFor` only where the allocation uses the pool pair;
   a PSRAM-only `makeUniqueNoThrowPsram` needs a strict PSRAM gate or deliberate
   degradation). Check `Memory.h:92-108`, `:237-244`, `:253-266`.
4. **Both free paths**: search for every `free`, `delete[]`, `heap_caps_free` and
   `::operator delete` paired with a converted allocation. A mismatched deleter is the
   specific bug called out at `HomeActivity.cpp:424-426` and `Epub.cpp:1884-1896`.
5. **Zero-init**: F5's `memset` (`InflateReader.cpp:31`), F13's two `memset`s
   (`TtfImageCache.h:109-112`), and any `new T[n]()` → pool migration must keep explicit
   initialization; `poolMalloc` returns uninitialized bytes (`Memory.h:92-108`).
6. **OOM semantics for containers (F6/F8)**: prove a null `PoolAllocator::allocate` cannot
   reach a container insert under `-fno-exceptions` (`Memory.h:136-143`). Inject PSRAM
   exhaustion in a host seam or instrumented build; expected result is a clean
   build-failure/status, never `abort()`.
7. **DRAM relief evidence**: on X4 Pro compare `[MEM] Free/MaxAlloc/PSRAM` serial lines
   (`src/main.cpp:1852-1856`) at book open and after a large chapter build. F6/F7 should
   show a lower internal-heap delta; route-only findings (F1/F2/F3/F5) should show no
   change other than the normal PSRAM used figure. Confirm page-turn MaxAlloc is not
   reduced.
8. **Non-PSRAM behaviour**: default/C3 must keep the SD streaming fallbacks for HTML/CSS
   (`lib/Epub/Epub/Section.cpp:489-527`, `lib/Epub/Epub.cpp:443-460`), ZIP streaming
   (`lib/Epub/Epub.cpp:32-38`), BMP-only sleep art (`SleepActivity.cpp:533-541`,
   `:1177-1187`) and synchronous cover generation (`HomeActivity.cpp:210-215`). F16/F20
   must not silently acquire DRAM when PSRAM is absent.
9. **Hot-path exclusions**: after any change, confirm no new PSRAM read was added to
   `GfxRenderer::drawPixel`/glyph drawing (`GfxRenderer.cpp:787-824`), `FontDecompressor::getBitmap`
   (`FontDecompressor.h:70-72`) or per-row tone baking (`TtfImageCache.h:99-116`).
10. **Task stacks/TCBs**: keep `heap_caps_aligned_alloc(..., MALLOC_CAP_INTERNAL |
    MALLOC_CAP_8BIT)` for FibpPrefetchWorker and ImagePredecodeWorker
    (`FibpPrefetchWorker.h:338-342`, `ImagePredecodeWorker.h:182-186`) and re-check both
    `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` static asserts after any header size change.
11. **Static analysis/format** (by the owner's normal gates): `pio check -e cppcheck`
    (create `.cppcheck-build` first if missing), CI clang-format; no formatting was run
    during this audit.

