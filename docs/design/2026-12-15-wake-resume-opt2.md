# Wake-resume round 2: boot font discovery cache + hint verdict reuse + single-parse sleep cover

Date: 2026-12-15
Owner: Antoine Aflalo (Belphemur)
Status: Accepted — implementation on `wt/wake-resume-opt2`
Related: `docs/analysis/2026-12-13-wake-resume-stage-map.md`,
`2026-10-22-hint-probe-boot-family.md`, `2026-10-22-hint-probe-scheduling.md`,
`2026-12-11-fibp-short-chain-prefetch.md`, `2026-12-11-progress-continuity.md`,
`2026-12-14-auto-sleep-timeout-latch.md`

## 1. Owner soak evidence (2026-12-15)

Build `2.19.0-dev-wt/x4pro-auto-sleep-bb3eff0`, X4 Pro, Klara and the Sun,
spine 11 page 88, Quick Resume on, warm chapter cache.

Wake button press → page visible ≈ **3.4 s**:

| Stage | Measured | Content |
| --- | --- | --- |
| Boot → reader enter | **1.08 s** | font discovery ≈ 0.5 s (6 families, `/.fonts` + `/fonts` scans), 4 hint probes ≈ 0.18 s total (`[BFNT] Hint probe slot 0..3`), panel init + face loading = remainder. **Target of this round.** |
| Reader internals | ≈ 0.66 s | epub cache load 26–28 ms, `loadBook` 172–174 µs, `openChapterCache` 35 ms (`readAt=6`, warm FIBP). Near floor — do not touch. |
| Display refresh settle | ≈ 1.4 s | mode-1 async refresh, hardware floor — out of scope. |

Sleep direction, reader exit → deep sleep ≈ **4.0 s** (secondary target, after
B1):

- Sleep cover parses the whole epub **twice** per sleep (`[EBP] Loading ePub`
  at sleep entry and again at cover render; 2× EOCD scan + cache load ≈
  0.9 s total → one parse per sleep saves ≈ 0.45 s).
- **Two** gray-pipeline panel refreshes for the sleep cover, 1.56 s combined.
- Sleep-cover GFX `Time = ... ms from clearScreen to displayBuffer` =
  1622–3531 ms versus 18–87 ms for every other surface.

## 2. Scope

Target: X4 Pro TTF wake (`x4pro_profile`, `BOOK_PROFILE` +
`CROSSPOINT_TTF_READER` + FreeType + PSRAM), then the sleep-entry cover path.

In scope:

- **B1** — shrink the boot font block:
  - **B1a** persist the TTF font-family manifest (discovery + face-metadata
    style sort) across deep-sleep resets, keyed by a font-tree fingerprint.
  - **B1b** persist the measured hint-probe verdict across resets (port the
    content-keyed store from `wt/wake-resume-bench` `59ec4ea7f`, policy-tagged).
- **B2** — sleep-entry cover:
  - **B2a** resolve the warm cover cache without parsing the epub archive.
  - **B2b** keep the progress text in the absolute-plane pipeline instead of
    forcing the OEM HALF-base overlay pipeline.

Non-goals (explicit, carried from the stage map and prior records):

- Reader internals: epub cache load, `loadBook`, `openChapterCache` — measured
  at the floor.
- Display refresh physics and panel waveform timing.
- Quick Resume semantics, the retained sleep frame, FIBP prefetch-chain
  contracts (`2026-12-11-fibp-short-chain-prefetch.md`), cache-path keying,
  reading-position migration, auto-sleep timing.
- The cpfont (`SdCardFontRegistry`) scan on TTF boards is noted in §3 but not
  changed this round.

## 3. Constraints checked before designing (probe and discovery contracts)

1. **Hint-probe boot-family decision** (`2026-10-22-hint-probe-boot-family.md`
   §2–§4): boot `selectFamily()` + `ttfUiFallback.update()`
   (`src/main.cpp:1073-1090`) must keep probing the **reading family** at the
   shallow boot heap. The `families_[0]` wrong-family defect stays fixed. The
   probe order (load tail → one retry at first render if unmeasurable), the
   40 KB budget, the virgin one-task-per-face measurement and the
   `kHintProbeTaskStackBytes` are untouched.
2. **No verdict key loosening**: `reuseHintVerdicts()` (`src/BookFontLoader.cpp:439`)
   keys on the content fingerprint (path hash, bytes/size/mtime, collection
   face index, role map, requested render options) plus body point size. The
   durable record reuses that exact key; a policy tag can only invalidate it.
   A verdict measured for a different face set or size must never match.
