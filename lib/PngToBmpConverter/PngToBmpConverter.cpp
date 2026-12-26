#include "PngToBmpConverter.h"

#include <HalDisplay.h>
#include <HalStorage.h>
#include <ImageOpsConfig.h>
#include <InflateStream.h>
#include <Logging.h>
#include <Memory.h>

#include <cstdio>
#include <cstring>

#include "BmpStreamWriter.h"
// PSRAM staging source view (HalMemoryFile) for the memory-backed decode path.
#include "Epub/converters/ImageToFramebufferDecoder.h"

#if CROSSPOINT_ACCELERATED_IMAGES
#include <ImageOps.h>
#endif

// Paeth predictor function per PNG spec
inline uint8_t paethPredictor(uint8_t a, uint8_t b, uint8_t c) {
  int p = static_cast<int>(a) + b - c;
  int pa = p > a ? p - a : a - p;
  int pb = p > b ? p - b : b - p;
  int pc = p > c ? p - c : c - p;
  if (pa <= pb && pa <= pc) return a;
  if (pb <= pc) return b;
  return c;
}

namespace {
// PNG constants
uint8_t PNG_SIGNATURE[8] = {137, 80, 78, 71, 13, 10, 26, 10};

// PNG color types
enum PngColorType : uint8_t {
  PNG_COLOR_GRAYSCALE = 0,
  PNG_COLOR_RGB = 2,
  PNG_COLOR_PALETTE = 3,
  PNG_COLOR_GRAYSCALE_ALPHA = 4,
  PNG_COLOR_RGBA = 6,
};

// PNG filter types
enum PngFilter : uint8_t {
  PNG_FILTER_NONE = 0,
  PNG_FILTER_SUB = 1,
  PNG_FILTER_UP = 2,
  PNG_FILTER_AVERAGE = 3,
  PNG_FILTER_PAETH = 4,
};

// Read a big-endian 32-bit value from the source view (templated so the same
// core serves SD files and PSRAM staging)
template <typename SourceView>
bool readBE32(SourceView& file, uint32_t& value) {
  uint8_t buf[4];
  if (file.read(buf, 4) != 4) return false;
  value = (static_cast<uint32_t>(buf[0]) << 24) | (static_cast<uint32_t>(buf[1]) << 16) |
          (static_cast<uint32_t>(buf[2]) << 8) | buf[3];
  return true;
}

}  // namespace

// Context for streaming PNG decompression; templated on the source view
// (HalFileView for SD files, HalMemoryFile for PSRAM staging).
template <typename SourceView>
struct PngDecodeContextT {
  InflateStream reader;
  SourceView* file;

  // PNG image properties
  uint32_t width;
  uint32_t height;
  uint8_t bitDepth;
  uint8_t colorType;
  uint8_t bytesPerPixel;  // after expanding sub-byte depths
  uint32_t rawRowBytes;   // bytes per raw row (without filter byte)

  // Scanline buffers
  uint8_t* currentRow;   // current defiltered scanline
  uint8_t* previousRow;  // previous defiltered scanline

  // Chunk reading state
  uint32_t chunkBytesRemaining;  // bytes left in current IDAT chunk
  bool idatFinished;             // no more IDAT chunks

  // File read buffer for feeding the inflate stream
  uint8_t readBuf[2048];

  // RGB palette from PLTE, compacted in place when acceleration is enabled.
  uint8_t palette[256 * 3];
  int paletteSize;
};

// PSRAM staging source view for the memory-backed decode path.
using PngDecodeContext = PngDecodeContextT<HalMemoryFile>;

static uint8_t rgbToGray(const uint8_t* rgb, unsigned stride = 1) {
#if CROSSPOINT_ACCELERATED_IMAGES
  return (rgb[0] * 77u + rgb[stride] * 150u + rgb[2 * stride] * 29u) >> 8;
#else
  return (rgb[0] * 25u + rgb[stride] * 50u + rgb[2 * stride] * 25u) / 100;
#endif
}

