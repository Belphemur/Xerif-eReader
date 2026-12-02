# CSS parsing: PSRAM-first allocation and routed-pool heap gate

**Date:** 2026-12-02
**Status:** Accepted (owner directive)
**Governing issue:** Belphemur/Xerif-eReader#354
**Related records:** docs/design/ttf/2026-09-10-native-ttf-architecture.md (engine
topology), the psram-optimizer skill (canonical allocation route)

## Problem

Two defects, one symptom (publisher styling never applied on X4 Pro):

1. **Dead PSRAM branch behind a DRAM-only gate.**
   `lib/Epub/Epub.cpp` `parseCssFiles()` checks
   `ESP.getFreeHeap() < MIN_HEAP_FOR_CSS_PARSING` (64 KB, line ~405) **before**
   the `#ifdef BOARD_HAS_PSRAM` branch (line ~435) that decompresses the
   stylesheet straight into PSRAM. `getFreeHeap()` reads DRAM only; on the X4
   Pro at book open it is ~43-44 KB while PSRAM has ~7.3 MB free. The gate
   skips every stylesheet, the PSRAM decompress branch is unreachable, the CSS
   cache is never written, and the parse fails identically on every open.

2. **Parser-internal stores allocate DRAM-first.**
   `lib/Epub/Epub/css/CssParser.cpp` grows its rule tables with plain
   `makeUniqueNoThrow` (DRAM `new (std::nothrow)`): `entries_`
   (`SelectorEntry[]`, line ~659), `selectorPool_` (`char[]`, ~677),
   `stylePool_` (`CssStyle[]`, ~695), plus the cache-serialization buffers
   (`sourceOrder` ~1727, `selectorBuffer` ~1934) and the `fontFaces_`
   `std::vector` (`CssParser.h` line ~298, default allocator). On a PSRAM
   board these belong in the pool.

Note the same `Epub::load()` CSS pipeline runs at book open regardless of which
render engine is active (it is invoked from `EpubReaderActivity` before the TTF
runtime decision), so fixing it fixes both engines' styling inputs; the TTF
engine's own CSS handling (FreeInkBook) is out of scope here.

The engine *fallback* that surfaced this on the reporter's device (TTF open
failure → legacy path, `EpubReaderActivity.cpp:1000-1010`) is documented,
intentional behavior (rollback switch + second kill switch); which `[TTFB]`
failure fired awaits the reporter's full log and is NOT changed by this work.

## Decision log (DRY > SOLID > KISS)

- **DRY wins — one pool, one gate helper.** All CSS allocations route through
  `lib/Memory/Memory.h` (`PoolBytes`/`poolMakeBytes`, `PoolAllocator`,
  `poolMaxAllocFor`). The pool-selection knowledge (PSRAM vs DRAM fallback)
  already lives in `poolMalloc`; re-deriving it per site (or keeping the
  DRAM-only `getFreeHeap()` gate) is the duplication that produced this bug.
  The old `MIN_HEAP_FOR_CSS_PARSING` constant's *job* (reserve headroom for
  parse allocations) is re-expressed against the routed pool, not duplicated.
- **SOLID wins — the gate must measure the pool that receives the allocation,
  and must sit after path selection.** A gate that can skip work the routed
  pool can actually serve is a correctness hole (silent style loss, no
  failure signal). Fail shape stays fail-closed: if the routed pool cannot
  serve the parse, the stylesheet is skipped and `Partial` is reported exactly
  as today (cache-retry contract unchanged).
- **KISS — no new abstraction.** Reuse existing Memory.h types; keep the
  stream-to-temp-file fallback for non-PSRAM boards unchanged; no new
  settings, no task changes. If a change needs a diagram to explain, it is
  too complex — this one is a gate re-placement plus allocator swaps.

## Contract points (binding)

1. **Gate re-placement** (`Epub.cpp` `parseCssFiles()`): the per-file heap gate
   must no longer be a bare `ESP.getFreeHeap()` check sitting above the
   PSRAM branch. Required shape:
   - On `BOARD_HAS_PSRAM` builds the gate measures the routed pool:
     `poolMaxAllocFor(...)` (largest block PSRAM-or-DRAM can serve) against
     the parse headroom requirement; the PSRAM decompress branch is reached
     whenever PSRAM can serve the file buffer.
   - On non-PSRAM builds the behavior is byte-identical to today (DRAM gate,
     stream path). Host builds keep passing via the weak
     `poolMaxAllocForHostFallback` (answers unbounded).
   - Keep the 128 KB `MAX_CSS_FILE_SIZE` size gate unchanged.
   - Failure/logging semantics unchanged: skipped file → `Partial`, empty
     result → `Error` + "cache will not be replaced" log.
2. **Parser stores to the pool** (`CssParser.cpp` / `CssParser.h`):
   `entries_`, `selectorPool_`, `stylePool_` grow-buffers and the
   cache-save/load scratch buffers route through Memory.h pool allocation
   (`makeUniqueNoThrowPsram` on PSRAM builds via the pool APIs, DRAM
   unchanged elsewhere — use `poolMakeBytes`/`PoolBytes` for byte arrays or
   the pattern-1 stateless-deleter shape from the psram-optimizer skill for
   typed arrays if the unique_ptr type must not gain footprint).
   `fontFaces_` becomes `std::vector<CssFontFace, PoolAllocator<CssFontFace>>`
   (check and update every consumer of the `fontFaces()` accessor and
   `loadFontFaces(out)` signature — DRY: one member type, one accessor).
3. **Pool-mismatch rule (hard)**: alloc/free must stay in the same pool. Any
   `poolMalloc`/PSRAM-backed buffer frees via `poolFree`/matching deleter
   (never `free`/`delete`). Gate both sides on the same macro. This is the
   recurring review kill-shot — audit every touched allocation pair.
4. **No-PSRAM CI class (hard)**: any `#ifdef BOARD_HAS_PSRAM` edit gates BOTH
   declaration and call sites. Local pre-push gate = `pio run -e x4pro` AND
   `pio run -e picco` (no-PSRAM board; x4pro green is meaningless for this
   class). Host `ctest` suite must stay green (`Memory.h` host path).
5. **Scope guard**: no fallback-policy changes (the TTF→legacy fallback stays
   as documented), no engine-behavior changes beyond the CSS allocation
   route, no new dependencies, no settings. `lib/Epub/` + host tests only;
   the FreeInkBook SDK's own CSS (`freeink-sdk/libs/book/FreeInkBook/src/css/`)
   is NOT touched.
6. **Gates (order)**: clang-format → cppcheck (`pio check`) → host `ctest` →
   `pio run -e x4pro` → `pio run -e picco`. Run once at the end, on the
   settled tip, before push.
7. **Commit cadence**: one commit per tracked task, `[taskN]` subjects, full
   gate run once at the end. The design doc is the first commit (already
   applied by the supervisor).
8. **Verification evidence for the PR**: cite the issue's log line
   (`Insufficient heap for CSS parsing`) and explain the gate re-placement;
   host tests pin the gate behavior if a test seam exists
   (`poolMaxAllocFor` weak fallback); report any behavior delta.

## Deviations

None at authoring time. Any deviation found during implementation (e.g. a
consumer of `fontFaces()` that cannot take the allocator type) goes in the
final report, never silently applied.
