#include "JpegToFramebufferConverter.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <ImageOpsConfig.h>
#include <JPEGDEC.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>

#if CROSSPOINT_ACCELERATED_IMAGES
#include "PortraitImageRows.h"
#include "PortraitImageWriter.h"
#endif

#include "DirectPixelWriter.h"
#include "DitherUtils.h"
#include "ImageBakeCache.h"
#include "ImageBakeQuantizer.h"
#include "ImageDecodeSource.h"

namespace {

// Context struct passed through JPEGDEC callbacks to avoid global mutable state.
// The draw callback receives this via pDraw->pUser (set by setUserPointer()).
// The file I/O callbacks receive the HalFile* via pFile->fHandle (set by jpegOpen()).
struct JpegContext {
  GfxRenderer* renderer{nullptr};
  const RenderConfig* config{nullptr};
  int screenWidth{0};
  int screenHeight{0};

  // Visible source dimensions after JPEGDEC's built-in scaling
  int scaledSrcWidth{0};
  int scaledSrcHeight{0};
  int cropLeft{0};
  int cropTop{0};

  // Final output dimensions
  int dstWidth{0};
  int dstHeight{0};

  // Fine scale in 16.16 fixed-point (ESP32-C3 has no FPU).
  // X and Y axes use separate scale factors: the aspect ratio of the output (dstWidth/dstHeight)
  // may differ from the source (srcWidth/srcHeight) due to integer rounding of displayHeight.
  // Using a single (X-based) scale for both axes causes the wrong srcRow to be skipped
  // during nearest-neighbor downscaling, potentially losing critical image content.
  int32_t fineScaleFPX{1 << 16};  // X: src -> dst column mapping
  int32_t invScaleFPX{1 << 16};   // X: dst -> src column mapping
  int32_t fineScaleFPY{1 << 16};  // Y: src -> dst row mapping
  int32_t invScaleFPY{1 << 16};   // Y: dst -> src row mapping

  imagebake::BandCacheWriter cache;
  bool caching{false};
  bool aborted{false};  // predecode abort fired mid-decode (see jpegDrawCallback)

  uint32_t lastYieldMs{0};  // throttle state for yieldDuringDecode()

#if CROSSPOINT_ACCELERATED_IMAGES
  portraitImage::LevelRows levelRows;
#endif
};

// Decode source (design Amendment B.2): the file path wraps a HalFile in
// the shared DataSource shape. The state is PER OPEN and owned by the
// callback pair — a module-static source would let a concurrent dimension
// probe overwrite the source a decode is reading (the dimension fallbacks
// do not hold the decode bus, review 2026-11-21). The memory path keeps
// JPEGDEC's native openRAM.
namespace {
struct JpegFileSource {
  HalFile file;
  imagebake::DataSource source;
};
}  // namespace

#if CROSSPOINT_ACCELERATED_IMAGES
bool canBatchPortrait(const JpegContext& ctx, const DirectPixelWriter& pixels) {
  // Larger targets retain the scalar writer's existing 16-bit byte-offset behavior.
  const bool fitsLegacyOffsets = pixels.displayWidthBytes > 0 && pixels.clipRows >= 0 &&
                                 static_cast<uint64_t>(pixels.clipRows) * pixels.displayWidthBytes <= 65536;
  return ctx.config->useDithering && !ctx.config->preserveAlpha && !pixels.ditherBw && pixels.fb && fitsLegacyOffsets &&
         pixels.phyXStepX == 0 && (pixels.phyYStepX == 1 || pixels.phyYStepX == -1) &&
         (pixels.phyXStepY == 1 || pixels.phyXStepY == -1) && ctx.config->x >= 0 && ctx.config->y >= 0 &&
         ctx.config->x < ctx.screenWidth && ctx.config->y < ctx.screenHeight && ctx.dstWidth > 0 && ctx.dstHeight > 0;
}

void allocatePortraitLevels(JpegContext& ctx) {
  DirectPixelWriter pixels;
  pixels.init(*ctx.renderer);
  if (!canBatchPortrait(ctx, pixels)) return;
  ctx.levelRows.allocate(std::min(ctx.dstWidth, ctx.screenWidth - ctx.config->x), "JPG");
}

// Only this callback's completed rectangle is pending; never retain MCU pieces.
struct JpegPortraitBatch {
  DirectPixelWriter& pixels;
  DirectCacheWriter* const cache;
  uint8_t* const levels;
  const size_t stride;
  const int x, width;
  const int localX;
  const int configY;
  int localY{0};
  int y{0}, rows{0};