#if CROSSPOINT_ACCELERATED_IMAGES
// Templated on the source view: the fork decodes both SD files and PSRAM
// staging through PngDecodeContextT<SourceView>.
template <typename SourceView>
static void prepareGrayPalette(PngDecodeContextT<SourceView>& ctx) {
  // Empty/missing PLTE retains the existing entry-zero fallback.
  const int entries = ctx.paletteSize > 0 ? ctx.paletteSize : 1;
  for (int i = 0; i < entries; ++i) {
    const auto* rgb = ctx.palette + i * 3;
    // Forward compaction leaves unread RGB entries untouched.
    ctx.palette[i] = rgbToGray(rgb);
  }
}
#else
static uint8_t packedSample(const uint8_t* row, uint32_t x, unsigned depth) {
  const unsigned perByte = 8 / depth;
  return (row[x / perByte] >> (8 - depth - (x % perByte) * depth)) & ((1u << depth) - 1);
}
#endif

// Read the next IDAT chunk header, skipping non-IDAT chunks
// Returns true if an IDAT chunk was found
template <typename SourceView>
static bool findNextIdatChunk(PngDecodeContextT<SourceView>& ctx) {
  while (true) {
    uint32_t chunkLen;
    if (!readBE32(*ctx.file, chunkLen)) return false;

    uint8_t chunkType[4];
    if (ctx.file->read(chunkType, 4) != 4) return false;

    if (memcmp(chunkType, "IDAT", 4) == 0) {
      ctx.chunkBytesRemaining = chunkLen;
      return true;
    }

    // Skip this chunk's data + 4-byte CRC
    // Use seek to skip efficiently
    if (!ctx.file->seekCur(chunkLen + 4)) return false;

    // If we hit IEND, there are no more chunks
    if (memcmp(chunkType, "IEND", 4) == 0) {
      return false;
    }
  }
}

// Fill callback: reads the next batch of IDAT data from the source
template <typename SourceView>
static size_t pngIdatFillCallback(void* vctx, const uint8_t** data) {
  auto* ctx = static_cast<PngDecodeContextT<SourceView>*>(vctx);

  if (ctx->idatFinished) return 0;

  // Skip 4-byte CRC and find next IDAT chunk when current chunk is exhausted
  while (ctx->chunkBytesRemaining == 0) {
    if (!ctx->file->seekCur(4)) {  // skip 4-byte CRC of previous IDAT
      ctx->idatFinished = true;
      return 0;
    }
    if (!findNextIdatChunk(*ctx)) {
      ctx->idatFinished = true;
      return 0;
    }
  }

  // Read from current IDAT chunk into the read buffer
  size_t toRead = sizeof(ctx->readBuf);
  if (toRead > ctx->chunkBytesRemaining) toRead = ctx->chunkBytesRemaining;

  const int bytesRead = ctx->file->read(ctx->readBuf, toRead);
  if (bytesRead <= 0) {
    ctx->idatFinished = true;
    return 0;
  }

  ctx->chunkBytesRemaining -= bytesRead;
  *data = ctx->readBuf;
  return static_cast<size_t>(bytesRead);
}

// Decode one scanline: decompress filter byte + raw bytes, then unfilter
template <typename SourceView>
static bool decodeScanline(PngDecodeContextT<SourceView>& ctx) {
  // Decompress filter byte
  uint8_t filterType;
  if (!ctx.reader.read(&filterType, 1)) return false;

  // Decompress raw row data into currentRow
  if (!ctx.reader.read(ctx.currentRow, ctx.rawRowBytes)) return false;

  // Apply reverse filter
  const int bpp = ctx.bytesPerPixel;

  switch (filterType) {
    case PNG_FILTER_NONE:
      break;

    case PNG_FILTER_SUB:
      for (uint32_t i = bpp; i < ctx.rawRowBytes; i++) {
        ctx.currentRow[i] += ctx.currentRow[i - bpp];
      }
      break;

    case PNG_FILTER_UP:
      for (uint32_t i = 0; i < ctx.rawRowBytes; i++) {
        ctx.currentRow[i] += ctx.previousRow[i];
      }
      break;

    case PNG_FILTER_AVERAGE:
      for (uint32_t i = 0; i < ctx.rawRowBytes; i++) {
        uint8_t a = (i >= static_cast<uint32_t>(bpp)) ? ctx.currentRow[i - bpp] : 0;
        uint8_t b = ctx.previousRow[i];
        ctx.currentRow[i] += (a + b) / 2;
      }
      break;

    case PNG_FILTER_PAETH:
      for (uint32_t i = 0; i < ctx.rawRowBytes; i++) {
        uint8_t a = (i >= static_cast<uint32_t>(bpp)) ? ctx.currentRow[i - bpp] : 0;
        uint8_t b = ctx.previousRow[i];
        uint8_t c = (i >= static_cast<uint32_t>(bpp)) ? ctx.previousRow[i - bpp] : 0;
        ctx.currentRow[i] += paethPredictor(a, b, c);
      }
      break;

    default:
      LOG_ERR("PNG", "Unknown filter type: %d", filterType);
      return false;
  }

  return true;
}