3. **No wrong verdict persisted**: only a measured verdict may be written.
   `ensureHintProbeSettled()` clears the verdict fields on the unmeasurable
   path (`src/BookFontLoader.cpp:487-489`) and never calls
   `recordHintVerdict()`; a failed shallow window still degrades fail-closed
   for the session and arms exactly one retry, and is never restored later.
4. **No probe moved into the fragmented heap**: restoring a measured verdict
   only skips a probe that would have returned the same verdict at boot; an
   owed probe still runs at the boot `ensureLoaded()` tail, never at first
   TTF render (that site remains the retry backstop only).
5. **Manifest staleness**: the font-tree fingerprint is the metadata of every
   candidate font file under both roots (name + size + FAT mtime), and a tree
   with any untimestamped (mtime 0) candidate disables the registry for that
   boot (fail-safe, same rule as the `BFP2` fingerprint cache,
   `src/BookFontLoader.cpp:604-612`). Policy tag pins the font backend
   (FT vs stb) and the refine-rules revision.
6. **No-PSRAM / C3 floor stays inert**: both new stores and the manifest
   registry live inside the existing `CROSSPOINT_TTF_READER` /
   `ARDUINO && CROSSPOINT_FONT_BACKEND_FT` build gates; the `default` env
   compiles none of the new code paths.

## 4. Levers and expected numbers

Owner soak baseline anchors are quoted in §1; expected deltas are mechanism
based and validated by the next device soak (§7). No new device measurement
was asserted here before implementation.

| Lever | Target | Baseline | Mechanism | Expected delta |
| --- | --- | --- | --- | --- |
| **B1a** font manifest registry | `boot_display` discovery + metadata sort | ≈ 0.5 s of the 1.08 s boot-to-reader block | On a registry hit, `BookFontLoader::begin()` replaces `scanFonts()` (`src/BookFontLoader.cpp:1341`) + `refineStyles()` (`:1638`, per-face `Storage.open` + `FtFont::inspectStream` header reads) with one metadata walk (directory listing names/sizes/mtimes; **no font file is opened**) + a small record read. | Removes the per-face SD opens and FreeType table inspection, the dominant part of the 0.5 s block; the residual metadata walk is a fraction of the old discovery. Hit requires only an unchanged font tree. |
| **B1b** durable hint verdict | `boot_display` hint probes | ≈ 0.18 s (4 probes, ≈ 45 ms/slot) | Restore the measured per-face degrade mask at `begin()` under the content fingerprint + size + policy tag; `ensureLoaded()` → `reuseHintVerdicts()` matches and no probe task spawns. Miss runs today's boot probe and stores the verdict. | −0.18 s on every wake with an unchanged face set and body size; first boot after a font/size/firmware-measurement change still probes at the shallow window. |
| **B2a** warm cover resolution | sleep entry + cover render | 2× `[EBP] Loading ePub`, ≈ 0.45 s each (≈ 0.9 s combined) | `SleepActivity::resolveCoverBmpPath()` (`src/activities/boot_sleep/SleepActivity.cpp:1579`) constructs `Epub` (cache-path stat only, no parse) and, on EPUB + PSRAM, validates the combined cover cache Cover section directly before `lastEpub.load(true, true)` (`:1607`). On a valid cache it returns the path with **zero** archive parses; on C3 the legacy BMP existence probe is the analogous fast path. Miss keeps the original parse + generation path. | −0.45 s on the cold-cover sleep (second call after the first generated the cache) and −0.9 s on a warm-cache sleep (zero `[EBP] Loading ePub` lines). |
| **B2b** progress text in absolute planes | sleep cover refresh count | 2 gray-pipeline refreshes, 1.56 s combined; default `sleepScreenCoverShowProgress = 1` forces the overlay HALF-base path via `allowAbsolutePlanes = progressPercent < 0` (`SleepActivity.cpp:1399`) | Draw the progress text into each absolute plane pass (`displayImageWithGrayscale`, `SleepActivity.cpp:809`): in absolute mode text ink is 0/0 bits in both planes, same as black cover pixels. The overlay HALF base activation is no longer issued for a full-screen image with a progress line. | Removes the extra HALF-base activation: on SSD1677 absolute (combined base) the cover is one gray activation instead of base + gray; on UC8279X4 absolute the base becomes the driver's non-flashing prebw settle (the whiteout-free path from the prior sleep-base campaign) instead of a real HALF B/W activation. A single-DRF UC8279X4 path is an SDK LUT question (§6). |

## 5. Design

### B1a — Persistent TTF font manifest (`src/FontManifestStore.h` + loader)

