# Home Thumb Bake — Legacy Atkinson for the 1-bit Section

**Status:** Accepted — implemented in PR #352.
**Date:** 2026-12-01
**Author:** Antoine Aflalo (Belphemur)
**Supersedes:** only the 1-bit home-thumb decision in
`2026-11-20-cover-image-pipeline.md` and `2026-11-25-image-pipeline-adr.md`;
both records otherwise remain in force.

## Decision

Issue #351 reported home covers that looked too light or too dark after the
blue-noise 1-bit bake. The owner decision is to use the legacy Atkinson error
diffusion again for the home card's 1-bit thumb. EPUB in-page images, the 2-bit
cover and sleep section, GIF covers, Details/OPDS covers, and no-PSRAM output
keep their existing bakes.

This is a per-surface reversal, not a rejection of the shared bake core:
`lib/ImageBake` and the combined cache layout are unchanged.

## As built

- `JpegToBmpConverter.cpp` and `PngToBmpConverter.cpp` pass `BmpBake::Legacy`
  to the dual-sink thumbnail writer while the full-cover writer remains on
  `BmpBake::BlueNoise`.
- `imagebake::kCoverCacheLetter` moves `'c'` to `'d'`. The combined cache's
  identity byte and hash change, so a stale `'c'` file fails validation and
  regenerates once. The fixed `cover_c<cropChar>_<height>.pxc` filename tag
  is unrelated to the revision byte and does not change.
- `Epub::generateThumbBmp()` treats combined-cache generation as an optional
  migration when a legacy `thumb_<height>.bmp` already exists. A failed
  migration leaves the legacy thumbnail and template intact.
- Both home loaders validate the resolved cover path before accepting an
  existing file, so a persisted combined-cache template with an obsolete
  revision letter regenerates instead of staying blank.

The regenerated 2-bit section is byte-identical blue-noise output; only the
thumb section's payload changes. `quantizeGray1bit` and `kUseBlueNoiseBake`
remain for the standalone 1-bit converter paths and the documented fallback.

## Verification

Host `CoverCacheTest`, `ImageBakeQuantizerTest`, `ImageBakeBmpStreamTest`, and
`BmpStreamWriterTest` cover revision rejection and both dither paths. Firmware
builds cover PSRAM and non-PSRAM targets. Owner hardware checks remain: start
from a `'c'` cache and confirm one regeneration, compare Base and Lyra thumb
geometries for JPEG and PNG covers, confirm GIF/no-PSRAM output is unchanged,
and watch for regeneration OOM or latency spikes.