// Batch-convert an entire scanline to grayscale.
// Branches once on colorType/bitDepth, then runs a tight loop for the whole row.
template <typename SourceView>
static void convertScanlineToGray(const PngDecodeContextT<SourceView>& ctx, uint8_t* grayRow) {
  const uint8_t* src = ctx.currentRow;
  const uint32_t w = ctx.width;

  switch (ctx.colorType) {
    case PNG_COLOR_GRAYSCALE:
      if (ctx.bitDepth == 8) {
        memcpy(grayRow, src, w);
      } else if (ctx.bitDepth == 16) {
        for (uint32_t x = 0; x < w; x++) grayRow[x] = src[x * 2];
      } else {
        const unsigned scale = 255u / ((1u << ctx.bitDepth) - 1);
#if CROSSPOINT_ACCELERATED_IMAGES
        imageops::unpackIndexSpan(src, grayRow, w, static_cast<imageops::IndexDepth>(ctx.bitDepth));
        for (uint32_t x = 0; x < w; x++) grayRow[x] *= scale;
#else
        for (uint32_t x = 0; x < w; x++) grayRow[x] = packedSample(src, x, ctx.bitDepth) * scale;
#endif
      }
      break;

    case PNG_COLOR_RGB:
      if (ctx.bitDepth == 8) {
#if CROSSPOINT_ACCELERATED_IMAGES
        imageops::rgb24ToGraySpan(src, grayRow, w);
#else
        for (uint32_t x = 0; x < w; x++) grayRow[x] = rgbToGray(src + x * 3);
#endif
      } else {
        for (uint32_t x = 0; x < w; x++) {
          grayRow[x] = rgbToGray(src + x * 6, 2);
        }
      }
      break;

    case PNG_COLOR_PALETTE: {
#if CROSSPOINT_ACCELERATED_IMAGES
      imageops::unpackIndexSpan(src, grayRow, w, static_cast<imageops::IndexDepth>(ctx.bitDepth));
#endif
      const uint8_t* pal = ctx.palette;
      const int palSize = ctx.paletteSize;
      for (uint32_t x = 0; x < w; x++) {
#if CROSSPOINT_ACCELERATED_IMAGES
        const uint8_t idx = grayRow[x];
#else
        const uint8_t idx = packedSample(src, x, ctx.bitDepth);
#endif
        const unsigned entry = idx < palSize ? idx : 0;
#if CROSSPOINT_ACCELERATED_IMAGES
        grayRow[x] = pal[entry];
#else
        grayRow[x] = rgbToGray(pal + entry * 3);
#endif
      }
      break;
    }

    case PNG_COLOR_GRAYSCALE_ALPHA:
      if (ctx.bitDepth == 8) {
        for (uint32_t x = 0; x < w; x++) grayRow[x] = src[x * 2];
      } else {
        for (uint32_t x = 0; x < w; x++) grayRow[x] = src[x * 4];
      }
      break;

    case PNG_COLOR_RGBA:
      if (ctx.bitDepth == 8) {
        for (uint32_t x = 0; x < w; x++) {
          grayRow[x] = rgbToGray(src + x * 4);
        }
      } else {
        for (uint32_t x = 0; x < w; x++) {
          grayRow[x] = rgbToGray(src + x * 8, 2);
        }
      }
      break;

    default:
      memset(grayRow, 128, w);
      break;
  }
}

