# OPDS cover format sniffing and details-layout fallback

Date: 2026-12-15
Status: Accepted
Owner: Antoine Aflalo (Belphemur)
Related:
  - issue #366 — "OPDS book details crash on X4 Pro: jpegRead/jpegSeek cast fHandle to the wrong type"
  - docs/design/2026-12-14-jpeg-file-handle-contract.md (the crash fix this follows up on)
  - docs/design/2026-09-13-psram-image-staging.md (image staging and decoder paths)

## Context

After the #366 crash fix, the reporter confirmed the details page no longer
reboots on X4 Pro, and reported two smaller defects when a Calibre-Web
Automated OPDS server serves a WebP cover at an extensionless URL while
labelling it `type="image/jpeg"`.

### F1 — a failed cover decode leaves reserved blank space

`DetailsActivity::paintCover` records `coverRect` whenever `spec.coverPath` is
non-empty (`src/activities/util/DetailsActivity.cpp:128-138`). Only
`spec.showCover == false` selects the text-only hero layout in `buildScreen`
(`DetailsActivity.cpp:167-179`). `render()` calls
`decoder->decodeToFramebuffer(spec.coverPath, renderer, cfg)` and discards its
`bool` result (`DetailsActivity.cpp:225-230`). When the download succeeded but
the image cannot be decoded, the page keeps the cover-sized hero and paints
nothing into the reserved rectangle instead of using the text-only layout.

### F2 — the decoder is selected from the URL, not the payload bytes

`OpdsBookBrowserActivity::loadDetailCover` chooses the temp file extension by
substring-searching the URL (`src/activities/browser/OpdsBookBrowserActivity.cpp:1002-1007`):
`.png` if present, otherwise `.jpg`. `ImageDecoderFactory::getDecoder` maps
that extension to a converter (`lib/Epub/Epub/converters/ImageDecoderFactory.cpp:18-60`).
A WebP payload served from `/opds/cover/<id>` (no extension, advertised as
`image/jpeg`) is therefore saved as `.jpg`, JPEGDEC is selected, and decoding
fails. A PNG at an extensionless URL fails the same way. The serial log also
never reveals that the payload was actually WebP.

Reporter serial evidence:

```
[HTTP] Downloaded 17922 bytes
[ERR] [JPG] Failed to open JPEG (err=4): /.crosspoint/opds_cover.jpg
```

### Adjacent-path audit

