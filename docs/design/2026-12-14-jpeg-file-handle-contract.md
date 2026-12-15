# JPEG file callback handle contract — one typed seam for JPEGDEC's fHandle

Date: 2026-12-14
Status: Accepted
Owner: Antoine Aflalo (Belphemur)
Related:
  - issue #366 — "OPDS book details crash on X4 Pro: jpegRead/jpegSeek cast fHandle to the wrong type"
  - docs/design/2026-11-20-cover-image-pipeline.md (`ImageDecodeSource.h` seam)
  - docs/design/2026-09-13-psram-image-staging.md (original file-callback table)
  - docs/design/2026-09-03-epub-engine-pipeline-and-io.md (JPEGDEC callback inventory)

## Context

### The crash (issue #366)

Opening an OPDS book details page on an X4 Pro running v2.19.0 panicked and
rebooted. The reconstructed stack is:

```
DetailsActivity::render
  JpegToFramebufferConverter::decodeToFramebuffer(path)
    JPEGDEC::open
      JPEGInit
        jpegRead   <- callx8 to an address loaded from HalFile
```

`jpegOpen()` returned a `JpegFileSource*` (`struct { HalFile file;
imagebake::DataSource source; }`), while `jpegRead()` and `jpegSeek()` cast
`pFile->fHandle` to `imagebake::DataSource*`. `source` sits at a non-zero
offset inside `JpegFileSource` (`HalFile` comes first), so `DataSource::read`
resolved to a pointer read out of `HalFile`'s own fields — a heap pointer the
CPU then called as a function. `jpegClose()` used the correct type, which is
why the mistake survived a compile: `JPEGFILE::fHandle` is `void*`
(`freeink-sdk/libs/book/FreeInkBook/third_party/jpegdec/src/JPEGDEC.h:140`),
so every callback's `reinterpret_cast` type-checks against any pointer type.

- Introduced: `d05825bc4` (blue-noise image engine; first released in v2.18.0).
- Still present in v2.19.0 (`git show v2.19.0:.../JpegToFramebufferConverter.cpp`
  lines 106 and 115 cast to `imagebake::DataSource*`).