// Decode core, source-agnostic: the view must provide read(void*, size_t)
// and seekCur(int64_t). File path instantiates it with HalFileView, PSRAM
// staging with HalMemoryFile.
// The dual-sink tail (thumbOut + its target box + emitted-dims out-params)
// serves the combined cover cache (design Amendment B.1): one decode emits
// the sleep-cover 2-bit BMP and the home-thumb 1-bit BMP together. Null
// thumbOut keeps the single-sink behavior every other caller uses.
template <typename SourceView>
static bool pngToBmpStreamCoreImpl(SourceView& pngFile, Print& bmpOut, int targetWidth, int targetHeight, bool oneBit,
                                   bool crop, bool originalThresholds, bool gray8Requested, Print* thumbOut = nullptr,
                                   int thumbTargetWidth = 0, int thumbTargetHeight = 0, uint16_t* outCoverW = nullptr,
                                   uint16_t* outCoverH = nullptr, uint16_t* outThumbW = nullptr,
                                   uint16_t* outThumbH = nullptr) {
  // 8-bit output is used only for the gray copies stored after sleep covers, on gray-UI builds.
#if CROSSPOINT_GRAY_UI
  const bool gray8 = gray8Requested;
#else
  (void)gray8Requested;
  constexpr bool gray8 = false;
#endif
  LOG_DBG("PNG", "Converting PNG to %s BMP (target: %dx%d)%s", oneBit ? "1-bit" : "2-bit", targetWidth, targetHeight,
          thumbOut != nullptr ? " + thumb section" : "");

  // Verify PNG signature
  uint8_t sig[8];
  if (pngFile.read(sig, 8) != 8 || memcmp(sig, PNG_SIGNATURE, 8) != 0) {
    LOG_ERR("PNG", "Invalid PNG signature");
    return false;
  }

  // Read IHDR chunk
  uint32_t ihdrLen;
  if (!readBE32(pngFile, ihdrLen)) return false;

  uint8_t ihdrType[4];
  if (pngFile.read(ihdrType, 4) != 4 || memcmp(ihdrType, "IHDR", 4) != 0) {
    LOG_ERR("PNG", "Missing IHDR chunk");
    return false;
  }

  uint32_t width, height;
  if (!readBE32(pngFile, width) || !readBE32(pngFile, height)) return false;

  uint8_t ihdrRest[5];
  if (pngFile.read(ihdrRest, 5) != 5) return false;

  uint8_t bitDepth = ihdrRest[0];
  uint8_t colorType = ihdrRest[1];
  uint8_t compression = ihdrRest[2];
  uint8_t filter = ihdrRest[3];
  uint8_t interlace = ihdrRest[4];

  // Skip IHDR CRC
  pngFile.seekCur(4);

  LOG_DBG("PNG", "Image: %ux%u, depth=%u, color=%u, interlace=%u", width, height, bitDepth, colorType, interlace);

  if (compression != 0 || filter != 0) {
    LOG_ERR("PNG", "Unsupported compression/filter method");
    return false;
  }

  if (interlace != 0) {
    LOG_ERR("PNG", "Interlaced PNGs not supported");
    return false;
  }

  // Safety limits
  constexpr int MAX_IMAGE_WIDTH = 2048;
  constexpr int MAX_IMAGE_HEIGHT = 3072;

  if (width > MAX_IMAGE_WIDTH || height > MAX_IMAGE_HEIGHT || width == 0 || height == 0) {
    LOG_ERR("PNG", "Image too large or zero (%ux%u)", width, height);
    return false;
  }

  // Calculate bytes per pixel and raw row bytes
  uint8_t bytesPerPixel;
  uint32_t rawRowBytes;

  switch (colorType) {
    case PNG_COLOR_GRAYSCALE:
      if (bitDepth != 1 && bitDepth != 2 && bitDepth != 4 && bitDepth != 8 && bitDepth != 16) {
        LOG_ERR("PNG", "Unsupported grayscale PNG bit depth: %u", bitDepth);
        return false;
      }
      if (bitDepth == 16) {
        bytesPerPixel = 2;
        rawRowBytes = width * 2;
      } else if (bitDepth == 8) {
        bytesPerPixel = 1;
        rawRowBytes = width;
      } else {
        // Sub-byte: 1, 2, or 4 bits
        bytesPerPixel = 1;
        rawRowBytes = (width * bitDepth + 7) / 8;
      }
      break;
    case PNG_COLOR_RGB:
      bytesPerPixel = (bitDepth == 16) ? 6 : 3;
      rawRowBytes = width * bytesPerPixel;
      break;
    case PNG_COLOR_PALETTE:
      if (bitDepth != 1 && bitDepth != 2 && bitDepth != 4 && bitDepth != 8) {
        LOG_ERR("PNG", "Unsupported indexed PNG bit depth: %u", bitDepth);
        return false;
      }
      bytesPerPixel = 1;
      rawRowBytes = (width * bitDepth + 7) / 8;
      break;
    case PNG_COLOR_GRAYSCALE_ALPHA:
      bytesPerPixel = (bitDepth == 16) ? 4 : 2;
      rawRowBytes = width * bytesPerPixel;
      break;
    case PNG_COLOR_RGBA:
      bytesPerPixel = (bitDepth == 16) ? 8 : 4;
      rawRowBytes = width * bytesPerPixel;
      break;
    default:
      LOG_ERR("PNG", "Unsupported color type: %d", colorType);
      return false;
  }

  // Validate raw row bytes won't cause memory issues
  if (rawRowBytes > 16384) {
    LOG_ERR("PNG", "Row too large: %u bytes", rawRowBytes);
    return false;
  }

  // Initialize decode context
  PngDecodeContextT<SourceView> ctx = {};
  ctx.file = &pngFile;
  ctx.width = width;
  ctx.height = height;
  ctx.bitDepth = bitDepth;
  ctx.colorType = colorType;
  ctx.bytesPerPixel = bytesPerPixel;
  ctx.rawRowBytes = rawRowBytes;
  ctx.paletteSize = 0;

  const size_t scanlineRowBytes = rawRowBytes;
  auto scanlineRows = makeUniqueNoThrow<uint8_t[]>(scanlineRowBytes * 2);
  if (!scanlineRows) {
    LOG_ERR("PNG", "OOM: scanline buffers (%u bytes each)", rawRowBytes);
    return false;
  }
  ctx.currentRow = scanlineRows.get();
  ctx.previousRow = ctx.currentRow + scanlineRowBytes;

  // Scan for PLTE chunk (palette) and first IDAT chunk
  // We need to read chunks until we find IDAT, collecting PLTE along the way
  bool foundIdat = false;
  while (!foundIdat) {
    uint32_t chunkLen;
    if (!readBE32(pngFile, chunkLen)) break;

    uint8_t chunkType[4];
    if (pngFile.read(chunkType, 4) != 4) break;

    if (memcmp(chunkType, "PLTE", 4) == 0) {
      int entries = chunkLen / 3;
      if (entries > 256) entries = 256;
      ctx.paletteSize = entries;
      size_t palBytes = entries * 3;
      pngFile.read(ctx.palette, palBytes);
      // Skip any remaining palette data
      if (chunkLen > palBytes) pngFile.seekCur(chunkLen - palBytes);
      pngFile.seekCur(4);  // CRC
    } else if (memcmp(chunkType, "IDAT", 4) == 0) {
      ctx.chunkBytesRemaining = chunkLen;
      foundIdat = true;
    } else if (memcmp(chunkType, "IEND", 4) == 0) {
      break;
    } else {
      // Skip unknown chunk
      pngFile.seekCur(chunkLen + 4);
    }
  }

  if (!foundIdat) {
    LOG_ERR("PNG", "No IDAT chunk found");
    return false;
  }

#if CROSSPOINT_ACCELERATED_IMAGES
  if (colorType == PNG_COLOR_PALETTE) prepareGrayPalette(ctx);
#endif

  // Initialize streaming decompressor with 32KB window for back-reference history
  if (!ctx.reader.init(true)) {
    LOG_ERR("PNG", "Failed to init inflate stream");
    return false;
  }
  ctx.reader.setFill(pngIdatFillCallback<SourceView>, &ctx);
  // Keep zlib framing but skip the extra checksum pass over the cover pixels.
  ctx.reader.setZlibWrapped(InflateStream::Adler32::Skip);

  int outWidth;
  int outHeight;
  if (!calculateBmpOutputSize(width, height, targetWidth, targetHeight, crop, outWidth, outHeight)) return false;
  LOG_DBG("PNG", "Scaling %ux%u -> %dx%d (target %dx%d)", width, height, outWidth, outHeight, targetWidth,
          targetHeight);

  BmpStreamWriter output;
  // Covers bake through the shared blue-noise quantizer (design
  // 2026-11-20-cover-image-pipeline.md section 2, decision 1: both
  // originalThresholds variants); the revert is kUseBlueNoiseBake in
  // BmpStreamWriter.cpp. 8-bit gray rows bypass the bake.
  if (!output.begin(bmpOut, outWidth, outHeight, oneBit, originalThresholds, BmpBake::BlueNoise, gray8)) return false;

  GrayRowScaler scaler;
  if (!scaler.begin(width, height, output)) return false;

  BmpStreamWriter output2;
  GrayRowScaler scaler2;
  const bool dual = thumbOut != nullptr;
  if (dual) {
    // The thumb is always 1-bit crop (the home card geometry, design
    // 2026-11-20 section 3): same scanlines, its own box scaler. Home
    // thumbs use the legacy Atkinson dither (issue #351, 2026-12-01).
    int thumbW;
    int thumbH;
    if (!calculateBmpOutputSize(static_cast<int>(width), static_cast<int>(height), thumbTargetWidth, thumbTargetHeight,
                                true, thumbW, thumbH) ||
        !output2.begin(*thumbOut, thumbW, thumbH, true, false, BmpBake::Legacy)) {
      return false;
    }
    if (!scaler2.begin(static_cast<int>(width), static_cast<int>(height), output2)) return false;
  }

  auto grayRow = makeUniqueNoThrow<uint8_t[]>(width);
  if (!grayRow) {
    LOG_ERR("PNG", "OOM: grayscale row buffer (%u bytes)", width);
    return false;
  }

  bool success = true;

  for (uint32_t y = 0; y < height; y++) {
    if (!decodeScanline(ctx)) {
      LOG_ERR("PNG", "Failed to decode scanline %u", y);
      success = false;
      break;
    }

    convertScanlineToGray(ctx, grayRow.get());
    if (dual && !scaler2.writeRow(grayRow.get(), y)) {
      success = false;
      break;
    }
    if (!scaler.writeRow(grayRow.get(), y)) {
      success = false;
      break;
    }

    // Swap current/previous row buffers
    uint8_t* temp = ctx.previousRow;
    ctx.previousRow = ctx.currentRow;
    ctx.currentRow = temp;
  }

  if (success) {
    if (outCoverW != nullptr) *outCoverW = static_cast<uint16_t>(outWidth);
    if (outCoverH != nullptr) *outCoverH = static_cast<uint16_t>(outHeight);
    if (outThumbW != nullptr) *outThumbW = static_cast<uint16_t>(output2.getWidth());
    if (outThumbH != nullptr) *outThumbH = static_cast<uint16_t>(output2.getHeight());
    LOG_DBG("PNG", "Successfully converted PNG to BMP");
  }
  return success;
}