  JpegPortraitBatch(JpegContext& ctx, DirectPixelWriter& pixels, DirectCacheWriter* cache, int x, int width, int localX)
      : pixels(pixels),
        cache(cache),
        levels(ctx.levelRows.data() && width <= ctx.levelRows.width() && canBatchPortrait(ctx, pixels)
                   ? ctx.levelRows.data()
                   : nullptr),
        stride(ctx.levelRows.stride()),
        x(x),
        width(width),
        localX(localX),
        configY(ctx.config->y) {}
  JpegPortraitBatch(const JpegPortraitBatch&) = delete;
  JpegPortraitBatch& operator=(const JpegPortraitBatch&) = delete;
  ~JpegPortraitBatch() { flush(); }

  uint8_t* beginRow(int outY) {
    if (!levels) return nullptr;
    if (rows == 0) {
      y = outY;
      localY = outY - configY;
    }
    return levels + rows * stride;
  }

  void endRow(int outY) {
    if (!levels) return;
    auto* row = levels + rows * stride;
    portraitImage::finishDitheredRow(row, width, localX, localY, x, outY, cache);
    ++rows;
    if (rows == portraitImage::batchRows(pixels, y, 8)) flush();
  }

  void flush() {
    if (rows == 0) return;
    portraitImage::writeLevels(pixels, levels, stride, rows, width, x, y);
    rows = 0;
  }
};
#endif

// File I/O callbacks use the per-open JpegFileSource handle owned by
// jpegOpen()/jpegClose(); its source member wraps the caller-owned HalFile.
void* jpegOpen(const char* filename, int32_t* size) {
  auto* src = new (std::nothrow) JpegFileSource();
  if (src == nullptr) {
    LOG_ERR("JPG", "OOM: JPEG source handle");
    return nullptr;
  }
  // JPEGDEC releases this handle through jpegClose().
  if (!Storage.openFileForRead("JPG", std::string(filename), src->file)) {
    delete src;
    return nullptr;
  }
  src->source = imagebake::halFileSource(src->file);
  if (!src->source.openSource(size)) {
    delete src;
    return nullptr;
  }
  return src;
}

void jpegClose(void* handle) {
  auto* src = reinterpret_cast<JpegFileSource*>(handle);
  if (src != nullptr) {
    src->source.closeSource();
    delete src;
  }
}

// JPEGDEC tracks file position via pFile->iPos internally (e.g. JPEGGetMoreData
// checks iPos < iSize to decide whether more data is available). The callbacks
// MUST maintain iPos to match the actual source position, otherwise progressive
// JPEGs with large headers fail during parsing.
int32_t jpegRead(JPEGFILE* pFile, uint8_t* pBuf, int32_t len) {
  auto* handle = reinterpret_cast<JpegFileSource*>(pFile->fHandle);
  if (handle == nullptr) return 0;
  const int32_t bytesRead = handle->source.readSource(pBuf, len);
  if (bytesRead < 0) return 0;
  pFile->iPos += bytesRead;
  return bytesRead;
}

int32_t jpegSeek(JPEGFILE* pFile, int32_t pos) {
  auto* handle = reinterpret_cast<JpegFileSource*>(pFile->fHandle);
  if (handle == nullptr) return -1;
  if (!handle->source.seekSource(pos)) return -1;
  pFile->iPos = pos;
  return pos;
}

// JPEGDEC object is ~17 KB due to internal decode buffers.
// Heap-allocate on demand so memory is only used during active decode.
constexpr size_t JPEG_DECODER_APPROX_SIZE = 20 * 1024;
constexpr size_t MIN_FREE_HEAP_FOR_JPEG = JPEG_DECODER_APPROX_SIZE + 16 * 1024;

// Choose JPEGDEC's built-in scale factor for coarse downscaling.
// Returns the scale denominator (1, 2, 4, or 8) and sets jpegScaleOption.
int chooseJpegScale(float targetScale, int& jpegScaleOption) {
  if (targetScale <= 0.125f) {
    jpegScaleOption = JPEG_SCALE_EIGHTH;
    return 8;
  }
  if (targetScale <= 0.25f) {
    jpegScaleOption = JPEG_SCALE_QUARTER;
    return 4;
  }
  if (targetScale <= 0.5f) {
    jpegScaleOption = JPEG_SCALE_HALF;
    return 2;
  }
  jpegScaleOption = 0;
  return 1;
}

// Fixed-point 16.16 arithmetic avoids software float emulation on ESP32-C3 (no FPU).
constexpr int FP_SHIFT = 16;
constexpr int32_t FP_ONE = 1 << FP_SHIFT;
constexpr int32_t FP_MASK = FP_ONE - 1;

int jpegDrawCallback(JPEGDRAW* pDraw) {
  JpegContext* ctx = reinterpret_cast<JpegContext*>(pDraw->pUser);
  if (!ctx || !ctx->config || !ctx->renderer) return 0;

  // Predecode abort (worker decodes only; the foreground leaves the hook
  // null): returning 0 stops JPEGDEC's pixel loops at this band boundary.
  // JPEGDEC still reports success (DecodeJPEG returns iErr == 0), so the
  // converter must check ctx->aborted after decode() and treat the decode as
  // failed — otherwise finalize() would zero-fill the unflushed rows into a
  // size-valid but wrong cache.
  if (ctx->config->abortPoll != nullptr && ctx->config->abortPoll(ctx->config->abortCtx)) {
    ctx->aborted = true;
    return 0;
  }

  ImageToFramebufferDecoder::yieldDuringDecode(ctx->lastYieldMs);

  // In EIGHT_BIT_GRAYSCALE mode, pPixels contains 8-bit grayscale values
  // Buffer is densely packed: stride = pDraw->iWidth, valid columns = pDraw->iWidthUsed
  uint8_t* pixels = reinterpret_cast<uint8_t*>(pDraw->pPixels);
  const int stride = pDraw->iWidth;
  const int validW = pDraw->iWidthUsed;
  const int blockH = pDraw->iHeight;

  if (stride <= 0 || blockH <= 0 || validW <= 0) return 1;

  const bool useDithering = ctx->config->useDithering;
  bool caching = ctx->caching;
  const int32_t fineScaleFPX = ctx->fineScaleFPX;
  const int32_t invScaleFPX = ctx->invScaleFPX;
  const int32_t fineScaleFPY = ctx->fineScaleFPY;
  const int32_t invScaleFPY = ctx->invScaleFPY;
  GfxRenderer& renderer = *ctx->renderer;
  const int cfgX = ctx->config->x;
  const int cfgY = ctx->config->y;
  const int blockX = pDraw->x - ctx->cropLeft;
  const int blockY = pDraw->y - ctx->cropTop;

  // Determine destination pixel range covered by this source block
  const int srcYEnd = blockY + blockH;
  const int srcXEnd = blockX + validW;

  int dstYStart = (int)((int64_t)blockY * fineScaleFPY >> FP_SHIFT);
  int dstYEnd = (srcYEnd >= ctx->scaledSrcHeight) ? ctx->dstHeight : (int)((int64_t)srcYEnd * fineScaleFPY >> FP_SHIFT);
  int dstXStart = (int)((int64_t)blockX * fineScaleFPX >> FP_SHIFT);
  int dstXEnd = (srcXEnd >= ctx->scaledSrcWidth) ? ctx->dstWidth : (int)((int64_t)srcXEnd * fineScaleFPX >> FP_SHIFT);

  // Pre-clamp destination ranges to screen bounds (eliminates per-pixel screen checks)
  int clampYMax = ctx->dstHeight;
  if (ctx->screenHeight - cfgY < clampYMax) clampYMax = ctx->screenHeight - cfgY;
  if (dstYStart < -cfgY) dstYStart = -cfgY;
  if (dstYEnd > clampYMax) dstYEnd = clampYMax;

  int clampXMax = ctx->dstWidth;
  if (ctx->screenWidth - cfgX < clampXMax) clampXMax = ctx->screenWidth - cfgX;
  if (dstXStart < -cfgX) dstXStart = -cfgX;
  if (dstXEnd > clampXMax) dstXEnd = clampXMax;

  if (dstYStart >= dstYEnd || dstXStart >= dstXEnd) return 1;

  // Pre-compute orientation and render-mode state once per callback invocation
  DirectPixelWriter pw;
  pw.init(renderer);

  // The cache streams to disk one MCU-row band at a time. Flushing rows below
  // this block (raster order guarantees they are final) repositions the band;
  // cacheOriginY then maps screen rows to the band-local buffer rows. If a flush
  // write fails, stop caching for the rest of this decode (and let finalize drop
  // the partial file) rather than writing past the band buffer.
  DirectCacheWriter cw;
  int cacheOriginY = 0;
  if (caching) {
    if (!ctx->cache.advanceTo(dstYStart)) {
      caching = false;
      ctx->caching = false;
    } else {
      cw.init(ctx->cache.buffer.get(), ctx->cache.bytesPerRow, ctx->cache.bandRows, ctx->cache.originX);
      cacheOriginY = ctx->config->y + ctx->cache.bandStart;
    }
  }

#if CROSSPOINT_ACCELERATED_IMAGES
  JpegPortraitBatch batch(*ctx, pw, caching ? &cw : nullptr, cfgX + dstXStart, dstXEnd - dstXStart, dstXStart);

#endif

  // === 1:1 fast path: no scaling math ===
  if (fineScaleFPX == FP_ONE && fineScaleFPY == FP_ONE) {
    for (int dstY = dstYStart; dstY < dstYEnd; dstY++) {
      const int outY = cfgY + dstY;
      pw.beginRow(outY);
      if (caching) cw.beginRow(outY, cacheOriginY);
#if CROSSPOINT_ACCELERATED_IMAGES
      uint8_t* grayRow = batch.beginRow(outY);
#endif
      const uint8_t* row = &pixels[(dstY - blockY) * stride];
      for (int dstX = dstXStart; dstX < dstXEnd; dstX++) {
        const int outX = cfgX + dstX;
        uint8_t gray = row[dstX - blockX];
#if CROSSPOINT_ACCELERATED_IMAGES
        if (grayRow) {
          grayRow[dstX - dstXStart] = gray;
          continue;
        }
#endif
        uint8_t dithered;
        if (useDithering) {
          // Build-time sink selection (design Amendment B.2): the shared
          // quantizer dispatch picks the blue-noise bake on PSRAM builds,
          // the legacy Bayer texture elsewhere.
          dithered = imagebake::sinkQuantize2bit(dstX, dstY, outX, outY, gray);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }
#if CROSSPOINT_ACCELERATED_IMAGES
      batch.endRow(outY);
#endif
    }
    return 1;
  }

  // === Bilinear interpolation (upscale: fineScale > 1.0) ===
  // Smooths block boundaries that would otherwise create visible banding
  // on progressive JPEG DC-only decode (1/8 resolution upscaled to target).
  if (fineScaleFPX > FP_ONE && fineScaleFPY > FP_ONE) {
    // Pre-compute safe X range where lx0 and lx0+1 are both in [0, validW-1].
    // Only the left/right edge pixels (typically 0-2 and 1-8 respectively) need clamping.
    int safeXStart = (int)(((int64_t)blockX * fineScaleFPX + FP_MASK) >> FP_SHIFT);
    int safeXEnd = (int)((int64_t)(blockX + validW - 1) * fineScaleFPX >> FP_SHIFT);
    if (safeXStart < dstXStart) safeXStart = dstXStart;
    if (safeXEnd > dstXEnd) safeXEnd = dstXEnd;
    if (safeXStart > safeXEnd) safeXEnd = safeXStart;

    for (int dstY = dstYStart; dstY < dstYEnd; dstY++) {
      const int outY = cfgY + dstY;
      pw.beginRow(outY);
      if (caching) cw.beginRow(outY, cacheOriginY);
#if CROSSPOINT_ACCELERATED_IMAGES
      uint8_t* grayRow = batch.beginRow(outY);
#endif
      const int32_t srcFyFP = dstY * invScaleFPY;
      const int32_t fy = srcFyFP & FP_MASK;
      const int32_t fyInv = FP_ONE - fy;
      int ly0 = (srcFyFP >> FP_SHIFT) - blockY;
      int ly1 = ly0 + 1;
      if (ly0 < 0) ly0 = 0;
      if (ly0 >= blockH) ly0 = blockH - 1;
      if (ly1 >= blockH) ly1 = blockH - 1;

      const uint8_t* row0 = &pixels[ly0 * stride];
      const uint8_t* row1 = &pixels[ly1 * stride];

      // Left edge (with X boundary clamping)
      for (int dstX = dstXStart; dstX < safeXStart; dstX++) {
        const int outX = cfgX + dstX;
        const int32_t srcFxFP = dstX * invScaleFPX;
        const int32_t fx = srcFxFP & FP_MASK;
        const int32_t fxInv = FP_ONE - fx;
        int lx0 = (srcFxFP >> FP_SHIFT) - blockX;
        int lx1 = lx0 + 1;
        if (lx0 < 0) lx0 = 0;
        if (lx1 < 0) lx1 = 0;
        if (lx0 >= validW) lx0 = validW - 1;
        if (lx1 >= validW) lx1 = validW - 1;

        int top = ((int)row0[lx0] * fxInv + (int)row0[lx1] * fx) >> FP_SHIFT;
        int bot = ((int)row1[lx0] * fxInv + (int)row1[lx1] * fx) >> FP_SHIFT;
        uint8_t gray = (uint8_t)((top * fyInv + bot * fy) >> FP_SHIFT);

#if CROSSPOINT_ACCELERATED_IMAGES
        if (grayRow) {
          grayRow[dstX - dstXStart] = gray;
          continue;
        }
#endif
        uint8_t dithered;
        if (useDithering) {
          // Build-time sink selection (design Amendment B.2): the shared
          // quantizer dispatch picks the blue-noise bake on PSRAM builds,
          // the legacy Bayer texture elsewhere.
          dithered = imagebake::sinkQuantize2bit(dstX, dstY, outX, outY, gray);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }

      // Interior (no X boundary checks — lx0 and lx0+1 guaranteed in bounds)
      for (int dstX = safeXStart; dstX < safeXEnd; dstX++) {
        const int outX = cfgX + dstX;
        const int32_t srcFxFP = dstX * invScaleFPX;
        const int32_t fx = srcFxFP & FP_MASK;
        const int32_t fxInv = FP_ONE - fx;
        const int lx0 = (srcFxFP >> FP_SHIFT) - blockX;

        int top = ((int)row0[lx0] * fxInv + (int)row0[lx0 + 1] * fx) >> FP_SHIFT;
        int bot = ((int)row1[lx0] * fxInv + (int)row1[lx0 + 1] * fx) >> FP_SHIFT;
        uint8_t gray = (uint8_t)((top * fyInv + bot * fy) >> FP_SHIFT);

#if CROSSPOINT_ACCELERATED_IMAGES
        if (grayRow) {
          grayRow[dstX - dstXStart] = gray;
          continue;
        }
#endif
        uint8_t dithered;
        if (useDithering) {
          // Build-time sink selection (design Amendment B.2): the shared
          // quantizer dispatch picks the blue-noise bake on PSRAM builds,
          // the legacy Bayer texture elsewhere.
          dithered = imagebake::sinkQuantize2bit(dstX, dstY, outX, outY, gray);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }

      // Right edge (with X boundary clamping)
      for (int dstX = safeXEnd; dstX < dstXEnd; dstX++) {
        const int outX = cfgX + dstX;
        const int32_t srcFxFP = dstX * invScaleFPX;
        const int32_t fx = srcFxFP & FP_MASK;
        const int32_t fxInv = FP_ONE - fx;
        int lx0 = (srcFxFP >> FP_SHIFT) - blockX;
        int lx1 = lx0 + 1;
        if (lx0 >= validW) lx0 = validW - 1;
        if (lx1 >= validW) lx1 = validW - 1;

        int top = ((int)row0[lx0] * fxInv + (int)row0[lx1] * fx) >> FP_SHIFT;
        int bot = ((int)row1[lx0] * fxInv + (int)row1[lx1] * fx) >> FP_SHIFT;
        uint8_t gray = (uint8_t)((top * fyInv + bot * fy) >> FP_SHIFT);

#if CROSSPOINT_ACCELERATED_IMAGES
        if (grayRow) {
          grayRow[dstX - dstXStart] = gray;
          continue;
        }
#endif
        uint8_t dithered;
        if (useDithering) {
          // Build-time sink selection (design Amendment B.2): the shared
          // quantizer dispatch picks the blue-noise bake on PSRAM builds,
          // the legacy Bayer texture elsewhere.
          dithered = imagebake::sinkQuantize2bit(dstX, dstY, outX, outY, gray);
        } else {
          dithered = gray / 85;
          if (dithered > 3) dithered = 3;
        }
        pw.writePixel(outX, dithered);
        if (caching) cw.writePixel(outX, dithered);
      }
#if CROSSPOINT_ACCELERATED_IMAGES
      batch.endRow(outY);
#endif
    }
    return 1;
  }

  // === Nearest-neighbor (downscale: fineScale < 1.0) ===
  for (int dstY = dstYStart; dstY < dstYEnd; dstY++) {
    const int outY = cfgY + dstY;
    pw.beginRow(outY);
    if (caching) cw.beginRow(outY, cacheOriginY);
#if CROSSPOINT_ACCELERATED_IMAGES
    uint8_t* grayRow = batch.beginRow(outY);
#endif
    const int32_t srcFyFP = dstY * invScaleFPY;
    int ly = (srcFyFP >> FP_SHIFT) - blockY;
    if (ly < 0) ly = 0;
    if (ly >= blockH) ly = blockH - 1;
    const uint8_t* row = &pixels[ly * stride];

    for (int dstX = dstXStart; dstX < dstXEnd; dstX++) {
      const int outX = cfgX + dstX;
      const int32_t srcFxFP = dstX * invScaleFPX;
      int lx = (srcFxFP >> FP_SHIFT) - blockX;
      if (lx < 0) lx = 0;
      if (lx >= validW) lx = validW - 1;
      uint8_t gray = row[lx];

#if CROSSPOINT_ACCELERATED_IMAGES
      if (grayRow) {
        grayRow[dstX - dstXStart] = gray;
        continue;
      }
#endif
      uint8_t dithered;
      if (useDithering) {
        // Build-time sink selection (design Amendment B.2): the shared
        // quantizer dispatch picks the blue-noise bake on PSRAM builds,
        // the legacy Bayer texture elsewhere.
        dithered = imagebake::sinkQuantize2bit(dstX, dstY, outX, outY, gray);
      } else {
        dithered = gray / 85;
        if (dithered > 3) dithered = 3;
      }
      pw.writePixel(outX, dithered);
      if (caching) cw.writePixel(outX, dithered);
    }
#if CROSSPOINT_ACCELERATED_IMAGES
    batch.endRow(outY);
#endif
  }

  return 1;
}

}  // namespace

// Core decode path shared by the file-backed and memory-backed sources.
// `jpeg` must already be open; the caller owns the ScopedCleanup close.
static bool decodeToFramebufferFromOpen(JPEGDEC& jpeg, GfxRenderer& renderer, const RenderConfig& config,
                                        bool& cacheWritten);

bool JpegToFramebufferConverter::getDimensionsStatic(const std::string& imagePath, ImageDimensions& out) {
  size_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < MIN_FREE_HEAP_FOR_JPEG) {
    LOG_ERR("JPG", "Not enough heap for JPEG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_JPEG);
    return false;
  }

  std::unique_ptr<JPEGDEC> jpeg(new (std::nothrow) JPEGDEC());
  if (!jpeg) {
    LOG_ERR("JPG", "Failed to allocate JPEG decoder for dimensions");
    return false;
  }

  const int rc = jpeg->open(imagePath.c_str(), jpegOpen, jpegClose, jpegRead, jpegSeek, nullptr);
  const ScopedCleanup cleanup{[&jpeg]() { jpeg->close(); }};
  if (rc != 1) {
    LOG_ERR("JPG", "Failed to open JPEG for dimensions (err=%d): %s", jpeg->getLastError(), imagePath.c_str());
    return false;
  }

  const int width = jpeg->getWidth();
  const int height = jpeg->getHeight();
  if (!validateAndStoreDimensions(width, height, out, "JPEG")) return false;
  LOG_DBG("JPG", "Image dimensions: %dx%d", width, height);

  return true;
}

bool JpegToFramebufferConverter::getDimensionsStatic(const uint8_t* data, size_t size, ImageDimensions& out) {
  if (!data || size == 0) {
    LOG_ERR("JPG", "Invalid memory source for JPEG dimensions");
    return false;
  }

  const size_t freeHeap = HalMemory::getDefaultHeap().freeBytes;
  if (freeHeap < MIN_FREE_HEAP_FOR_JPEG) {
    LOG_ERR("JPG", "Not enough heap for JPEG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_JPEG);
    return false;
  }

  std::unique_ptr<JPEGDEC> jpeg(new (std::nothrow) JPEGDEC());
  if (!jpeg) {
    LOG_ERR("JPG", "Failed to allocate JPEG decoder for dimensions");
    return false;
  }

  int rc = jpeg->openRAM(const_cast<uint8_t*>(data), static_cast<int>(size), nullptr);
  const ScopedCleanup cleanup{[&jpeg]() { jpeg->close(); }};
  if (rc != 1) {
    LOG_ERR("JPG", "Failed to open JPEG for dimensions (err=%d): memory source", jpeg->getLastError());
    return false;
  }

  return validateAndStoreDimensions(jpeg->getWidth(), jpeg->getHeight(), out, "JPEG");
}

bool JpegToFramebufferConverter::decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer,
                                                     const RenderConfig& config) {
  bool cacheWritten;
  return decodeToFramebuffer(imagePath, renderer, config, cacheWritten);
}

bool JpegToFramebufferConverter::decodeToFramebuffer(const std::string& imagePath, GfxRenderer& renderer,
                                                     const RenderConfig& config, bool& cacheWritten) {
  cacheWritten = false;
  LOG_DBG("JPG", "Decoding JPEG: %s", imagePath.c_str());

  size_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < MIN_FREE_HEAP_FOR_JPEG) {
    LOG_ERR("JPG", "Not enough heap for JPEG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_JPEG);
    return false;
  }

  std::unique_ptr<JPEGDEC> jpeg(new (std::nothrow) JPEGDEC());
  if (!jpeg) {
    LOG_ERR("JPG", "Failed to allocate JPEG decoder");
    return false;
  }

  const int rc = jpeg->open(imagePath.c_str(), jpegOpen, jpegClose, jpegRead, jpegSeek, jpegDrawCallback);
  const ScopedCleanup cleanup{[&jpeg]() { jpeg->close(); }};
  if (rc != 1) {
    LOG_ERR("JPG", "Failed to open JPEG (err=%d): %s", jpeg->getLastError(), imagePath.c_str());
    return false;
  }

  return decodeToFramebufferFromOpen(*jpeg, renderer, config, cacheWritten);
}

bool JpegToFramebufferConverter::decodeToFramebuffer(uint8_t* data, size_t size, GfxRenderer& renderer,
                                                     const RenderConfig& config) {
  if (data == nullptr || size == 0) {
    LOG_ERR("JPG", "Invalid memory source for JPEG decode");
    return false;
  }

  LOG_DBG("JPG", "Decoding JPEG from memory (%u bytes)", static_cast<unsigned>(size));

  const size_t freeHeap = HalMemory::getDefaultHeap().freeBytes;
  if (freeHeap < MIN_FREE_HEAP_FOR_JPEG) {
    LOG_ERR("JPG", "Not enough heap for JPEG decoder (%u free, need %u)", freeHeap, MIN_FREE_HEAP_FOR_JPEG);
    return false;
  }

  std::unique_ptr<JPEGDEC> jpeg(new (std::nothrow) JPEGDEC());
  if (!jpeg) {
    LOG_ERR("JPG", "Failed to allocate JPEG decoder");
    return false;
  }

  // openRAM() reads the buffer without mutating it.
  const int rc = jpeg->openRAM(data, static_cast<int>(size), jpegDrawCallback);
  const ScopedCleanup cleanup{[&jpeg]() { jpeg->close(); }};
  if (rc != 1) {
    LOG_ERR("JPG", "Failed to open JPEG from memory (err=%d)", jpeg->getLastError());
    return false;
  }

  // The memory path cannot report the cache outcome to its callers (the
  // decoder interface has no cacheWritten variant for in-memory sources).
  bool cacheWritten = false;
  return decodeToFramebufferFromOpen(*jpeg, renderer, config, cacheWritten);
}

static bool decodeToFramebufferFromOpen(JPEGDEC& jpeg, GfxRenderer& renderer, const RenderConfig& config,
                                        bool& cacheWritten) {
  JpegContext ctx;
  ctx.renderer = &renderer;
  ctx.config = &config;
  ctx.screenWidth = renderer.getScreenWidth();
  ctx.screenHeight = renderer.getScreenHeight();

  ImageDimensions sourceDimensions;
  if (!ImageToFramebufferDecoder::validateAndStoreDimensions(jpeg.getWidth(), jpeg.getHeight(), sourceDimensions,
                                                             "JPEG"))
    return false;
  const int srcWidth = sourceDimensions.width;
  const int srcHeight = sourceDimensions.height;
  const float cropX = std::clamp(config.sourceCropX, 0.0f, 0.99f);
  const float cropY = std::clamp(config.sourceCropY, 0.0f, 0.99f);
  const int visibleWidth = srcWidth - 2 * static_cast<int>(srcWidth * cropX / 2);
  const int visibleHeight = srcHeight - 2 * static_cast<int>(srcHeight * cropY / 2);

  bool isProgressive = jpeg.getJPEGType() == JPEG_MODE_PROGRESSIVE;
  if (isProgressive) {
    LOG_INF("JPG", "Progressive JPEG detected - decoding DC coefficients only (lower quality)");
  }

  // Calculate overall target scale
  float targetScale;
  int destWidth, destHeight;

  if (config.useExactDimensions && config.maxWidth > 0 && config.maxHeight > 0) {
    destWidth = config.maxWidth;
    destHeight = config.maxHeight;
    targetScale = (float)destWidth / visibleWidth;
  } else {
    float scaleX =
        (config.maxWidth > 0 && visibleWidth > config.maxWidth) ? (float)config.maxWidth / visibleWidth : 1.0f;
    float scaleY =
        (config.maxHeight > 0 && visibleHeight > config.maxHeight) ? (float)config.maxHeight / visibleHeight : 1.0f;
    targetScale = (scaleX < scaleY) ? scaleX : scaleY;
    if (targetScale > 1.0f) targetScale = 1.0f;

    destWidth = (int)(visibleWidth * targetScale);
    destHeight = (int)(visibleHeight * targetScale);
  }

  // Choose JPEGDEC built-in scaling for coarse downscaling.
  // Progressive JPEGs: JPEGDEC forces JPEG_SCALE_EIGHTH internally (DC-only
  // decode produces 1/8 resolution). We must match this to avoid the if/else
  // priority chain in DecodeJPEG selecting a different scale.
  int jpegScaleOption;
  int jpegScaleDenom;
  if (isProgressive) {
    jpegScaleOption = JPEG_SCALE_EIGHTH;
    jpegScaleDenom = 8;
  } else {
    jpegScaleDenom = chooseJpegScale(targetScale, jpegScaleOption);
  }

  if (destWidth <= 0 || destHeight <= 0) {
    LOG_ERR("JPG", "Degenerate output dimensions %dx%d, skipping render", destWidth, destHeight);
    return false;
  }

  ctx.scaledSrcWidth = (srcWidth + jpegScaleDenom - 1) / jpegScaleDenom;
  ctx.scaledSrcHeight = (srcHeight + jpegScaleDenom - 1) / jpegScaleDenom;
  ctx.cropLeft = static_cast<int>(ctx.scaledSrcWidth * cropX / 2);
  ctx.cropTop = static_cast<int>(ctx.scaledSrcHeight * cropY / 2);
  ctx.scaledSrcWidth -= 2 * ctx.cropLeft;
  ctx.scaledSrcHeight -= 2 * ctx.cropTop;
  ctx.dstWidth = destWidth;
  ctx.dstHeight = destHeight;
  ctx.fineScaleFPX = (int32_t)((int64_t)destWidth * FP_ONE / ctx.scaledSrcWidth);
  ctx.invScaleFPX = (int32_t)((int64_t)ctx.scaledSrcWidth * FP_ONE / destWidth);
  ctx.fineScaleFPY = (int32_t)((int64_t)destHeight * FP_ONE / ctx.scaledSrcHeight);
  ctx.invScaleFPY = (int32_t)((int64_t)ctx.scaledSrcHeight * FP_ONE / destHeight);

  LOG_DBG("JPG", "JPEG %dx%d -> %dx%d (scale %.2f, jpegScale 1/%d, fineScale %.2f)%s", srcWidth, srcHeight, destWidth,
          destHeight, targetScale, jpegScaleDenom, (float)destWidth / ctx.scaledSrcWidth,
          isProgressive ? " [progressive]" : "");

  // Set pixel type to 8-bit grayscale (must be after open())
  jpeg.setPixelType(EIGHT_BIT_GRAYSCALE);
  jpeg.setUserPointer(&ctx);

  // Start streaming the pixel cache to disk. The band only needs to hold the
  // tallest single decode block: a JPEGDEC MCU cell is at most 16 scaled-source
  // rows tall, which our fine scale maps to this many output rows.
  ctx.caching = !config.cachePath.empty();
  if (ctx.caching) {
    const int maxBlockDstRows = (int)(((int64_t)16 * ctx.fineScaleFPY) >> FP_SHIFT) + 2;
    if (!ctx.cache.begin(config.cachePath.c_str(), destWidth, destHeight, config.x, config.y, maxBlockDstRows,
                         imagebake::pathIdentity(config.cachePath.c_str(), imagebake::kFramebufferCacheLetter))) {
      LOG_ERR("JPG", "Failed to start cache stream, continuing without caching");
      ctx.caching = false;
    }
  }

#if CROSSPOINT_ACCELERATED_IMAGES
  // Preserve cache allocation priority; this optional tile can always fail safely.
  allocatePortraitLevels(ctx);
#endif

  unsigned long decodeStart = millis();
  ctx.lastYieldMs = decodeStart;
  const int rc = jpeg.decode(0, 0, jpegScaleOption);
  unsigned long decodeTime = millis() - decodeStart;

  // Predecode abort fired mid-decode: drop the partial cache and report
  // failure (finalize() would zero-fill the unflushed rows into a size-valid
  // but wrong cache — JPEGDEC's draw-callback stop does not by itself set an
  // error, so the aborted flag is the authoritative signal).
  if (ctx.aborted) {
    if (ctx.caching) ctx.cache.abort();
    return false;
  }

  if (rc != 1) {
    LOG_ERR("JPG", "Decode failed (rc=%d, lastError=%d)", rc, jpeg.getLastError());
    if (ctx.caching) ctx.cache.abort();
    return false;
  }

  LOG_DBG("JPG", "JPEG decoding complete - render time: %lu ms", decodeTime);

  // Finalize the streamed cache file. Note: a flush failure mid-decode clears
  // ctx.caching (the partial file is dropped), so re-read the flag here.
  if (ctx.caching) {
    cacheWritten = ctx.cache.finalize();
  }

  return true;
}

bool JpegToFramebufferConverter::supportsFormat(const std::string& extension) {
  return FsHelpers::hasJpgExtension(extension);
}