- **Already fixed on the current base**: the fork's upstream merge `bb34353d2`
  (2026-12-09, merging upstream `7286c8158` / PR #4575) resolved the conflict
  in `JpegToFramebufferConverter.cpp` by keeping the `JpegFileSource*` casts.
  Upstream #4575 itself used `HalFile*` because upstream has no `DataSource`
  seam. The fix is **not** in v2.19.0.

### Audit of the other file-backed decoders (all consistent)

| Decoder | Open returns | Read / seek cast | Verdict |
| --- | --- | --- | --- |
| `lib/Epub/Epub/converters/JpegToFramebufferConverter.cpp` | `void*` over `JpegFileSource*` | `JpegFileSource*` (fixed) | consistent, untyped seam |
| `lib/JpegToBmpConverter/JpegToBmpConverter.cpp:37` (`bmpJpegOpen`) | `HalFile*` (static pointer) | `HalFile*` (`:51`, `:61`) | consistent |
| `lib/Epub/Epub/converters/PngToFramebufferConverter.cpp:197` (`pngOpenWithHandle`) | `HalFile*` | `HalFile*` (`:216`, `:222`) | consistent |
| `lib/Epub/Epub/converters/GifToFramebufferConverter.cpp:379` (`gifOpenWithHandle`) | `HalFile*` | `HalFile*` (`:401`, `:416`) | consistent |
| `freeink-sdk/.../jpegdec/src/JPEGDisplay.inl` | `File*` | `File*` | internally consistent |

By-path callers of the JPEG framebuffer converter: the OPDS/EPUB details
cover (`DetailsActivity`), the standalone image viewer on non-TTF boards
(`BmpViewerActivity.cpp:148`, TTF boards go through the SDK `ImageRenderer`),
and the `.jpg` custom sleep cover (`BmpViewerActivity::saveJpegSleepCover`,
`BmpViewerActivity.cpp:593`).

### What still needed closing

1. Four independent `reinterpret_cast`s with no shared typed seam — a future
   refactor of the handle can silently reintroduce the mismatch because the
   compiler cannot see through `void*`.
2. No host regression test covers the file-callback contract.
3. The comment at `JpegToFramebufferConverter.cpp:33` (and the moved copy)
   still claimed the callbacks receive a `HalFile*`.
4. Issue #366 was open with no PR referencing it.

## Decision

1. **Extract the file callbacks into one unit**:
   `lib/Epub/Epub/converters/JpegFileSource.h` + `.cpp` own `JpegFileSource`
   and the four JPEGDEC callbacks (`jpegOpen`, `jpegClose`, `jpegRead`,
   `jpegSeek`). `JpegToFramebufferConverter.cpp` keeps its decode path and
   uses the same callback table; behavior is unchanged.
2. **One typed handle seam**:
   - `JpegFileSource* jpegFileHandle(void* handle)` is the single conversion
     from `JPEGFILE::fHandle` back to the handle; close, read, and seek all
     call it (no callback casts `fHandle` itself).
   - `JpegFileSource* jpegOpenFileSource(const char* filename, int32_t* size)`
     is the typed open; `jpegOpen()` is a one-line wrapper with JPEGDEC's
     `void*(const char*, int32_t*)` signature.
   - Two `static_assert`s pin the contract: `jpegOpen` matches
     `JPEG_OPEN_CALLBACK*`, and `jpegOpenFileSource` returns
     `JpegFileSource*`, so a type change on either side fails to compile
     instead of corrupting `fHandle` at runtime.
3. **Host regression test** `test/jpeg_file_callbacks`: a real baseline JPEG
   fixture is loaded into the stub `HalStorage` and read through
   `jpegOpen`/`jpegRead`/`jpegSeek`/`jpegClose`, asserting the reported size,
   chunked reads, `JPEGFILE::iPos` tracking, byte-for-byte reassembly, seeks
   (start, mid, past EOF), and close/re-open lifetime. The suite also opens
   the fixture through `JPEGDEC::open()` with these callbacks and asserts the
   32x32 dimensions parse. With the pre-fix `imagebake::DataSource*` cast the
   callback reads/seek fail on the host stub; on device the same cast calls a
   heap pointer as a function and crashes.
4. **Documentation alignment**: the stale `HalFile*` callback comment in
   `JpegToFramebufferConverter.cpp` is corrected, and the historical
   "callbacks over `HalFile`" phrase in
   `docs/design/2026-09-13-psram-image-staging.md` is clarified to name the
   per-open handle that wraps the `HalFile`.

### Non-goals

- No change to decode behavior, scaling, dithering, or caching.
- No change to the PNG/GIF/BMP decoders or the SDK.
- No on-device verification harness; the OPDS details page remains the
  owner's flash check.

## Decision log (DRY > SOLID > KISS)

Each conflict is settled by the highest-priority principle among DRY, SOLID,
and KISS; the losing option and its cost are recorded.

| # | Decision | Winning principle | Losing option and cost |
| --- | --- | --- | --- |
| 1 | One `jpegFileHandle()` accessor shared by close/read/seek instead of a `reinterpret_cast` in each callback. | **DRY** | Keeping four independent casts costs nothing visually but repeats the same handle-type assumption four times; the one copy that drifted from `jpegOpen()`'s return type produced #366. |
| 2 | One typed open (`jpegOpenFileSource` returning `JpegFileSource*`) plus a thin `void*` wrapper pinned by `static_assert`. | **SOLID** (single point of type conversion) backed by DRY | Returning `void*` directly from the only open function would be simpler (KISS) but severs the compiler-checked link between the producer and the accessor; any handle-type change would compile silently into the same class of bug. |
| 3 | Plain `JpegFileSource` struct + free functions; no template, `std::variant`, or tagged-handle wrapper. | **KISS** | A generic typed handle would cost template instantiations and code size for one concrete JPEGDEC callback table, and its type still erases to `void*` at the JPEGDEC boundary — no safety gain. |
| 4 | Keep the existing per-open `new (std::nothrow)`/`delete` ownership in the moved open/close pair. | **KISS** (minimal diff) | Switching to `makeUniqueNoThrow` would require releasing the `unique_ptr` at the `void*` return and re-adopting it in close; the allocation is pre-existing, lived through v2.18.0–v2.19.0, and is not part of the defect. |
| 5 | Test the four callbacks directly, plus one `JPEGDEC::open()` parse check, not the full decode pipeline. | **KISS** | The direct callback assertions pin the handle contract with no decoder in the loop; the vendored JPEGDEC is only a single host TU (`jpegdec_impl.cpp`), so opening the fixture through it adds one cheap test for the real consumer's `JPEGInit` path without compiling the image engine. A full `decode()` pipeline check would drag in the framebuffer stack for no contract gain. |
| 6 | Leave the PNG/GIF/BMP `HalFile*` files alone. | **KISS** / scope discipline | Routing them through a shared typed accessor would be DRY-er, but they are each already consistent and their own handle types are identical (`HalFile*`); widening the diff to touch three working converters risks unrelated regressions for no bug fix. |

### Why `void*` cannot be type-checked at the JPEGDEC boundary

`JPEGFILE::fHandle` is `void*` and `JPEGDEC::open` accepts
`JPEG_OPEN_CALLBACK` = `void*(const char*, int32_t*)`; the decoder stores
whatever the open callback returns and hands it back to close/read/seek with
no type information. No C++ cast can make that boundary safe. The
`static_assert`s guard the two points the compiler *can* see inside our
unit — the wrapper's signature matches JPEGDEC's callback typedef, and the
typed open returns `JpegFileSource*` — so the single remaining conversion
(`JpegFileSource*` ↔ `void*` in `jpegOpen` / `jpegFileHandle`) is centralized
and a future type change breaks the build rather than the device.