// File-source adapter: exposes the read/seek surface the core consumes over
// an SD-backed HalFile.
namespace {
struct HalFileView {
  HalFile& file;
  int read(void* buf, size_t count) { return file.read(buf, count); }
  bool seekCur(int64_t offset) { return file.seekCur(offset); }
};
}  // namespace

// File-backed wrapper: adapt the HalFile to the core's view type.
bool PngToBmpConverter::pngFileToBmpStreamInternal(HalFile& pngFile, Print& bmpOut, int targetWidth, int targetHeight,
                                                   bool oneBit, bool crop, bool originalThresholds, bool gray8) {
  HalFileView view{pngFile};
  return pngToBmpStreamCoreImpl(view, bmpOut, targetWidth, targetHeight, oneBit, crop, originalThresholds, gray8);
}
// Memory-backed wrapper for PSRAM staging: wrap the pool buffer in the view
// the core consumes and run the same decode.
bool PngToBmpConverter::pngMemToBmpStream(uint8_t* pngData, const size_t pngSize, Print& bmpOut, const bool crop,
                                          const bool originalThresholds) {
  LOG_DBG("PNG", "Converting PNG to BMP from memory (%u bytes)", static_cast<unsigned>(pngSize));

  // Use runtime display dimensions (swapped for portrait cover sizing)
  const int targetWidth = display.getDisplayHeight();
  const int targetHeight = display.getDisplayWidth();
  return pngMemToBmpStreamInternal(pngData, pngSize, bmpOut, targetWidth, targetHeight, false, crop,
                                   originalThresholds);
}