**Record.** `/.crosspoint/fonts/manifest.bin` (atomic temp + `Storage.replaceFile`),
fixed header 24 bytes: magic `FMAN`, version, policy tag, font-tree
fingerprint, payload checksum (FNV-1a over the family records), family count.
Each family record carries the family name, face count, and per face the
name, full file path, style flags, collection face index, file size and FAT
mtime — the exact `FamilyInfo`/`FontFaceInfo` fields `scanFonts()` +
`refineStyles()` produce, including the metadata-sorted role order.
Decode validates bounds (`familyCount <= 32`, `faceCount <= 4`), NUL
termination, path root prefix (`/fonts/` or `/.fonts/`), `styleFlags <= 3`,
file size equality and checksum before trusting the record; any failure
clears the manifest and falls through to the full scan.

**Font-tree fingerprint.** One read-only metadata walk over `/.fonts` then
`/fonts` with the same entry filters as `scanFonts()` (directories only, skip
dot/underscore names, skip dot/underscore/`~` files, `.ttf`/`.otf` plus `.ttc`
on the FT backend). It folds length-prefixed names and fixed-width
`uint32_t` size + FAT mtime per candidate into FNV-1a, plus root presence
markers. It opens **no font file** and performs no FreeType call. Any
candidate with mtime 0 marks the tree un-registrable for that boot (return
`false` → registry disabled, normal discovery runs and nothing is saved).

**`begin()` flow** (`src/BookFontLoader.cpp:783`):

1. `releaseResidentCaches()`, clear manifest/counters (unchanged).
2. Compute the tree fingerprint; if valid and `loadManifestRegistry(fp)`
   succeeds (magic/version/policy/fingerprint/checksum match), restore
   `families_`/`familyCount_` and log
   `[BFNT] Font manifest restored from registry (...)`.
3. Otherwise run `scanFonts()` (hidden then visible) and, on the FT backend,
   `refineStyles()` over the families that were discovered, then
   `saveManifestRegistry(fp)` only when the walk completed, refinement
   completed, and the fingerprint is valid.

`scanFonts()` gains a completion return so an OOM scratch failure, an existing
root open failure, or a family-folder open failure never publishes an
incomplete manifest under a valid tree fingerprint. `refineStyles()` returns a
completion flag; a transient face open/read (`InspectResult::Unavailable`) or
scratch allocation failure still leaves the discovered families usable for the
current boot but suppresses publication. Unsupported font data keeps the
filename-derived roles as the deterministic fallback and still counts as a
complete refinement. A lone candidate whose stem exceeds the style-inference
buffer derives a truncated lowercase stem for the required non-empty face name.

**Interaction with `selectFamily()` / `ensureLoaded()`**: unchanged. The
restored manifest is the same `FamilyInfo` array the full path builds; the
selected family's faces still load and fingerprint exactly as before, so
FIBP generation identity and cache invalidation are untouched.

### B1b — Durable hint verdict (`src/HintVerdictStore.h`)

Port of `59ec4ea7f` from `wt/wake-resume-bench`:

- 24-byte fixed record `/.crosspoint/font_hint_verdict.bin` (atomic temp +
  replace) `{magic HVRD, version, key, policyTag, checksum, sizePt, mask,
  reserved}`. The FNV checksum covers every stored field including `mask`;
  decode also rejects mask bits outside the four face slots.
- `key` = the exact `fingerprint_` passed to `reuseHintVerdicts()`;
  `sizePt` = `currentHintProbeSizePt()` captured at verdict time;
  `mask` = per-slot degrade mask; `policyTag` = FNV over
  `kHintConsumerStackBytes`, `kHintProbeStackBudgetBytes`,
  `kHintProbeTaskStackBytes`, requested hinting mode, interpreter version,
  backend tag, `kInitSizePx` and the stress glyph-set/size-formula hash. A
  changed measurement rule invalidates the record.
- `begin()` restores the record into `hintVerdictKey_/Mask_/SizePt_` after
  `releaseResidentCaches()` (which clears the in-memory fields at
  `:1022-1027`). `ensureLoaded()` then calls `reuseHintVerdicts()`.
- `recordHintVerdict()` writes the record only for a measured verdict
  (`hintVerdictKey_ != 0`); the unmeasurable branch at `:487-489` never
  reaches it. Device-only (`ARDUINO && CROSSPOINT_FONT_BACKEND_FT`), so host
  tests pin the codec and policy tag, not the device file path, matching the
  reference commit.

### B2a — Warm sleep cover cache without the epub parse