`grep -rn --include=*.cpp --include=*.h -E '\+= *"\.(jpg|png|gif)"' src lib`
returns no matches (the offending site is a ternary on line 1006, `tmp += isPng ? ".png" : ".jpg";`).
`grep -rn "getDecoder(" src lib` finds only `DetailsActivity` (the OPDS cover),
`TtfImageEngine` (hard-coded synthetic `".gif"` for the in-memory decoder),
`ChapterHtmlSlimParser`, and `ImageBlock` (EPUB archive paths staged with the
manifest's own extension). `grep -rn "downloadToFile"` shows no other
download-then-decode image path: OPDS book downloads and firmware/font
downloads are not decoded as images, OPDS has no thumbnail download path,
WebDAV only serves MIME types by filename, library covers come from the EPUB
manifest/folder filenames, and dictionary images are local archive items.
`loadDetailCover` is the only place that invents an image filename from a
remote URL before decoding.

## Decision A — decide the cover format from leading bytes

The downloaded cover is staged to an extension-neutral temp path. Its leading
12 bytes are read and classified by a pure host-testable detector
(`ImageFormatSniff.h`): JPEG (`FF D8 FF`), PNG (`89 50 4E 47 0D 0A 1A 0A`),
GIF (`GIF87a` / `GIF89a`) and WebP (`RIFF`…`WEBP`). The detected format selects
the published extension, which is what `ImageDecoderFactory` consumes. The
URL and the advertised Content-Type never select the decoder.

JPEG, PNG and GIF are decodable and published under `.jpg`, `.png` and `.gif`.
WebP is detected but has no in-tree framebuffer decoder, so it is discarded
with one log line naming the format (`Cover is WebP (unsupported) — skipping`);
unknown payloads likewise log and discard. The URL is not logged because a
server-provided cover link may carry credentials or signed query parameters.
`detailCoverPath` stays empty, so the details page receives no cover path and
shows its placeholder.

## Decision B — a failed decode falls back to the text-only layout

`DetailsActivity` latches `coverDecodeFailed` when a configured cover path
cannot be decoded (no decoder or `decodeToFramebuffer` returns false). The
failure is handled once: the activity requests one repaint and returns without
displaying the blank-cover frame. `buildScreen` asks a pure policy helper
whether the cover slot is an image, a placeholder (empty path) or text-only;
once the failure latch is set it always selects the same text-only branch and
hero-height math as `showCover == false`, so `needsLayout()`/`requestUpdate()`
converge after at most the description relayout. Decode still happens in
`render()` after `renderUi()`, off the component call chain. An empty cover
path and a successfully decoded cover keep their existing behavior.

## Decision log (DRY > SOLID > KISS)

Each conflict is settled by the highest-priority principle among DRY, SOLID,
and KISS; the losing option and its cost are recorded.

| # | Decision | Winning principle | Losing option and cost |
| --- | --- | --- | --- |
| 1 | One pure 12-byte magic detector shared by the OPDS publish path and tests, instead of URL-extension guesses or per-caller checks. | **DRY** | Keeping a URL heuristic in the activity and magic checks elsewhere repeats the "what format is this?" decision; the URL guess is exactly what misnamed WebP as JPEG in F2, and two copies would drift again. |
| 2 | Sniff a fixed 12-byte prefix (magic only); do not parse EXIF, JPEG/PNG headers, or trust Content-Type. | **KISS** | Full header/Content-Type parsing costs more code and a streaming state machine for no decoder benefit; Content-Type is demonstrably wrong from CWA and EXIF cannot change which decoder is needed. |
| 3 | Keep `ImageDecoderFactory::getDecoder` extension-based; feed it the extension derived from the sniffer. | **KISS** / scope discipline | Teaching the factory to read bytes would duplicate the sniff in the decode path, add an SD open per `getDecoder()` call, and break existing synthetic callers such as `getDecoder(".gif")` in `TtfImageEngine`. The cost is two small mappings (magic→format and extension→decoder), each pinned by tests. |
| 4 | Use `Storage.replaceFile(tmp, target)` for publication instead of manual remove + `rename`. | **KISS** | Hand-rolling remove-then-rename repeats the HAL's FAT replacement handling and would duplicate the staged-source existence check. The shared primitive is not rollback-safe: it checks that the staged source exists before touching the destination, then removes the destination and renames, so a failed rename can still leave the destination absent. That is acceptable for this disposable cover file. |
| 5 | Extract the cover-slot choice into a pure `detailsCoverMode()` helper, latched by one `coverDecodeFailed` bool in the activity. | **SOLID** (single decision seam) | Inlining the condition in `buildScreen` and `render` is smaller, but the activity needs the full UI/renderer stack on host, so the fallback contract could only be verified on device; the helper pins it in host tests. |
| 6 | Latch only failure, leaving the successful-cover path decoding per render as before. | **KISS** / minimal behavior change | Caching "cover drawn" for all renders would also skip redrawing after a later repaint unless the framebuffer retained it; it changes working behavior for no defect fix. |
| 7 | Leave the empty-cover placeholder branch unchanged (only a configured path that fails decode becomes text-only). | **KISS** / scope discipline | Treating an empty path as text-only would be more uniform, but changes the existing placeholder UI for every coverless details page, outside the reported defect. |

## Verification

Host tests pin the detector (JPEG, PNG, GIF87a/GIF89a, WebP, unknown, short and
empty buffers, no read past the provided length) and the cover-slot decision
helper. Firmware builds (`x4pro`, `default`), cppcheck and clang-format are the
activity-level gates; on-device OPDS verification with a WebP-labelled cover
remains the owner's step.