bool PngToBmpConverter::pngMemTo1BitBmpStreamWithSize(uint8_t* pngData, const size_t pngSize, Print& bmpOut,
                                                      const int targetMaxWidth, const int targetMaxHeight) {
  return pngMemToBmpStreamInternal(pngData, pngSize, bmpOut, targetMaxWidth, targetMaxHeight, true, true, false);
}

bool PngToBmpConverter::pngMemToBmpStreamInternal(uint8_t* pngData, const size_t pngSize, Print& bmpOut,
                                                  const int targetWidth, const int targetHeight, const bool oneBit,
                                                  const bool crop, const bool originalThresholds) {
  if (pngData == nullptr || pngSize == 0) {
    LOG_ERR("PNG", "Invalid memory source for PNG to BMP");
    return false;
  }

  HalMemoryFile view;
  view.attach(pngData, pngSize);
  return pngToBmpStreamCoreImpl(view, bmpOut, targetWidth, targetHeight, oneBit, crop, originalThresholds, false);
}

bool PngToBmpConverter::pngFileToBmpStream(HalFile& pngFile, Print& bmpOut, bool crop, bool originalThresholds) {
  // Use runtime display dimensions (swapped for portrait cover sizing)
  const int targetWidth = display.getDisplayHeight();
  const int targetHeight = display.getDisplayWidth();
  return pngFileToBmpStreamInternal(pngFile, bmpOut, targetWidth, targetHeight, false, crop, originalThresholds);
}