In `SleepActivity::resolveCoverBmpPath()` after computing `cropped` /
`originalThresholds` and constructing `Epub lastEpub(bookPath, "/.crosspoint")`
(cache-path key only, no `load()`):

- PSRAM builds, EPUB extension: first run `Epub::verifyProtectionAccess()`
  (the same content-protection/loan check `load()` performs) so an expired
  loan or removed key never serves a cached cover; then compute
  `identityHeight` exactly as the generation block does
  (`GUI.homeCoverThumbHeight(renderer)` falling back to the theme metrics) and
  probe `lastEpub.getCoverCachePath(identityHeight, cropped)` with
  `imagebake::coverBitmapIsValid(..., Cover)`. On a valid cover section return
  that path immediately — neither the sleep-entry staging call
  (`src/main.cpp:907` → `stageAutoPowerOffCover` → `resolveCoverBmpPath`) nor
  `renderCoverSleepScreen()` parses the archive.
- Non-PSRAM builds: run the same protection check for EPUB files, then probe
  `lastEpub.getCoverBmpPath(cropped, originalThresholds)` with `Storage.exists`
  — the exact early return `Epub::generateCoverBmp()` already takes before
  needing metadata.
- Miss: today's `lastEpub.load(true, true)` → `generateCoverCache()` →
  `generateCoverBmp()` chain, unchanged. The cold sleep therefore parses once
  at staging, generates the cache, and the cover render's fast path then hits.
- TXT/Markdown are excluded from the combined-cache fast path (their companion
  cover is re-probed from disk on every generation; their path stays exactly
  as today).

### B2b — Absolute-plane progress text for full-screen sleep images

`renderBitmapSleepScreen()` (`SleepActivity.cpp:1332`) drew the progress line
into the BW base and then forced `allowAbsolutePlanes = progressPercent < 0`,
because absolute planes repaint the whole panel from plane content alone and
would erase base-only text. Default `sleepScreenCoverShowProgress = 1` made
every default cover sleep take the overlay OEM-fold pipeline: HALF base
activation + gray DRF (the two measured refreshes).

`displayImageWithGrayscale()` now takes the progress triple and, in the
absolute full-screen pass (`!preserveBackground`), calls
`drawReadingProgressLine()` into **each** plane after the bitmap draw.
`GfxRenderer` already forces BW glyph drawing inside absolute planes
(`grayPlanesAreAbsolute()` in `renderCharImpl`), which emits ink as 0 bits in
both planes — identical to black image pixels. The framing/caption shutdown
renderer (`renderShutdownImageFramed`, `allowAbsolutePlanes=false`) and the
transparent-overlay modes keep their overlay path unchanged. Result: the
default cover sleep now reaches the same absolute path as a progress-disabled
cover, and the deferred pre-clean remains the base pass's ghosting
protection. Because a full-screen absolute pass activates the panel only at
`displayGrayBuffer()`, it backs up the rendered B/W framebuffer; if a plane
pass fails, the backup is restored and activated as the B/W cover so the
previous screen is never left on the panel.

## 6. Risks and rejected alternatives

| Risk / alternative | Mitigation / decision |
| --- | --- |
| Stale manifest after in-place font rewrite with identical size + FAT mtime | Same residual class as the accepted `BFP2` fingerprint-cache window (`2026-09-19-freetype-render-cache.md` §P3.1); mtime-0 trees refuse the registry. A font file swap that changes size or mtime misses the fingerprint and rescans. |
| Registry restore applies a manifest whose file disappeared between walk and load | Load opens each selected face via `tryLoadFace` and degrades to builtin fallback exactly as a fresh scan would; next boot's tree fingerprint differs and rescans. |
| Corrupt/partial registry | Fixed header magic/version/policy/fingerprint + payload FNV checksum + structural bounds; any mismatch falls through to the full scan and rewrites the record. |
| B2a warm cache hit skips `Epub::load()` even if the archive became unreadable without a size/mtime change | The cache path is keyed by the book path hash + source size + FAT mtime, so a replaced/repaired book selects a different cache; the only residual is a same-size/same-mtime in-place corruption, which would show the previously generated cover instead of the fallback logo. |
| Hint verdict restored after a firmware change to probe rules | Policy tag folds every measurement constant + hint mode + interpreter version + backend; changed rules miss and re-probe. |
| Moving boot probes to first render ("defer the probes lazily") | **Rejected** — `2026-10-22-hint-probe-boot-family.md` §3 rejected the post-open window (57 KB probe stack vs fragmented max block). The durable verdict removes the probes on unchanged wakes without moving the owed probe; misses keep the shallow-window boot probe. |
| Async probe overlapped with first paint | **Rejected** in the reference design (`2026-12-14-wake-resume-fast-resume.md` §5): races `applyRenderMode()`/face deletion and paints with an unmeasured hinting depth. |
| Lazy cpfont (`SdCardFontRegistry`) discovery on TTF boards | Deferred. It is a second directory-only walk (`src/SdCardFontSystem.cpp:44`) with no per-face FreeType inspection; the TTF manifest hit already removes the dominant cost. Revisit if a soak still shows a large residual. |
| Parsing the epub once and passing the handle to SleepActivity | The warm-cache fast path already reaches zero parses in the common case (and one parse on the very first sleep after a cover-cache invalidation), with no cross-activity handle lifetime. |
| Single-DRF UC8279X4 sleep cover | Not attempted: the driver's Direct branch whitened the panel on device (prior sleep-base-fast soak) and the absolute sequence is prebw settle + gray DRF; a one-waveform Uc8279X4 cover needs an SDK LUT-characterisation change, recorded as follow-up. |