bool PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(HalFile& pngFile, Print& bmpOut, int targetMaxWidth,
                                                       int targetMaxHeight) {
  return pngFileToBmpStreamInternal(pngFile, bmpOut, targetMaxWidth, targetMaxHeight, true, true);
}

// Dual-sink entries (design Amendment B.1): the cover target is the runtime
// display pair (swapped for portrait), exactly like pngFileToBmpStream; the
// thumb target is the caller's home-card box.
bool PngToBmpConverter::pngMemToCoverSections(uint8_t* pngData, const size_t pngSize, Print& coverOut, Print& thumbOut,
                                              const int thumbTargetWidth, const int thumbTargetHeight,
                                              const bool cropped, uint16_t& coverW, uint16_t& coverH, uint16_t& thumbW,
                                              uint16_t& thumbH) {
  if (pngData == nullptr || pngSize == 0) {
    LOG_ERR("PNG", "Invalid memory source for cover sections");
    return false;
  }
  HalMemoryFile view;
  view.attach(pngData, pngSize);
  return pngToBmpStreamCoreImpl(view, coverOut, display.getDisplayHeight(), display.getDisplayWidth(), false, cropped,
                                false, false, &thumbOut, thumbTargetWidth, thumbTargetHeight, &coverW, &coverH, &thumbW,
                                &thumbH);
}

bool PngToBmpConverter::pngFileToCoverSections(HalFile& pngFile, Print& coverOut, Print& thumbOut,
                                               const int thumbTargetWidth, const int thumbTargetHeight,
                                               const bool cropped, uint16_t& coverW, uint16_t& coverH, uint16_t& thumbW,
                                               uint16_t& thumbH) {
  HalFileView view{pngFile};
  return pngToBmpStreamCoreImpl(view, coverOut, display.getDisplayHeight(), display.getDisplayWidth(), false, cropped,
                                false, false, &thumbOut, thumbTargetWidth, thumbTargetHeight, &coverW, &coverH, &thumbW,
                                &thumbH);
}

// The 8-bit grayscale twin of pngFileToBmpStream: same size and crop
bool PngToBmpConverter::pngFileToGray8BmpStream(HalFile& pngFile, Print& bmpOut, bool crop) {
  const int targetWidth = display.getDisplayHeight();
  const int targetHeight = display.getDisplayWidth();
  return pngFileToBmpStreamInternal(pngFile, bmpOut, targetWidth, targetHeight, false, crop, false, true);
}