## 7. Verification gates and device soak expectations

Host/CI gates per round (before every push):

1. Host `ctest` green (fresh `build/test`, including pre-existing suites);
   new host tests:
   - `HintVerdictStoreTest.RecordRoundTripRejectsCorruptionAndZeroKey`,
     `.PolicyTagTracksMeasurementRules` (codec/policy from the reference).
   - `FontManifestStoreTest.*` (codec round-trip, corruption rejection,
     bounds/path validation, policy tag) and `FontManifestRegistry.*` over the
     stub storage (fingerprint changes on file add/remove/size/mtime/name
     edits and is stable otherwise; save → clear → restore round-trip;
     wrong fingerprint / corrupt file / untimestamped tree refused; manifest
     fields and metadata-sorted role order preserved).
2. `./bin/clang-format-fix` + `git diff --exit-code`.
3. `pio run -e x4pro` and `pio run -e default` both SUCCESS (the default env
   compiles none of the new code: no TTF reader, no PSRAM).
4. `./bin/cppcheck-check` / `pio check -e cppcheck` PASS.
5. `python3 scripts/build_design_index.py` + `--check`.

Owner device soak (X4 Pro, same book, Quick Resume on, warm chapter cache)
expectations, in log terms:

- **B1a warm boot (2nd+ wake, unchanged font tree)**: no
  `[BFNT] Font root ...` and no `[BFNT] Family ...` discovery lines; one
  `[BFNT] Font manifest restored from registry (...)` line; `boot_display dur`
  drops by roughly the discovery-sort share of the ≈ 0.5 s block.
- **B1a font change (add/replace/remove a font or change mtime)**: full
  `[BFNT] Font root` + `Family ... by metadata weight` lines return for that
  boot, then are absent again on the following wake.
- **B1b warm boot (unchanged face set + body size + firmware)**: no
  `[BFNT] Hint probe slot 0..3 consumed ... B` lines; `[BFNT] Restored hint
  verdict ...` present; no `Hinting degraded to None`; hinting visually
  unchanged. First boot after a font/body-size change still shows exactly the
  boot probe lines (and at most one retry if the shallow window cannot spawn).
- **B2a sleep (warm cover cache)**: no `[EBP] Loading ePub` lines during
  sleep entry or cover render; cold cover generation shows one parse at sleep
  entry and none at the cover render; XTC/custom/TXT paths unchanged.
- **B2b sleep cover with progress line (default)**: the cover render uses the
  absolute gray pipeline; on SSD1677 absolute units one gray activation
  instead of base + gray; on UC8279X4 the `[GRS]` base line reads the
  prebw-settle transition path instead of a real HALF B/W activation; no
  content loss (progress line stays visible, gray cover levels unchanged).
- **Non-targets re-measured, expected unchanged**: reader internals
  (`loadBook`, `openChapterCache`), first-page raster/refresh, Quick Resume
  frame save/restore, C3 `default` firmware boot.

## 8. Change log

| Date | Change |
| --- | --- |
| 2026-12-15 | Initial record: B1a manifest registry, B1b durable hint verdict (ported content-keyed design), B2a warm cover resolution without epub parse, B2b absolute-plane progress text. |
| 2026-12-15 | Review round 4 hardening: hint verdict record gains a full-field checksum (24 B), mask range validation, probe-geometry policy inputs, and web-upload protection for the two internal font caches; manifest publication requires complete scan and refinement and handles over-long lone-file stems; warm cover fast path re-checks content protection; absolute sleep-cover failure restores the B/W base; stage-map soak docs fixed (setup-relative durations, TTFB filter, SD debug log prerequisite). |
