#include "SleepActivity.h"

#include <BitmapHelpers.h>
#include <BmpToBmpConverter.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <Epub/converters/PngToFramebufferConverter.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>
#include <PNGdec.h>
#include <Xtc.h>

// Combined cover cache consumers (openCoverBitmap validates + sub-file views).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>

#include "CoverCache.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "activities/reader/BookCachePath.h"
#include "activities/reader/BookReadingStats.h"
#include "activities/reader/ReaderUtils.h"
#include "activities/reader/ReadingStatsUtils.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "images/Logo120Draw.h"
#include "images/MoonIcon.h"
#include "util/BookProgress.h"

namespace {
// Metalio: B/W sleep images use the full 0xF7 waveform instead of HALF (two
// 0xFC partials), matching the clean pass before absolute gray below.
#if FREEINK_DEVICE_METALIO_EINK4
constexpr auto kSleepClean = HalDisplay::FULL_REFRESH;
#else
constexpr auto kSleepClean = HalDisplay::HALF_REFRESH;
#endif

// The absolute gray paint has no base pass. On Metalio the prior screen shows
// through it after the panel sits unpowered, so clean with 0xF7 first.
void cleanBeforeAbsoluteGray(GfxRenderer& renderer) {
#if FREEINK_DEVICE_METALIO_EINK4
  renderer.displayBuffer(HalDisplay::FULL_REFRESH);
#else
  (void)renderer;
#endif
}

// Prefer the absolute pipeline: its base pass (displayGrayscaleBase) runs the
// non-flashing prev->current transition when a valid prior plane exists
// (Uc8279X4Driver::transitionGrayscaleBase), while Direct begins with no base
// refresh at all and its quality four-tone bank first sweeps the panel white —
// the sleep whiteout. Absolute is also what reader image pages use, so sleep
// matches them. A Direct-only driver keeps Direct; a driver reporting neither
// keeps the legacy absolute default.
HalDisplay::GrayscaleMode sleepGrayscaleMode(const GfxRenderer& renderer) {
  if (renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Absolute).supported())
    return HalDisplay::GrayscaleMode::Absolute;
  return renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Direct).supported()
             ? HalDisplay::GrayscaleMode::Direct
             : HalDisplay::GrayscaleMode::Absolute;
}

// Fallback refresh mode for the absolute/direct gray base pass. FAST lets a
// driver that consumes the fallback take its non-flashing base transition when
// it still holds a valid prior frame — the same treatment reader image pages
// get (HALF always degrades to a real B/W display(), the full-panel whiteout).
// Consumption is driver-specific, so this is not a universal transition
// change: the UC8279 X4 driver honors the fallback on the Absolute base
// (Uc8279X4Driver::displayGrayscaleBase — the non-flashing prebw settle),
// while its Direct branch returns before reading it (a Direct sleep — only
// reachable on a driver reporting Direct but not Absolute — keeps the
// driver's own quality-bank DRF against the retained planes, which never
// paints a white B/W base; honoring the fallback there is an SDK change), and
// SSD1677 absolute boards (Metalio, Sticky, Picco) ignore it too — their
// absolute pass activates the fixed gray LUT directly, so their transition is
// byte-identical with either argument. X3 keeps HALF: its gray base relies on
// the resync HALF forces in HalDisplay.cpp.
HalDisplay::RefreshMode sleepBaseRefreshMode() {
  return gpio.deviceIsX3() ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
}

// The fork's sleep image bake uses ImageBake's identity-header quantizer, not
// upstream's panel-level BitmapHelpers thresholds; keep the SSD gate.
bool useOriginalCoverThresholds(const GfxRenderer& renderer) {
  return renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported() &&
         SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;
}

// Kept separate from normal custom sleep sources so alpha-overlay art does not mix with full-screen wallpapers.
constexpr char TRANSPARENT_SLEEP_ROOT_BMP[] = "/sleep-overlay.bmp";
constexpr char TRANSPARENT_SLEEP_ROOT_PNG[] = "/sleep-overlay.png";
constexpr char TRANSPARENT_SLEEP_DIR[] = "/.sleep-overlay";
constexpr char TRANSPARENT_SLEEP_LEGACY_DIR[] = "/sleep-overlay";
constexpr size_t MAX_SLEEP_FILE_NAME_LEN = 256;
constexpr uint8_t MIN_VISIBLE_ALPHA = 8;

struct BitmapPlacement {
  int x = 0;
  int y = 0;
  float cropX = 0.0f;
  float cropY = 0.0f;
};

struct OverlayBmpInfo {
  int width = 0;
  int height = 0;
  bool topDown = false;
  uint32_t dataOffset = 0;
  uint32_t rowBytes = 0;
};

uint16_t readLE16(HalFile& file) {
  const int c0 = file.read();
  const int c1 = file.read();
  const auto b0 = static_cast<uint8_t>(c0 < 0 ? 0 : c0);
  const auto b1 = static_cast<uint8_t>(c1 < 0 ? 0 : c1);
  return static_cast<uint16_t>(b0) | (static_cast<uint16_t>(b1) << 8);
}

uint32_t readLE32(HalFile& file) {
  const int c0 = file.read();
  const int c1 = file.read();
  const int c2 = file.read();
  const int c3 = file.read();
  const auto b0 = static_cast<uint8_t>(c0 < 0 ? 0 : c0);
  const auto b1 = static_cast<uint8_t>(c1 < 0 ? 0 : c1);
  const auto b2 = static_cast<uint8_t>(c2 < 0 ? 0 : c2);
  const auto b3 = static_cast<uint8_t>(c3 < 0 ? 0 : c3);
  return static_cast<uint32_t>(b0) | (static_cast<uint32_t>(b1) << 8) | (static_cast<uint32_t>(b2) << 16) |
         (static_cast<uint32_t>(b3) << 24);
}

uint32_t readBE32(HalFile& file) {
  const int c0 = file.read();
  const int c1 = file.read();
  const int c2 = file.read();
  const int c3 = file.read();
  if (c0 < 0 || c1 < 0 || c2 < 0 || c3 < 0) return 0;
  return (static_cast<uint32_t>(c0) << 24) | (static_cast<uint32_t>(c1) << 16) | (static_cast<uint32_t>(c2) << 8) |
         static_cast<uint32_t>(c3);
}

bool isValidPngHeader(HalFile& file) {
  static constexpr uint8_t PNG_SIGNATURE[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  static constexpr uint32_t MAX_SOURCE_PIXELS = 2048u * 1536u;
  uint8_t signature[8];
  if (!file.seek(0) || file.read(signature, sizeof(signature)) != static_cast<int>(sizeof(signature)) ||
      !std::equal(std::begin(signature), std::end(signature), std::begin(PNG_SIGNATURE))) {
    return false;
  }

  const uint32_t ihdrLength = readBE32(file);
  char chunkType[4];
  if (file.read(reinterpret_cast<uint8_t*>(chunkType), sizeof(chunkType)) != static_cast<int>(sizeof(chunkType)) ||
      ihdrLength != 13 || !std::equal(std::begin(chunkType), std::end(chunkType), "IHDR")) {
    return false;
  }

  const uint32_t width = readBE32(file);
  const uint32_t height = readBE32(file);
  const int bitDepth = file.read();
  const int colorType = file.read();
  const int compression = file.read();
  const int filter = file.read();
  const int interlace = file.read();

  const bool supportedBitDepth =
      bitDepth == 8 || ((colorType == PNG_PIXEL_GRAYSCALE || colorType == PNG_PIXEL_INDEXED) &&
                        (bitDepth == 1 || bitDepth == 2 || bitDepth == 4));
  const bool supportedColorType = colorType == PNG_PIXEL_GRAYSCALE || colorType == PNG_PIXEL_TRUECOLOR ||
                                  colorType == PNG_PIXEL_INDEXED || colorType == PNG_PIXEL_GRAY_ALPHA ||
                                  colorType == PNG_PIXEL_TRUECOLOR_ALPHA;
  return width > 0 && height > 0 && width <= 2048 && height <= 3072 && width * height <= MAX_SOURCE_PIXELS &&
         supportedBitDepth && supportedColorType && compression == 0 && filter == 0 && interlace == 0;
}

BitmapPlacement calculateBitmapPlacementInBounds(const int bitmapWidth, const int bitmapHeight,
                                                 const GfxRenderer& renderer, const int boundsX, const int boundsY,
                                                 const int boundsW, const int boundsH) {
  BitmapPlacement placement;

  if (bitmapWidth > boundsW || bitmapHeight > boundsH) {
    float ratio = static_cast<float>(bitmapWidth) / static_cast<float>(bitmapHeight);
    const float boundsRatio = static_cast<float>(boundsW) / static_cast<float>(boundsH);

    if (ratio > boundsRatio) {
      if (SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP) {
        placement.cropX = 1.0f - (boundsRatio / ratio);
        ratio = (1.0f - placement.cropX) * static_cast<float>(bitmapWidth) / static_cast<float>(bitmapHeight);
      }
      placement.x = boundsX;
      placement.y = boundsY + std::round((static_cast<float>(boundsH) - static_cast<float>(boundsW) / ratio) / 2);
    } else {
      if (SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP) {
        placement.cropY = 1.0f - (ratio / boundsRatio);
        ratio = static_cast<float>(bitmapWidth) / ((1.0f - placement.cropY) * static_cast<float>(bitmapHeight));
      }
      placement.x = boundsX + std::round((static_cast<float>(boundsW) - static_cast<float>(boundsH) * ratio) / 2);
      placement.y = boundsY;
    }
  } else {
    placement.x = boundsX + (boundsW - bitmapWidth) / 2;
    placement.y = boundsY + (boundsH - bitmapHeight) / 2;
  }

  return placement;
}

BitmapPlacement calculateBitmapPlacement(const int bitmapWidth, const int bitmapHeight, const GfxRenderer& renderer) {
  return calculateBitmapPlacementInBounds(bitmapWidth, bitmapHeight, renderer, 0, 0, renderer.getScreenWidth(),
                                          renderer.getScreenHeight());
}

bool parseOverlayBmpHeader(HalFile& file, OverlayBmpInfo& info, const bool logErrors) {
  if (!file) return false;
  if (!file.seek(0)) return false;

  if (readLE16(file) != 0x4D42) {
    if (logErrors) LOG_ERR("SLP", "Transparent overlay is not a BMP");
    return false;
  }

  file.seekCur(8);
  info.dataOffset = readLE32(file);

  const uint32_t dibSize = readLE32(file);
  if (dibSize < 40) {
    if (logErrors) LOG_ERR("SLP", "Unsupported BMP DIB header: %u", static_cast<unsigned>(dibSize));
    return false;
  }

  info.width = static_cast<int32_t>(readLE32(file));
  const auto rawHeight = static_cast<int32_t>(readLE32(file));
  if (rawHeight == std::numeric_limits<int32_t>::min()) {
    if (logErrors) LOG_ERR("SLP", "Bad transparent overlay dimensions: %dx%d", info.width, rawHeight);
    return false;
  }
  info.topDown = rawHeight < 0;
  info.height = info.topDown ? -rawHeight : rawHeight;

  const uint16_t planes = readLE16(file);
  const uint16_t bpp = readLE16(file);
  const uint32_t compression = readLE32(file);

  // Match Bitmap::parseHeaders(): accept BI_RGB (0) and 32bpp BI_BITFIELDS (3), but keep the same
  // byte-layout assumption as custom sleep BMPs. The renderer below treats pixels as BGRA and does not parse masks.
  if (planes != 1 || bpp != 32 || !(compression == 0 || compression == 3)) {
    if (logErrors) {
      LOG_ERR("SLP", "Transparent overlay must be 32-bit BGRA BMP (planes=%u bpp=%u comp=%u)", planes, bpp,
              static_cast<unsigned>(compression));
    }
    return false;
  }

  constexpr int MAX_IMAGE_WIDTH = 2048;
  constexpr int MAX_IMAGE_HEIGHT = 3072;
  if (info.width <= 0 || info.height <= 0 || info.width > MAX_IMAGE_WIDTH || info.height > MAX_IMAGE_HEIGHT) {
    if (logErrors) LOG_ERR("SLP", "Bad transparent overlay dimensions: %dx%d", info.width, info.height);
    return false;
  }

  info.rowBytes = static_cast<uint32_t>(info.width) * 4u;
  if (!file.seek(info.dataOffset)) {
    if (logErrors) LOG_ERR("SLP", "Failed to seek transparent overlay pixel data");
    return false;
  }

  return true;
}

uint8_t bayerThreshold4x4(const int x, const int y) {
  static constexpr uint8_t BAYER_4X4[16] = {0, 128, 32, 160, 192, 64, 224, 96, 48, 176, 16, 144, 240, 112, 208, 80};
  return BAYER_4X4[((y & 0x03) << 2) | (x & 0x03)];
}

enum class TransparentOverlayPass : uint8_t { BW, GrayscaleLsb, GrayscaleMsb };

uint8_t quantizeOverlayLum(const uint8_t lum) {
  // Match Bitmap's native-palette path: 0, 85, 170, 255 map directly to levels 0..3.
  return lum >> 6;
}

bool renderTransparentOverlayPass(HalFile& file, const OverlayBmpInfo& info, const BitmapPlacement& placement,
                                  const GfxRenderer& renderer, uint8_t* row, const TransparentOverlayPass pass) {
  if (!file.seek(info.dataOffset)) {
    LOG_ERR("SLP", "Failed to seek transparent overlay pixel data");
    return false;
  }

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const int cropPixX = std::floor(info.width * placement.cropX / 2.0f);
  const int cropPixY = std::floor(info.height * placement.cropY / 2.0f);
  const float croppedWidth = (1.0f - placement.cropX) * static_cast<float>(info.width);
  const float croppedHeight = (1.0f - placement.cropY) * static_cast<float>(info.height);

  float scale = 1.0f;
  if (croppedWidth > 0.0f && croppedHeight > 0.0f) {
    const float widthScale = static_cast<float>(pageWidth) / croppedWidth;
    const float heightScale = static_cast<float>(pageHeight) / croppedHeight;
    scale = std::min(widthScale, heightScale);
    if (scale > 1.0f) scale = 1.0f;
  }
  const bool isScaled = scale < 1.0f;

  for (int bmpY = 0; bmpY < info.height; bmpY++) {
    if (file.read(row, info.rowBytes) != static_cast<int>(info.rowBytes)) {
      LOG_ERR("SLP", "Short read in transparent overlay row %d", bmpY);
      return false;
    }

    int screenY = -cropPixY + (info.topDown ? bmpY : info.height - 1 - bmpY);
    if (isScaled) screenY = std::floor(screenY * scale);
    screenY += placement.y;

    if (screenY >= pageHeight) {
      if (info.topDown) break;
      continue;
    }
    if (screenY < 0) {
      if (!info.topDown) break;
      continue;
    }

    for (int bmpX = cropPixX; bmpX < info.width - cropPixX; bmpX++) {
      int screenX = bmpX - cropPixX;
      if (isScaled) screenX = std::floor(screenX * scale);
      screenX += placement.x;

      if (screenX >= renderer.getScreenWidth()) break;
      if (screenX < 0) continue;

      const uint8_t* pixel = row + (static_cast<size_t>(bmpX) * 4u);
      const uint8_t alpha = pixel[3];
      if (alpha < MIN_VISIBLE_ALPHA || alpha <= bayerThreshold4x4(screenX, screenY)) continue;

      const uint8_t lum = (77u * pixel[2] + 150u * pixel[1] + 29u * pixel[0]) >> 8;
      const uint8_t level = quantizeOverlayLum(lum);

      switch (pass) {
        case TransparentOverlayPass::BW:
          // Same first pass as custom bitmap sleep: all non-white levels are painted black.
          // Transparent overlay's only difference is that opaque white explicitly erases underlying text.
          renderer.drawPixel(screenX, screenY, level < 3);
          break;
        case TransparentOverlayPass::GrayscaleLsb:
        case TransparentOverlayPass::GrayscaleMsb: {
          const auto planePixel =
              grayPlanePixel(level, pass == TransparentOverlayPass::GrayscaleMsb, renderer.grayPlanesAreAbsolute());
          if (planePixel.write) renderer.drawPixel(screenX, screenY, planePixel.black);
          break;
        }
      }
    }
  }

  return true;
}

// Starts a gray plane under an overlay. Absolute planes keep the B/W base; other gray planes carry only
// the overlay's gray. Cover + Transparent redraws a gray cover (set only for absolute planes) to keep its gray levels.
// Overlay gray leaves a mask plane in the framebuffer, so a later B/W update of
// the retained sleep frame (the Picco USB charge strip) needs the B/W frame back.
// Absolute planes must keep the gray baseline: restoring the B/W frame there
// makes the next fast refresh drop the grays (Picco SSD1677).
class BwFrameKeeper {
 public:
  BwFrameKeeper(GfxRenderer& renderer, const bool keep)
      : renderer(renderer), keep(keep), stored(!keep || renderer.storeBwBuffer()) {}
  ~BwFrameKeeper() {
    if (keep && stored) renderer.restoreBwBuffer();
  }
  // False when the B/W frame could not be kept; callers must skip the gray passes.
  bool ready() const { return stored; }
  BwFrameKeeper(const BwFrameKeeper&) = delete;
  BwFrameKeeper& operator=(const BwFrameKeeper&) = delete;

 private:
  GfxRenderer& renderer;
  const bool keep;
  const bool stored;
};

// Saves the already-rendered B/W base for an absolute full-screen gray pass
// (which overwrites the framebuffer with plane data and activates the panel
// only on displayGrayBuffer()). If a plane pass fails, the base is restored and
// activated so the previous screen is never left on the panel; on success the
// backup is discarded because absolute planes keep the gray panel baseline.
class AbsoluteFrameBackup {
 public:
  AbsoluteFrameBackup(GfxRenderer& renderer, const bool needed)
      : renderer(renderer), stored(needed && renderer.storeBwBuffer()) {}
  ~AbsoluteFrameBackup() {
    if (stored) renderer.discardStoredBwBuffer();
  }
  bool ready() const { return stored; }
  void restore() {
    if (!stored) return;
    renderer.restoreBwBuffer(false);
    stored = false;
  }
  AbsoluteFrameBackup(const AbsoluteFrameBackup&) = delete;
  AbsoluteFrameBackup& operator=(const AbsoluteFrameBackup&) = delete;

 private:
  GfxRenderer& renderer;
  bool stored;
};

bool beginOverlayGrayPlane(GfxRenderer& renderer, const Bitmap* grayCover, const GfxRenderer::RenderMode plane,
                           const bool absolute) {
  if (grayCover) {
    if (grayCover->rewindToData() != BmpReaderError::Ok) return false;
    renderer.clearScreen();
  } else if (!absolute) {
    renderer.clearScreen(0x00);
  }
  renderer.setRenderMode(plane);
  if (!grayCover) return true;
  const auto placement = calculateBitmapPlacement(grayCover->getWidth(), grayCover->getHeight(), renderer);
  return renderer.drawBitmap(*grayCover, placement.x, placement.y, renderer.getScreenWidth(),
                             renderer.getScreenHeight(), placement.cropX, placement.cropY);
}

enum class AlphaOverlayResult : uint8_t { Rendered, NotAlphaOverlay, Error };
enum class AlphaScanResult : uint8_t { Useful, NotUseful, Error };

AlphaScanResult scanForUsefulAlpha(HalFile& file, const OverlayBmpInfo& info, uint8_t* row) {
  if (!file.seek(info.dataOffset)) {
    LOG_ERR("SLP", "Failed to seek transparent overlay pixel data");
    return AlphaScanResult::Error;
  }

  bool hasVisiblePixel = false;
  bool hasNonOpaquePixel = false;
  for (int bmpY = 0; bmpY < info.height; bmpY++) {
    if (file.read(row, info.rowBytes) != static_cast<int>(info.rowBytes)) {
      LOG_ERR("SLP", "Short read while checking transparent overlay row %d", bmpY);
      return AlphaScanResult::Error;
    }

    for (int bmpX = 0; bmpX < info.width; bmpX++) {
      const uint8_t alpha = row[static_cast<size_t>(bmpX) * 4u + 3u];
      hasVisiblePixel |= alpha >= MIN_VISIBLE_ALPHA;
      hasNonOpaquePixel |= alpha < 255;
      if (hasVisiblePixel && hasNonOpaquePixel) return AlphaScanResult::Useful;
    }
  }

  return AlphaScanResult::NotUseful;
}

AlphaOverlayResult tryRenderTransparentOverlayBmp(HalFile& file, GfxRenderer& renderer, const char* pathForLog,
                                                  const Bitmap* grayCover, const int progressPercent) {
  [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
  OverlayBmpInfo info;
  if (!parseOverlayBmpHeader(file, info, false)) return AlphaOverlayResult::NotAlphaOverlay;

  const auto placement = calculateBitmapPlacement(info.width, info.height, renderer);
  auto row = makeUniqueNoThrow<uint8_t[]>(info.rowBytes);
  if (!row) {
    LOG_ERR("SLP", "OOM: transparent overlay row (%u bytes)", static_cast<unsigned>(info.rowBytes));
    return AlphaOverlayResult::Error;
  }

  const auto alphaScanResult = scanForUsefulAlpha(file, info, row.get());
  if (alphaScanResult == AlphaScanResult::Error) return AlphaOverlayResult::Error;
  if (alphaScanResult == AlphaScanResult::NotUseful) return AlphaOverlayResult::NotAlphaOverlay;

  LOG_DBG("SLP", "Rendering transparent overlay: %s (%dx%d)", pathForLog, info.width, info.height);

  if (!renderTransparentOverlayPass(file, info, placement, renderer, row.get(), TransparentOverlayPass::BW))
    return AlphaOverlayResult::Error;
  // With progress text in the base framebuffer the absolute planes would erase
  // it (they repaint the whole panel from the plane content alone), so fall
  // back to the OEM fold pipeline, same as renderTransparentOverlayPng.
  const bool absolute = progressPercent < 0 && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const BwFrameKeeper bwFrame(renderer, !absolute);
  if (!bwFrame.ready()) {
    renderer.displayBuffer(kSleepClean);
    return AlphaOverlayResult::Rendered;
  }
  if (absolute) {
    cleanBeforeAbsoluteGray(renderer);
    if (!renderer.displayGrayscaleBase(sleepGrayscaleMode(renderer), sleepBaseRefreshMode()))
      return AlphaOverlayResult::Error;
  } else {
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  }

  // Absolute planes retain B/W background bits; each visible overlay pixel is rewritten in both passes.
  if (!beginOverlayGrayPlane(renderer, grayCover, GfxRenderer::GRAYSCALE_LSB, absolute) ||
      !renderTransparentOverlayPass(file, info, placement, renderer, row.get(), TransparentOverlayPass::GrayscaleLsb)) {
    renderer.setRenderMode(GfxRenderer::BW);
    // Keep the current display instead of trying another overlay with a
    // framebuffer that now contains an incomplete gray plane.
    return AlphaOverlayResult::Rendered;
  }
  renderer.copyGrayscaleLsbBuffers();

  if (!beginOverlayGrayPlane(renderer, grayCover, GfxRenderer::GRAYSCALE_MSB, absolute) ||
      !renderTransparentOverlayPass(file, info, placement, renderer, row.get(), TransparentOverlayPass::GrayscaleMsb)) {
    renderer.setRenderMode(GfxRenderer::BW);
    return AlphaOverlayResult::Rendered;
  }
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  return AlphaOverlayResult::Rendered;
}

enum class SleepRecentKind : uint8_t { Standard, Overlay };

void getLCGState(const SleepRecentKind kind, uint32_t& seed, uint32_t& state, uint16_t& indexesLeft,
                 uint16_t& indexesTotal) {
  switch (kind) {
    case SleepRecentKind::Overlay:
      APP_STATE.getSleepOverlayLCG(seed, state, indexesLeft, indexesTotal);
      break;
    case SleepRecentKind::Standard:
      APP_STATE.getSleepLCG(seed, state, indexesLeft, indexesTotal);
      break;
  }
}

void setLCGState(const SleepRecentKind kind, uint32_t seed, uint32_t state, uint16_t indexesLeft,
                 uint16_t indexesTotal) {
  switch (kind) {
    case SleepRecentKind::Overlay:
      APP_STATE.setSleepOverlayLCG(seed, state, indexesLeft, indexesTotal);
      break;
    case SleepRecentKind::Standard:
      APP_STATE.setSleepLCG(seed, state, indexesLeft, indexesTotal);
      break;
  }
}

HalFile findNextSleepCandidate(HalFile& dir, const SleepRecentKind recentKind, const bool allowPng, char* name) {
  for (auto dirFile = dir.openNextFile(); dirFile; dirFile = dir.openNextFile()) {
    if (dirFile.isDirectory()) continue;

    dirFile.getName(name, MAX_SLEEP_FILE_NAME_LEN);
    if (name[0] == '\0' || name[0] == '.') continue;

    const bool isBmp = FsHelpers::hasBmpExtension(name);
#if defined(BOARD_HAS_PSRAM)
    // PSRAM builds accept PNG for the sleep-screen renderers (design
    // Amendment B.2): the decode front end paints it directly, no
    // re-encode. BMP-only consumers (the shutdown screen's framed renderer)
    // opt out via allowPng=false. No-PSRAM builds keep the BMP-only filter.
    const bool isPng = allowPng && FsHelpers::hasPngExtension(std::string_view{name});
#else
    const bool isPng = recentKind == SleepRecentKind::Overlay && FsHelpers::hasPngExtension(std::string_view{name});
#endif
    if (!isBmp && !isPng) {
      LOG_DBG("SLP", "Skipping unsupported sleep image: %s", name);
      continue;
    }

    return dirFile;
  }
  return {};
}

bool isValidSleepCandidate(HalFile& file, const char* name) {
  if (FsHelpers::hasPngExtension(std::string_view{name})) return isValidPngHeader(file);
  Bitmap bitmap(file);
  return bitmap.parseHeaders() == BmpReaderError::Ok;
}

HalFile openSleepCandidate(const char* dirPath, uint16_t localIndex, SleepRecentKind recentKind, const bool allowPng,
                           char* name) {
  auto dir = Storage.open(dirPath);
  if (!dir || !dir.isDirectory()) return {};
  for (uint16_t index = 0; index < localIndex; ++index) {
    if (!findNextSleepCandidate(dir, recentKind, allowPng, name)) return {};
  }
  return findNextSleepCandidate(dir, recentKind, allowPng, name);
}

bool selectRandomSleepFile(const char* firstDirPath, const char* secondDirPath, const SleepRecentKind recentKind,
                           std::string& selectedPath, const bool commitRecent = true, const bool allowPng = true) {
  selectedPath.clear();
  auto name = makeUniqueNoThrow<char[]>(MAX_SLEEP_FILE_NAME_LEN);
  if (!name) {
    LOG_ERR("SLP", "OOM: sleep filename buffer");
    return false;
  }

  constexpr size_t DIRECTORY_COUNT = 2;
  const char* dirPaths[DIRECTORY_COUNT] = {firstDirPath, secondDirPath};
  uint16_t directoryCounts[DIRECTORY_COUNT] = {};
  uint16_t fileCount = 0;
  for (size_t i = 0; i < DIRECTORY_COUNT; i++) {
    auto dir = Storage.open(dirPaths[i]);
    if (!dir || !dir.isDirectory()) continue;

    const auto remainingCapacity = static_cast<uint16_t>(UINT16_MAX - fileCount);
    while (directoryCounts[i] < remainingCapacity && findNextSleepCandidate(dir, recentKind, allowPng, name.get())) {
      directoryCounts[i]++;
    }
    fileCount = static_cast<uint16_t>(fileCount + directoryCounts[i]);
  }

  if (fileCount == 0) return false;

  // Hull-Dobell theorem conditions for full period over mod 2^k: odd increment c and multiplier a = 5
  // (a - 1 divisible by 4) give period m for any seed; m = 1 is trivial.
  // https://en.wikipedia.org/wiki/Linear_congruential_generator#Period_length
  // Cycle-walking skips states >= fileCount, visiting every image once per cycle and finding a valid index
  // within at most lcgM steps.
  uint16_t lcgIndexesLeft, lcgIndexesTotal;
  uint32_t lcgSeed, lcgState;
  uint32_t lcgM = 1;

  getLCGState(recentKind, lcgSeed, lcgState, lcgIndexesLeft, lcgIndexesTotal);

  while (lcgM < fileCount) {
    lcgM <<= 1;
  }

  const uint32_t lastShownIndex = lcgIndexesTotal == fileCount ? lcgState : lcgM;
  uint32_t lcgC = (lcgSeed * 2u + 1u) % lcgM;
  const auto advanceIndex = [&]() {
    do {
      lcgState = (5u * lcgState + lcgC) % lcgM;
    } while (lcgState >= fileCount);
  };

  if (lcgIndexesLeft == 0 || lcgIndexesTotal != fileCount || lcgIndexesLeft > fileCount || lcgState >= lcgM) {
    uint16_t previousIndexes[CrossPointState::SLEEP_AVOID_REPEAT_LOOKBACK];
    uint8_t previousCount = 0;
    const uint8_t window =
        static_cast<uint8_t>(std::min<uint16_t>(fileCount / 2, CrossPointState::SLEEP_AVOID_REPEAT_LOOKBACK));
    if (lcgIndexesLeft == 0 && lcgIndexesTotal == fileCount && lcgState < fileCount) {
      // Invert the completed cycle (5 * 0xCCCCCCCD = 1 mod 2^32) to obtain recently visited indexes.
      static constexpr uint32_t LCG_MULTIPLIER_INVERSE = 0xCCCCCCCDu;
      uint32_t previousState = lcgState;
      for (uint32_t step = 0; step < lcgM && previousCount < window; ++step) {
        if (previousState < fileCount) previousIndexes[previousCount++] = static_cast<uint16_t>(previousState);
        previousState = (LCG_MULTIPLIER_INVERSE * (previousState - lcgC)) & (lcgM - 1u);
      }
    }

    lcgIndexesLeft = lcgIndexesTotal = fileCount;
    const auto isPreviousIndex = [&](uint32_t index) {
      return std::find(previousIndexes, previousIndexes + previousCount, index) != previousIndexes + previousCount;
    };

    // Find a new seed that
    // 1. doesn't immediately repeat an image
    // 2. has the fewest overlaps with previousIndexes in the remaining first "window" generations
    // 3. ideally isn't the same seed as the previous one
    uint8_t bestOverlapCount = window + 1;
    const uint32_t prevLcgSeed = lcgSeed;
    static constexpr uint8_t MAX_SEED_ATTEMPTS = 16;
    for (uint8_t attempt = 0; attempt < MAX_SEED_ATTEMPTS; ++attempt) {
      const uint32_t candidateSeed = static_cast<uint32_t>(random(lcgM));
      const uint32_t candidateC = (candidateSeed * 2u + 1u) % lcgM;
      uint32_t candidateState = candidateSeed;
      for (uint32_t step = 0; step < lcgM; ++step) {
        candidateState = (5u * candidateState + candidateC) % lcgM;
        if (candidateState < fileCount && !isPreviousIndex(candidateState)) break;
      }

      const uint32_t firstState = candidateState;
      uint8_t overlapCount = 0;

      if (previousCount > 0 && candidateSeed == prevLcgSeed) {
        // assume some overlaps for the previous seed to penalize it for selection.
        overlapCount = window > 1 ? window / 2 : 1;
      } else {
        uint8_t generatedCount = 1;
        for (uint32_t step = 0; step < lcgM && generatedCount < window && previousCount > 0; ++step) {
          candidateState = (5u * candidateState + candidateC) % lcgM;
          if (candidateState >= fileCount) continue;
          ++generatedCount;
          if (isPreviousIndex(candidateState)) ++overlapCount;
        }
      }

      if (overlapCount < bestOverlapCount) {
        bestOverlapCount = overlapCount;
        lcgSeed = candidateSeed;
        lcgState = firstState;
      }
      if (overlapCount == 0) break;
    }
    lcgC = (lcgSeed * 2u + 1u) % lcgM;
  } else {
    advanceIndex();
  }

  bool wrapped = false;
  std::unique_ptr<uint8_t[]> validCandidates;
  const auto candidateBit = [](uint32_t index) { return 1u << (index % 8); };
  for (uint16_t attempted = 0; attempted < fileCount; ++attempted) {
    if (!validCandidates || (validCandidates[lcgState / 8] & candidateBit(lcgState))) {
      const size_t directoryIndex = lcgState < directoryCounts[0] ? 0 : 1;
      const uint16_t localIndex = directoryIndex == 0 ? lcgState : lcgState - directoryCounts[0];
      const char* dirPath = dirPaths[directoryIndex];
      auto file = openSleepCandidate(dirPath, localIndex, recentKind, allowPng, name.get());
      if (!file) return !selectedPath.empty();

      if (validCandidates || isValidSleepCandidate(file, name.get())) {
        const bool deferredLast = !selectedPath.empty();
        selectedPath.reserve(strlen(dirPath) + 1 + strlen(name.get()));
        selectedPath = dirPath;
        selectedPath += '/';
        selectedPath += name.get();
        // Repeat the last image only if this search finds no other valid candidate.
        if (lcgState != lastShownIndex) {
          if (wrapped) {
            // Start the next cycle at this pick. Seeds m/2 apart use the same increment.
            if (lcgM > 2) lcgSeed = (lcgSeed + 1u + static_cast<uint32_t>(random(lcgM / 2u - 1u))) % lcgM;
          }
          if (wrapped || deferredLast) {
            // Start at this pick so a deferred image still gets a turn in the cycle.
            lcgIndexesLeft = fileCount;
          }
          // Shutdown-only picks must neither skew the sleep exclusion window nor pay
          // an SD write on the timer-wake path (which otherwise never persists).
          if (commitRecent) {
            setLCGState(recentKind, lcgSeed, lcgState, lcgIndexesLeft - 1, lcgIndexesTotal);
            APP_STATE.saveToFile();
          }
          return true;
        }
      } else {
        // Validate in directory order once, then retry in shuffle order using one bit per candidate.
        file.close();
        const size_t bitmapBytes = (static_cast<size_t>(fileCount) + 7) / 8;
        validCandidates = makeUniqueNoThrow<uint8_t[]>(bitmapBytes);
        if (!validCandidates) {
          LOG_ERR("SLP", "OOM: sleep candidate map (%zu bytes)", bitmapBytes);
          return !selectedPath.empty();
        }
        uint32_t index = 0;
        for (size_t i = 0; i < DIRECTORY_COUNT; ++i) {
          if (directoryCounts[i] == 0) continue;
          auto dir = Storage.open(dirPaths[i]);
          if (!dir || !dir.isDirectory()) return !selectedPath.empty();
          for (uint16_t entry = 0; entry < directoryCounts[i]; ++entry, ++index) {
            auto candidate = findNextSleepCandidate(dir, recentKind, allowPng, name.get());
            if (!candidate) return !selectedPath.empty();
            if (index != lcgState && isValidSleepCandidate(candidate, name.get())) {
              validCandidates[index / 8] |= candidateBit(index);
            }
          }
        }
      }
    }

    if (attempted + 1 == fileCount) break;
    if (--lcgIndexesLeft == 0) {
      lcgIndexesLeft = fileCount;
      wrapped = true;
    }
    advanceIndex();
  }

  return !selectedPath.empty();
}

bool drawSleepPopupPreservingFrame(GfxRenderer& renderer) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int frameThickness = metrics.popupFrameThickness;
  const int popupY = static_cast<int>(renderer.getScreenHeight() * metrics.popupTopOffsetRatio);
  const int popupHeight = renderer.getLineHeight(UI_12_FONT_ID) + metrics.popupMarginY * 2;
  const int bandTop = std::max(0, popupY - frameThickness);
  const int bandBottom = std::min(renderer.getScreenHeight(), popupY + popupHeight + frameThickness);
  const int bandHeight = bandBottom - bandTop;
  const size_t bandBytes = renderer.getRegionByteSize(0, bandTop, renderer.getScreenWidth(), bandHeight);

  auto savedBand = makeUniqueNoThrow<uint8_t[]>(bandBytes);
  if (!savedBand) {
    LOG_ERR("SLP", "OOM: sleep popup background (%u bytes)", static_cast<unsigned>(bandBytes));
    return false;
  }
  if (!renderer.copyRegionToBuffer(0, bandTop, renderer.getScreenWidth(), bandHeight, savedBand.get(), bandBytes)) {
    LOG_ERR("SLP", "Failed to save sleep popup background");
    return false;
  }

  GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
  if (!renderer.copyBufferToRegion(0, bandTop, renderer.getScreenWidth(), bandHeight, savedBand.get(), bandBytes)) {
    LOG_ERR("SLP", "Failed to restore sleep popup background");
    return false;
  }
  return true;
}

void releaseSdFontCachesForDecode(const GfxRenderer& renderer) {
  if (auto* fcm = renderer.getFontCacheManager()) {
    LOG_DBG("SLP", "Free heap before SD font cache release: %d bytes", ESP.getFreeHeap());
    fcm->releaseSdFontCaches();
    LOG_DBG("SLP", "Free heap before sleep image decode: %d bytes", ESP.getFreeHeap());
  }
}

void drawReadingProgressLine(const GfxRenderer& renderer, int progressPercent, uint32_t timeLeftSeconds, int pagesLeft,
                             int y = -1);

// Flush an image that is already drawn into the BW framebuffer (at the given
// placement) to the panel, running the grayscale pipeline when the bitmap
// carries gray levels. The gray plane passes only mark gray pixels, so other
// content in the base framebuffer (frames, captions, overlays) survives: on
// SSD1677 the (0,0) LUT group is a hold waveform, on UC8279 displayStart
// snapshots the base and the plane copies fold it into the absolute planes.
// allowAbsolutePlanes=false opts OUT of that folding (full-screen art only):
// absolute planes repaint the whole panel from the plane content alone, so any
// scene content the gray passes don't redraw (frame border, caption) would be
// erased from the panel. Callers whose base framebuffer carries such scene
// content must pass false. grayCover (a gray cover already drawn into the B/W
// base) gets its gray planes redrawn under overlay passes, like the panel-side
// Cover + Transparent compositing.
// deferredPreClean carries SleepActivity's pending onEnter pre-clean when the
// caller reached this function with that clean still unissued (only the
// full-screen image path does). Both base passes below repaint the whole
// panel — the absolute/Direct base pass, and the OEM fold's real B/W
// activation that a progress line forces (see renderBitmapSleepScreen) — so
// either replaces the clean; the gray-setup failure fallback
// re-issues it (with a redraw, since the frame is already in the framebuffer).
// Overlay and shutdown callers leave it null and behave exactly as before.
void displayImageWithGrayscale(GfxRenderer& renderer, const Bitmap& bitmap, const int x, const int y, const int maxW,
                               const int maxH, const float cropX, const float cropY, const bool hasGreyscale,
                               const bool preserveBackground = false, const bool allowAbsolutePlanes = true,
                               const Bitmap* grayCover = nullptr, bool* deferredPreClean = nullptr,
                               const int progressPercent = -1, const uint32_t timeLeftSeconds = 0,
                               const int pagesLeft = -1) {
  if (!hasGreyscale) {
    renderer.displayBuffer(kSleepClean);
    return;
  }

  // Absolute planes retain the B/W base image (no clear needed) and need the
  // absolute-quality base pass; the overlay pipeline repaints into cleared
  // planes over the OEM HALF base.
  const bool absolute = allowAbsolutePlanes && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const bool absoluteFullScreen = absolute && !preserveBackground;
  // Keep the B/W frame across the OEM (non-absolute) gray passes: the retained
  // sleep frame (the Picco USB charge strip) needs the B/W frame back. Absolute
  // planes must keep the gray baseline: restoring the B/W frame there makes the
  // next fast refresh drop the grays (Picco SSD1677). A full-screen absolute
  // pass still backs up the B/W base solely to recover it if the plane pass
  // fails before displayGrayBuffer() activates anything.
  const BwFrameKeeper bwFrame(renderer, !absolute);
  AbsoluteFrameBackup absoluteBackup(renderer, absoluteFullScreen);
  if (!bwFrame.ready() || (absoluteFullScreen && !absoluteBackup.ready())) {
    if (deferredPreClean && *deferredPreClean) {
      // Gray setup failed after the frame was drawn, with onEnter's pre-clean
      // still pending: clean to white, then redraw the frame so the panel
      // sequence matches the paths that issued the clean before drawing.
      *deferredPreClean = false;
      renderer.clearScreen();
      renderer.displayBuffer(kSleepClean);
      if (bitmap.rewindToData() == BmpReaderError::Ok) {
        renderer.drawBitmap(bitmap, x, y, maxW, maxH, cropX, cropY, preserveBackground);
      }
    }
    renderer.displayBuffer(kSleepClean);
    return;
  }
  // Both base passes repaint the whole panel from the drawn frame, so either
  // replaces the clean onEnter deferred for this path.
  if (deferredPreClean) *deferredPreClean = false;
  if (absolute) {
    // Full-screen modes cleaned to white in onEnter or skipped that clean for
    // this very base pass; Cover + Transparent skips the clean entirely, so
    // its plain-cover fallback cleans here.
    if (preserveBackground || SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
      cleanBeforeAbsoluteGray(renderer);
    }
    if (!renderer.displayGrayscaleBase(sleepGrayscaleMode(renderer), sleepBaseRefreshMode())) {
      if (absoluteFullScreen) {
        renderer.setRenderMode(GfxRenderer::BW);
        absoluteBackup.restore();
        renderer.displayBuffer(kSleepClean);
      }
      return;
    }
  } else {
    // OEM grayscale pipeline base. Must stay HALF: the gray nudge LUT is
    // calibrated against the pixel state the single-pass HALF waveform leaves
    // behind. A FULL (GC) base parks pixels in a different charge state and
    // the differential nudge then lands unevenly (blotchy noise in gray areas).
    // This HALF base drives the framebuffer to the panel as a real B/W
    // activation, which is the whole-panel repaint noted above.
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  }

  constexpr GfxRenderer::RenderMode grayPasses[2] = {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB};
  bool ready = true;
  for (const auto mode : grayPasses) {
    if (bitmap.rewindToData() != BmpReaderError::Ok) {
      ready = false;
      break;
    }
    if (preserveBackground) {
      if (!beginOverlayGrayPlane(renderer, grayCover, mode, absolute)) {
        ready = false;
        break;
      }
    } else {
      renderer.clearScreen(absolute ? 0xFF : 0x00);
      renderer.setRenderMode(mode);
    }
    if (!renderer.drawBitmap(bitmap, x, y, maxW, maxH, cropX, cropY, preserveBackground)) {
      ready = false;
      break;
    }
    // Absolute planes repaint the panel from plane content alone, so the
    // full-screen progress text must be drawn into each plane too. Inside an
    // absolute plane GfxRenderer forces BW glyph drawing, which writes ink as
    // 0 bits — the same value as black image ink in the plane buffers.
    if (absolute && !preserveBackground && progressPercent >= 0) {
      drawReadingProgressLine(renderer, progressPercent, timeLeftSeconds, pagesLeft);
    }
    if (mode == GfxRenderer::GRAYSCALE_LSB) {
      renderer.copyGrayscaleLsbBuffers();
    } else {
      renderer.copyGrayscaleMsbBuffers();
    }
  }
  if (ready) {
    renderer.displayGrayBuffer();
    renderer.setRenderMode(GfxRenderer::BW);
  } else if (absoluteFullScreen && absoluteBackup.ready()) {
    // The absolute route has not activated the panel yet; restore the
    // already-rendered B/W cover (+ progress text) and display it instead of
    // leaving the previous screen visible.
    LOG_ERR("SLP", "Incomplete grayscale image; falling back to B/W cover");
    renderer.setRenderMode(GfxRenderer::BW);
    absoluteBackup.restore();
    renderer.displayBuffer(kSleepClean);
  } else {
    LOG_ERR("SLP", "Incomplete grayscale image; keeping the current display");
    renderer.setRenderMode(GfxRenderer::BW);
  }
}

void drawShutdownCaption(const GfxRenderer& renderer, const int captionY) {
  // Two centered lines: the statement, then the instruction. Split at the
  // first sentence boundary (". "); translations without one fall back to a
  // single centered line.
  const char* caption = tr(STR_SHUTDOWN_PRESS_POWER);
  const char* sentenceBreak = std::strstr(caption, ". ");
  if (sentenceBreak) {
    const std::string firstLine(caption, sentenceBreak + 1);  // keep the period
    renderer.drawCenteredText(UI_10_FONT_ID, captionY, firstLine.c_str(), true);
    renderer.drawCenteredText(UI_10_FONT_ID, captionY + renderer.getLineHeight(UI_10_FONT_ID), sentenceBreak + 2, true);
  } else {
    renderer.drawCenteredText(UI_10_FONT_ID, captionY, caption, true);
  }
}

// Render-time fallback for state saved before the cache triple existed: a cold
// time-left cache with a live book path reads the book's stats record (135 B
// fixed record, no Epub allocation) to surface the persisted estimate. Pages
// left has no pre-upgrade source, so it stays unknown. Callers gate this on
// APP_STATE.openBookCacheLegacy so post-upgrade sessions that leave the
// estimate unknown never surface a stale record value, and the SD reads stay
// confined to the first boot after the upgrade.
static uint32_t loadTimeLeftFallback(const std::string& bookPath) {
  // Shared helper: empty for non-book paths, and the correct epub_/xtc_ prefix
  // per extension (a wrong prefix would only cost failed opens).
  const std::string cachePath = cachePathForBookPath(bookPath);
  if (cachePath.empty()) return 0;
  const BookReadingStats stats = BookReadingStats::load(cachePath);
  return stats.estimatedTimeLeftSeconds;
}

// Draw the current book's enriched reading-status line ("42% • ~2h 15m • 134
// pages left"), centered near the bottom of the screen (or at an explicit y
// for the framed shutdown layout). Negative progress draws nothing.
void drawReadingProgressLine(const GfxRenderer& renderer, const int progressPercent, const uint32_t timeLeftSeconds,
                             const int pagesLeft, const int y) {
  if (progressPercent < 0) return;
  char text[48];
  formatSleepProgressLine(progressPercent, timeLeftSeconds, pagesLeft, text, sizeof(text));
  renderer.drawCenteredText(UI_10_FONT_ID, y < 0 ? renderer.getScreenHeight() - 32 : y, text, true);
}

// Resolve the custom sleep art for the shutdown screen: same source order as
// the custom sleep screen, but WITHOUT committing to the recent-sleep window
// or persisting state (an SD write here would delay the timer-wake rail cut).
// Returns true when outPath holds a usable image.
bool selectShutdownCustomImage(std::string& outPath) {
  HalFile file;
  if (Storage.openFileForRead("SLP", "/sleep.bmp", file)) {
    Bitmap bitmap(file, true);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      outPath = "/sleep.bmp";
      return true;
    }
  }

  // The shutdown renderer (renderShutdownImageFramed) parses BMP only — keep
  // the selection BMP-only so mixed directories don't strand custom art
  // behind the logo fallback.
  selectRandomSleepFile("/.sleep", "/sleep", SleepRecentKind::Standard, outPath, /*commitRecent=*/false,
                        /*allowPng=*/false);
  if (!outPath.empty()) delay(100);  // Same settle window as the sleep random pick.
  return !outPath.empty();
}

// Draw one image framed for the shutdown screen: centered border (~3/4 panel,
// inset 6), caption below, cover filter applied like the sleep screen does.
// Flushes the panel itself (the bitmap must stay open through the grayscale
// passes). Returns false when the BMP is unusable and the caller must fall
// back.
bool renderShutdownImageFramed(GfxRenderer& renderer, HalFile& file, const bool dithering, const char* pathForLog,
                               const int progressPercent = -1, const uint32_t timeLeftSeconds = 0,
                               const int pagesLeft = -1) {
  Bitmap bitmap(file, dithering);
  const auto parseResult = bitmap.parseHeaders();
  if (parseResult != BmpReaderError::Ok) {
    LOG_ERR("SLP", "Invalid shutdown image BMP %s: %s", pathForLog, Bitmap::errorToString(parseResult));
    return false;
  }

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  constexpr float FRAME_FRACTION = 0.76f;
  constexpr int FRAME_INSET = 6;
  const int frameW = static_cast<int>(static_cast<float>(pageWidth) * FRAME_FRACTION);
  const int frameH = static_cast<int>(static_cast<float>(pageHeight) * FRAME_FRACTION);
  const int frameX = (pageWidth - frameW) / 2;
  const int frameY = (pageHeight - frameH) / 2;

  const int innerX = frameX + FRAME_INSET;
  const int innerY = frameY + FRAME_INSET;
  const int innerW = frameW - 2 * FRAME_INSET;
  const int innerH = frameH - 2 * FRAME_INSET;
  const auto placement =
      calculateBitmapPlacementInBounds(bitmap.getWidth(), bitmap.getHeight(), renderer, innerX, innerY, innerW, innerH);
  // Draw against the INSET bounds, not the full panel: drawBitmap fits the
  // (cropped) bitmap into maxWidth/maxHeight, so passing the panel size lets
  // a large image scale past the border. (CodeRabbit finding.)
  renderer.drawBitmap(bitmap, placement.x, placement.y, innerW, innerH, placement.cropX, placement.cropY);
  renderer.drawRect(frameX, frameY, frameW, frameH);
  // Caption BEFORE any inversion: invertScreen flips the whole framebuffer, so
  // drawing the caption after it would hide black ink on the flipped panel.
  drawShutdownCaption(renderer, frameY + frameH + 24);
  // Progress sits between the frame and the caption, before any inversion so
  // it lands in the same B/W layer as the caption.
  drawReadingProgressLine(renderer, progressPercent, timeLeftSeconds, pagesLeft, frameY + frameH + 8);

  const bool hasGreyscale = bitmap.hasGreyscale() &&
                            SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;
  if (SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE) {
    // Same filter semantics as the sleep screen; flips frame, image, caption.
    renderer.invertScreen();
  }

  // The shutdown screen is a framed scene: border and caption live in the base
  // framebuffer but outside the image, so the absolute-plane pass (which
  // repaints the whole panel) would erase them. Force the OEM fold pipeline.
  displayImageWithGrayscale(renderer, bitmap, placement.x, placement.y, innerW, innerH, placement.cropX,
                            placement.cropY, hasGreyscale, /*preserveBackground=*/false,
                            /*allowAbsolutePlanes=*/false);
  return true;
}

}  // namespace

void SleepActivity::onEnter() {
  Activity::onEnter();
  sleepPreCleanPending_ = false;

  const bool renderQuickResume =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);

  if (renderQuickResume) {
    // Quick Resume keeps the current frame as-is, so the driver's inversion
    // state stays too: a night-mode page sleeps in night polarity, and the
    // moon icon inverts with it at transfer like any other draw.
    return renderLastScreenSleepScreen();
  }

  const bool frameWasInverted = display.isInverted();

  // The remaining sleep screens draw fresh content in normal polarity. This
  // activity draws directly from onEnter (outside ActivityManager's
  // per-render polarity resolution), so clear any inversion left over from a
  // night-mode reader render.
  display.setInverted(false);

  const uint8_t sleepScreen = SETTINGS.sleepScreen;
  if (sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::TRANSPARENT_CUSTOM ||
      sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
    // Transparent mode retains the current framebuffer. Materialize any
    // output-level inversion first so the retained content keeps its visible
    // polarity after the display driver returns to normal.
    if (frameWasInverted) renderer.invertScreen();
    if (APP_STATE.lastSleepFromReader) {
      ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
    }
    drawSleepPopupPreservingFrame(renderer);
    if (APP_STATE.lastSleepFromReader) {
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
    }
    // Under the popup, before the sleep screen replaces it: the measurement
    // lightens dark areas of whatever is shown. Only on USB power: it adds
    // about 9 s to every sleep.
    if (gpio.isUsbConnected()) display.refreshVcom();
    releaseSdFontCachesForDecode(renderer);
    if (sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT) {
      return renderCoverSleepScreen();
    }
    return renderTransparentCustomSleepScreen();
  }

  // Show popup with reader orientation only when going to sleep from reader
  if (APP_STATE.lastSleepFromReader) {
    ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
    renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  } else {
    GUI.drawPopup(renderer, tr(STR_ENTERING_SLEEP));
  }
  // Under the popup, before the sleep screen replaces it (see above). Quick
  // Resume keeps its frame, so it never measures.
  if (gpio.isUsbConnected()) display.refreshVcom();

  // Every mode below replaces the whole screen. One clean straight to the new
  // image leaves the old screen visible, so clean to white first (BLANK is that
  // clean). On panels whose grayscale pipeline repaints the whole panel
  // (absolute/direct base pass, or the OEM fold's whole-panel B/W activation
  // when a progress line forces the overlay pipeline) the IMAGE screens defer
  // the clean instead of skipping it: only they can reach a gray base pass,
  // which is the ghosting protection, and the deferred clean is re-issued by
  // every path that ends up flushing plain B/W content instead (monochrome or
  // filtered art, missing-image fallbacks to the logo screen).
  // Non-image screens (DARK/LIGHT and the logo itself) and Metalio's gray
  // paint (which shows the prior screen through, see cleanBeforeAbsoluteGray)
  // always clean right here.
  const bool grayPipelineRepaintsPanel =
      !BoardConfig::isMetalioEInk4() && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const bool imageSleepScreen = sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM ||
                                sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER ||
                                sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM;
  if (SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::BLANK) {
    if (grayPipelineRepaintsPanel && imageSleepScreen) {
      sleepPreCleanPending_ = true;
    } else {
      renderer.clearScreen();
      renderer.displayBuffer(kSleepClean);
    }
  }

  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::BLANK):
      return renderBlankSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM):
      return renderCustomSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER):
      return renderCoverSleepScreen();
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      if (APP_STATE.lastSleepFromReader) {
        return renderCoverSleepScreen();
      } else {
        return renderCustomSleepScreen();
      }
    default:
      return renderDefaultSleepScreen();
  }
}

bool SleepActivity::renderCustomSleepBmp(const std::string& path) const {
  HalFile file;
  if (!Storage.openFileForRead("SLP", path, file)) return false;
  Bitmap source(file);
  if (source.parseHeaders() != BmpReaderError::Ok) return false;
  LOG_DBG("SLP", "Loading: %s", path.c_str());

  const bool thresholds = useOriginalCoverThresholds(renderer);
  bool screenReady;
  {
    // The image is in panel pixels; under UI scale the screen size would be in logical units.
    [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
    screenReady = source.getWidth() == renderer.getScreenWidth() && source.getHeight() == renderer.getScreenHeight() &&
                  source.hasNativePalette();
  }
  if (screenReady) {
    renderBitmapSleepScreen(source);
    return true;
  }

  // Like book covers: scale once into a cached screen-sized BMP (dithered for 2-bit, plain gray for 8-bit).
  const bool crop = SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP;
  // Without a cover filter, gray-UI panels draw the sleep image in 16 levels from 8-bit gray data, so
  // the cache is 8-bit and never needs a 2-bit pass. B/W images keep the B/W path.
  const bool gray8 = CROSSPOINT_GRAY_UI && !source.is1Bit() &&
                     SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;
  // Same-sized BMPs share a byte count, so the key includes mtime; |n avoids reusing old dithered caches;
  // |g marks the 8-bit gray cache.
  const std::string key = path + '|' + std::to_string(file.size()) + '|' + std::to_string(file.modificationTime()) +
                          '|' + std::to_string(renderer.getScreenWidth()) + 'x' +
                          std::to_string(renderer.getScreenHeight()) + (crop ? "|c" : "|f") +
                          (thresholds ? std::string("|t") + panelGrayLevelsTag() : "") +
                          (source.hasNativePalette() ? "|n" : "") + (gray8 ? "|g" : "");
  const std::string cachePath = "/.crosspoint/sleep_" + std::to_string(std::hash<std::string>{}(key)) + ".bmp";
  if (!Storage.exists(cachePath.c_str())) {
    const std::string tmpPath = cachePath + ".tmp";
    HalFile out;
    bool ok = Storage.openFileForWrite("SLP", tmpPath, out) &&
              (gray8 ? BmpToBmpConverter::bmpFileToGray8BmpStream(file, out, crop)
                     : BmpToBmpConverter::bmpFileToBmpStream(file, out, crop, thresholds));
    if (out.isOpen()) ok = out.close() && ok;
    ok = ok && Storage.rename(tmpPath.c_str(), cachePath.c_str());
    if (!ok) Storage.remove(tmpPath.c_str());
  }
  HalFile cached;
  if (Storage.openFileForRead("SLP", cachePath, cached)) {
    // Dither at draw time if an 8-bit cache falls back to the four-tone path.
    Bitmap bitmap(cached, gray8, gray8 && thresholds);
    const BmpReaderError err = bitmap.parseHeaders();
    if (err == BmpReaderError::Ok) {
      renderBitmapSleepScreen(bitmap);
      return true;
    }
    cached.close();
    // No memory for the ditherer does not make the cache bad.
    if (err != BmpReaderError::OomDitherer) Storage.remove(cachePath.c_str());
  }
  LOG_ERR("SLP", "Sleep image conversion failed; drawing %s directly", path.c_str());

  Bitmap bitmap(file, true, thresholds);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
  renderBitmapSleepScreen(bitmap);
  return true;
}

void SleepActivity::renderCustomSleepScreen() const {
  // /sleep.bmp on the SD root takes priority over both custom sleep directories.
  if (renderCustomSleepBmp("/sleep.bmp")) return;

  std::string selectedPath;
  selectRandomSleepFile("/.sleep", "/sleep", SleepRecentKind::Standard, selectedPath);
  if (!selectedPath.empty()) {
    delay(100);
#if defined(BOARD_HAS_PSRAM)
    // PNG custom art decodes through the engine (Amendment B.2); BMP art
    // keeps the existing screen-ready / re-encode path.
    if (FsHelpers::hasPngExtension(selectedPath)) {
      if (renderEngineSleepPng(selectedPath)) return;
    } else if (renderCustomSleepBmp(selectedPath)) {
      return;
    }
#else
    if (renderCustomSleepBmp(selectedPath)) return;
#endif
  }

  renderDefaultSleepScreen();
}

#ifdef BOARD_HAS_PSRAM
// Engine-painted PNG custom sleep art (design Amendment B.2): the placement
// and the gray-plane pipeline mirror renderBitmapSleepScreen's, but the
// image comes from the PNG framebuffer decode (build-time quality bake)
// instead of a Bitmap re-encode — the sleep_<hash>.bmp intermediate never
// exists for PNG sources.
bool SleepActivity::renderEngineSleepPng(const std::string& path) const {
  ImageDimensions dimensions;
  if (!PngToFramebufferConverter::getDimensionsStatic(path, dimensions)) return false;

  const auto placement = calculateBitmapPlacement(dimensions.width, dimensions.height, renderer);
  RenderConfig config;
  config.x = placement.x;
  config.y = placement.y;
  config.maxWidth = renderer.getScreenWidth();
  config.maxHeight = renderer.getScreenHeight();
  config.useDithering = true;  // the build-time sink bakes the 4-level tones
  config.sourceCropX = placement.cropX;
  config.sourceCropY = placement.cropY;
  config.useExactDimensions = placement.cropX > 0.0f || placement.cropY > 0.0f;

  PngToFramebufferConverter converter;
  LOG_DBG("SLP", "Rendering engine sleep PNG: %s (%dx%d)", path.c_str(), dimensions.width, dimensions.height);

  // Same filter semantics as renderBitmapSleepScreen: the inverted filter
  // flips the painted frame and never reaches a gray base pass, and only
  // NO_FILTER keeps the gray pipeline — the monochrome (BLACK_AND_WHITE)
  // filter renders plain B/W, not 4-level art.
  const bool inverted =
      SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE;
  const bool noFilter = SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;
  const bool absolute = renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const bool grayPipeline = noFilter && absolute;
  // Same pre-clean policy as renderBitmapSleepScreen: a gray base pass (or
  // the OEM fold's real B/W activation) replaces the deferred clean; a
  // monochrome/filtered render issues it before painting.
  if (sleepPreCleanPending_ && !grayPipeline) issueDeferredPreClean();

  renderer.clearScreen();
  if (!converter.decodeToFramebuffer(path, renderer, config)) {
    LOG_ERR("SLP", "Engine sleep PNG decode failed: %s", path.c_str());
    // Leave the pre-clean pending: the caller's fallback (ultimately
    // renderDefaultSleepScreen) issues it before painting its own frame.
    renderer.displayBuffer(kSleepClean);
    return false;
  }
  if (inverted) renderer.invertScreen();

  if (!grayPipeline) {
    renderer.displayBuffer(kSleepClean);
    return true;
  }

  const BwFrameKeeper bwFrame(renderer, !absolute);
  if (!bwFrame.ready()) {
    // Same degradation as displayImageWithGrayscale: plain B/W content.
    renderer.displayBuffer(kSleepClean);
    return true;
  }
  // The base pass repaints the whole panel from the drawn frame — it
  // replaces the clean onEnter deferred for this path.
  sleepPreCleanPending_ = false;
  if (absolute) {
    if (!renderer.displayGrayscaleBase(sleepGrayscaleMode(renderer), sleepBaseRefreshMode())) return true;
  } else {
    // OEM fold pipeline: the HALF base is the ghosting protection.
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  }

  bool planesReady = true;
  for (const auto mode : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
    renderer.clearScreen(absolute ? 0xFF : 0x00);
    renderer.setRenderMode(mode);
    if (!converter.decodeToFramebuffer(path, renderer, config)) {
      // Same degradation as displayImageWithGrayscale: keep the current
      // display (the base pass already showed the frame) instead of
      // activating grayscale with a stale plane.
      planesReady = false;
      break;
    }
    if (mode == GfxRenderer::GRAYSCALE_LSB) {
      renderer.copyGrayscaleLsbBuffers();
    } else {
      renderer.copyGrayscaleMsbBuffers();
    }
  }
  if (planesReady) {
    renderer.displayGrayBuffer();
  } else {
    LOG_ERR("SLP", "Incomplete grayscale image; keeping the current display");
  }
  renderer.setRenderMode(GfxRenderer::BW);
  return true;
}
#endif  // BOARD_HAS_PSRAM

void SleepActivity::issueDeferredPreClean() const {
  if (!sleepPreCleanPending_) return;
  sleepPreCleanPending_ = false;
  renderer.clearScreen();
  renderer.displayBuffer(kSleepClean);
}

// Sleep screens paint with kSleepClean (after onEnter's pre-clean, immediate or deferred): HALF, not
// the multi-flash GC waveform (0xF7) that FULL_REFRESH selects (#2471's blinking
// complaint), except on Metalio.
void SleepActivity::renderDefaultSleepScreen() const {
  // Terminal fallback of every image screen: it flushes plain B/W content, so
  // any pre-clean onEnter deferred to the image path is issued here, before
  // this frame reaches the panel.
  issueDeferredPreClean();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  // The logo must be XOR-inverted before the transparent blit, or its black
  // backdrop paints as ink (see drawLogo120Inverted). Keeps the natural
  // polarity of the framebuffer, relevant when setInverted() / dark sleep
  // clear paths are involved.
  drawLogo120Inverted(renderer, (pageWidth - 120) / 2, (pageHeight - 120) / 2);
  renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2 + 70, tr(STR_XERIF), true, EpdFontFamily::BOLD);
  renderer.drawCenteredText(SMALL_FONT_ID, pageHeight / 2 + 95, tr(STR_SLEEPING));

  // Make sleep screen dark unless light is selected in settings
  if (SETTINGS.sleepScreen != CrossPointSettings::SLEEP_SCREEN_MODE::LIGHT) {
    renderer.invertScreen();
  }

  renderer.displayBuffer(kSleepClean);
}

void SleepActivity::renderBitmapSleepScreen(const Bitmap& bitmap, const bool preserveBackground,
                                            const int progressPercent, const uint32_t timeLeftSeconds,
                                            const int pagesLeft) const {
  [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto placement = calculateBitmapPlacement(bitmap.getWidth(), bitmap.getHeight(), renderer);
  const int x = placement.x;
  const int y = placement.y;
  const float cropX = placement.cropX;
  const float cropY = placement.cropY;

  LOG_DBG("SLP", "bitmap %d x %d, screen %d x %d", bitmap.getWidth(), bitmap.getHeight(), pageWidth, pageHeight);
  LOG_DBG("SLP", "drawing to %d x %d", x, y);

  const bool hasGreyscale = (bitmap.hasGreyscale() || (preserveBackground && overlayGrayCover)) &&
                            (preserveBackground || SETTINGS.sleepScreenCoverFilter ==
                                                       CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER);

  // onEnter defers its white pre-clean on grayscale-capable panels expecting
  // a gray base pass. When THIS render cannot reach one (monochrome or
  // filtered art), issue the deferred clean here, before the frame is drawn,
  // so the previous screen cannot ghost through the HALF waveform. Gray art
  // keeps the clean deferred on grayscale-capable panels whether the absolute
  // base runs or a progress line forces the OEM fold pipeline: that fold's
  // HALF base is a real B/W activation that repaints the whole panel with the
  // drawn cover before the gray planes, which IS the ghosting protection.
  // Overlay and shutdown renders never have a pending clean: transparent
  // modes and renderShutdownScreen do not run onEnter's deferral.
  if (sleepPreCleanPending_ &&
      !(hasGreyscale && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported())) {
    issueDeferredPreClean();
  }

  if (!preserveBackground) renderer.clearScreen();

#if CROSSPOINT_GRAY_UI
  // A plain, unfiltered cover that has real gray data goes up in the panel's
  // 16 levels. Otherwise it is drawn in the four tones below.
  if (!preserveBackground && overlayCover != &bitmap &&
      SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER) {
    if (renderer.displayGray16Bitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY)) {
      drewGray16Image = true;
      return;
    }
    if (bitmap.rewindToData() != BmpReaderError::Ok) {
      renderer.displayBuffer(kSleepClean);
      return;
    }
  }
#endif

  if (!renderer.drawBitmap(bitmap, x, y, pageWidth, pageHeight, cropX, cropY, preserveBackground)) {
    // Leave the pre-clean pending: the caller's next fallback (ultimately
    // renderDefaultSleepScreen) issues it before painting its own frame.
    renderer.displayBuffer(kSleepClean);
    return;
  }

  // Draw BEFORE the inversion filter and before the transparent-overlay
  // branch and the grayscale passes. After the inversion the text would stay
  // black ink over the already-flipped cover and become unreadable; the gray
  // passes only repaint gray planes over the preserved B/W background, so the
  // text placed here survives.
  drawReadingProgressLine(renderer, progressPercent, timeLeftSeconds, pagesLeft);

  if (!preserveBackground &&
      SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::INVERTED_BLACK_AND_WHITE) {
    renderer.invertScreen();
  }

  // Cover + Transparent: the B/W cover is the overlay's background; the overlay renderers redraw its gray planes.
  if (overlayCover == &bitmap) {
    if (hasGreyscale && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported()) {
      overlayGrayCover = &bitmap;
    }
    // The cover call already drew the progress; forward it so the plain-cover
    // fallback (no valid overlay) redraws it after its own clearScreen.
    renderTransparentCustomSleepScreen(progressPercent, timeLeftSeconds, pagesLeft);
    overlayGrayCover = nullptr;
    return;
  }

  // A full-screen absolute pass redraws the progress text into both planes
  // (displayImageWithGrayscale), so the cover no longer needs the overlay HALF
  // base when a progress line is shown. Background-preserving overlays keep
  // their scene content in the base framebuffer and stay on the overlay path
  // while text is present (same choice renderShutdownImageFramed makes for
  // its frame + caption).
  displayImageWithGrayscale(renderer, bitmap, x, y, pageWidth, pageHeight, cropX, cropY, hasGreyscale,
                            preserveBackground,
                            /*allowAbsolutePlanes=*/preserveBackground ? progressPercent < 0 : true, overlayGrayCover,
                            &sleepPreCleanPending_, progressPercent, timeLeftSeconds, pagesLeft);
}

bool SleepActivity::renderSleepOverlayFile(HalFile& file, const char* pathForLog, const int progressPercent,
                                           const uint32_t timeLeftSeconds, const int pagesLeft) const {
  const auto alphaResult =
      tryRenderTransparentOverlayBmp(file, renderer, pathForLog, overlayGrayCover, progressPercent);
  if (alphaResult == AlphaOverlayResult::Rendered) return true;
  if (alphaResult == AlphaOverlayResult::Error) return false;

  Bitmap bitmap(file);
  const auto parseResult = bitmap.parseHeaders();
  if (parseResult != BmpReaderError::Ok) {
    LOG_ERR("SLP", "Invalid sleep overlay BMP %s: %s", pathForLog, Bitmap::errorToString(parseResult));
    return false;
  }

  LOG_DBG("SLP", "Rendering regular BMP sleep overlay: %s (%dx%d)", pathForLog, bitmap.getWidth(), bitmap.getHeight());
  // drawBitmap leaves white pixels untouched; skipping the initial clear makes
  // them transparent while retaining the existing grayscale pipeline. The
  // forwarded percent keeps this flush off the absolute planes so it does not
  // erase the progress text the cover pass already drew.
  renderBitmapSleepScreen(bitmap, true, progressPercent, timeLeftSeconds, pagesLeft);
  return true;
}

bool SleepActivity::renderTransparentOverlayPng(const std::string& path, const int progressPercent,
                                                const uint32_t timeLeftSeconds, const int pagesLeft) const {
  [[maybe_unused]] const GfxRenderer::PhysicalScope physical(renderer);
  ImageDimensions dimensions;
  if (!PngToFramebufferConverter::getDimensionsStatic(path, dimensions)) return false;

  const auto placement = calculateBitmapPlacement(dimensions.width, dimensions.height, renderer);
  RenderConfig config;
  config.x = placement.x;
  config.y = placement.y;
  config.maxWidth = renderer.getScreenWidth();
  config.maxHeight = renderer.getScreenHeight();
  config.useDithering = false;
  config.sourceCropX = placement.cropX;
  config.sourceCropY = placement.cropY;
  config.useExactDimensions = placement.cropX > 0.0f || placement.cropY > 0.0f;
  config.preserveAlpha = true;

  PngToFramebufferConverter converter;
  LOG_DBG("SLP", "Rendering transparent PNG overlay: %s (%dx%d)", path.c_str(), dimensions.width, dimensions.height);

  if (!converter.decodeToFramebuffer(path, renderer, config)) return false;
  // Same scene-content rule as displayImageWithGrayscale: with progress text
  // in the base framebuffer, the absolute planes would erase it, so fall back
  // to the OEM fold pipeline.
  const bool absolute = progressPercent < 0 && renderer.grayscaleCapabilities(sleepGrayscaleMode(renderer)).supported();
  const BwFrameKeeper bwFrame(renderer, !absolute);
  if (!bwFrame.ready()) {
    renderer.displayBuffer(kSleepClean);
    return true;
  }
  if (absolute) {
    // The cover replaces the previous screen, so clean it like the BMP paths do.
    if (overlayCover) cleanBeforeAbsoluteGray(renderer);
    if (!renderer.displayGrayscaleBase(sleepGrayscaleMode(renderer), sleepBaseRefreshMode())) return false;
  } else {
    renderer.displayGrayscaleBase(HalDisplay::HALF_REFRESH);
  }

  // Absolute planes retain B/W background bits; each visible overlay pixel is rewritten in both passes.
  if (!beginOverlayGrayPlane(renderer, overlayGrayCover, GfxRenderer::GRAYSCALE_LSB, absolute) ||
      !converter.decodeToFramebuffer(path, renderer, config)) {
    renderer.setRenderMode(GfxRenderer::BW);
    return true;
  }
  renderer.copyGrayscaleLsbBuffers();

  if (!beginOverlayGrayPlane(renderer, overlayGrayCover, GfxRenderer::GRAYSCALE_MSB, absolute) ||
      !converter.decodeToFramebuffer(path, renderer, config)) {
    renderer.setRenderMode(GfxRenderer::BW);
    return true;
  }
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  return true;
}

bool SleepActivity::renderSleepOverlayPath(const std::string& path, const int progressPercent,
                                           const uint32_t timeLeftSeconds, const int pagesLeft) const {
  if (FsHelpers::hasPngExtension(path)) {
    return Storage.exists(path.c_str()) &&
           renderTransparentOverlayPng(path, progressPercent, timeLeftSeconds, pagesLeft);
  }

  HalFile file;
  return Storage.openFileForRead("SLP", path, file) &&
         renderSleepOverlayFile(file, path.c_str(), progressPercent, timeLeftSeconds, pagesLeft);
}

void SleepActivity::renderTransparentCustomSleepScreen(const int progressPercent, const uint32_t timeLeftSeconds,
                                                       const int pagesLeft) const {
  if (renderSleepOverlayPath(TRANSPARENT_SLEEP_ROOT_BMP, progressPercent, timeLeftSeconds, pagesLeft)) return;
  if (renderSleepOverlayPath(TRANSPARENT_SLEEP_ROOT_PNG, progressPercent, timeLeftSeconds, pagesLeft)) return;

  std::string selectedPath;
  selectRandomSleepFile(TRANSPARENT_SLEEP_DIR, TRANSPARENT_SLEEP_LEGACY_DIR, SleepRecentKind::Overlay, selectedPath);

  if (!selectedPath.empty() && renderSleepOverlayPath(selectedPath, progressPercent, timeLeftSeconds, pagesLeft))
    return;

  LOG_ERR("SLP", "No valid transparent sleep overlay found");
  if (overlayCover) {
    // Show the plain cover.
    const Bitmap& cover = *overlayCover;
    overlayCover = nullptr;
    if (cover.rewindToData() == BmpReaderError::Ok)
      return renderBitmapSleepScreen(cover, /*preserveBackground=*/false, progressPercent, timeLeftSeconds, pagesLeft);
  }
  renderDefaultSleepScreen();
}

void SleepActivity::renderCoverSleepScreen() const {
  void (SleepActivity::*renderNoCoverSleepScreen)() const = &SleepActivity::renderDefaultSleepScreen;
  bool withOverlay = false;
  switch (SETTINGS.sleepScreen) {
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM):
      renderNoCoverSleepScreen = &SleepActivity::renderCustomSleepScreen;
      break;
    case (CrossPointSettings::SLEEP_SCREEN_MODE::COVER_TRANSPARENT):
      withOverlay = true;
      break;
    default:
      break;
  }

  std::string coverBmpPath;
  if (APP_STATE.openEpubPath.empty() || !resolveCoverBmpPath(renderer, APP_STATE.openEpubPath, coverBmpPath)) {
    if (withOverlay) return renderTransparentCustomSleepScreen();
    return (this->*renderNoCoverSleepScreen)();
  }

  HalFile file;
  // Combined cover cache files open as a sub-file view of the 2-bit cover
  // section; legacy standalone BMPs open whole-file (openCoverBitmap probes).
  if (imagebake::openCoverBitmap("SLP", coverBmpPath.c_str(), 0, imagebake::CoverSection::Cover, file)) {
    Bitmap bitmap(file);
    if (bitmap.parseHeaders() == BmpReaderError::Ok) {
      LOG_DBG("SLP", "Rendering sleep cover: %s", coverBmpPath.c_str());
      if (withOverlay) overlayCover = &bitmap;
      int progressPercent = -1;
      uint32_t timeLeftSeconds = 0;
      int pagesLeft = -1;
      if (SETTINGS.sleepScreenCoverShowProgress && !APP_STATE.openEpubPath.empty()) {
        // Seeded by the reader at exit; the SD reload only serves state from
        // before the cache existed (no reader exit since the upgrade).
        progressPercent = APP_STATE.openBookProgressPercent;
        if (progressPercent < 0) progressPercent = loadBookProgress(APP_STATE.openEpubPath);
        timeLeftSeconds = APP_STATE.openBookTimeLeftSeconds;
        pagesLeft = APP_STATE.openBookPagesLeft;
        // Fallback for pre-upgrade state only: a cold time-left cache in a
        // state file that predates the cache triple reads the book's stats
        // record directly. A post-upgrade session that leaves the estimate
        // unknown (tracking off, no pace yet) stays unknown instead of
        // surfacing a stale record value.
        if (timeLeftSeconds == 0 && APP_STATE.openBookCacheLegacy) {
          timeLeftSeconds = loadTimeLeftFallback(APP_STATE.openEpubPath);
        }
      }
      renderBitmapSleepScreen(bitmap, /*preserveBackground=*/false, progressPercent, timeLeftSeconds, pagesLeft);
      overlayCover = nullptr;
      return;
    }
  }

  if (withOverlay) return renderTransparentCustomSleepScreen();
  return (this->*renderNoCoverSleepScreen)();
}

bool SleepActivity::resolveCoverBmpPath(const GfxRenderer& renderer, const std::string& bookPath,
                                        std::string& outPath) {
  const bool cropped = SETTINGS.sleepScreenCoverMode == CrossPointSettings::SLEEP_SCREEN_COVER_MODE::CROP;
  // SSD absolute images use the new thresholds; other panels retain legacy tuning.
  const bool originalThresholds =
      renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Absolute).supported() &&
      display.getController() == HalDisplay::Controller::SSD1677 &&
      SETTINGS.sleepScreenCoverFilter == CrossPointSettings::SLEEP_SCREEN_COVER_FILTER::NO_FILTER;

  // Check if the current book is XTC, TXT, or EPUB
  if (FsHelpers::hasXtcExtension(bookPath)) {
    // Handle XTC file
    Xtc lastXtc(bookPath, "/.crosspoint");
    if (!lastXtc.load()) {
      LOG_ERR("SLP", "Failed to load last XTC");
      return false;
    }

    if (!lastXtc.generateCoverBmp()) {
      LOG_ERR("SLP", "Failed to generate XTC cover bmp");
      return false;
    }

    outPath = lastXtc.getCoverBmpPath();
  } else if (FsHelpers::hasReflowableBookExtension(bookPath)) {
    // Handle EPUB, TXT, or Markdown file
    Epub lastEpub(bookPath, "/.crosspoint");
#ifdef BOARD_HAS_PSRAM
    // Warm combined cover cache: the cache path comes from the book's own
    // identity key (no archive parse). Both the sleep-entry staging call and
    // the cover render resolve here, so a warm sleep parses the epub zero
    // times. A miss keeps the original parse + generation path below.
    if (FsHelpers::hasEpubExtension(bookPath)) {
      if (!lastEpub.verifyProtectionAccess()) {
        LOG_ERR("SLP", "Protected book unavailable: %s", lastEpub.getProtectionError().c_str());
        return false;
      }
      const int themeThumbHeight = GUI.homeCoverThumbHeight(renderer);
      const int identityHeight = UITheme::coverThumbPixels(
          themeThumbHeight > 0 ? themeThumbHeight : UITheme::getInstance().getMetrics().homeCoverHeight);
      const std::string cachedPath = lastEpub.getCoverCachePath(identityHeight, cropped);
      if (!cachedPath.empty() &&
          imagebake::coverBitmapIsValid(cachedPath.c_str(), identityHeight, imagebake::CoverSection::Cover)) {
        outPath = cachedPath;
        return true;
      }
    }
#else
    // Without the combined cache the legacy BMP is checked first by
    // generateCoverBmp() anyway; an existing file needs no metadata parse.
    {
      if (FsHelpers::hasEpubExtension(bookPath) && !lastEpub.verifyProtectionAccess()) {
        LOG_ERR("SLP", "Protected book unavailable: %s", lastEpub.getProtectionError().c_str());
        return false;
      }
      const std::string legacyPath = lastEpub.getCoverBmpPath(cropped, originalThresholds);
      if (Storage.exists(legacyPath.c_str())) {
        outPath = legacyPath;
        return true;
      }
    }
#endif
    // Skip loading css since we only need metadata here
    if (!lastEpub.load(true, true)) {
      LOG_ERR("SLP", "Failed to load last epub");
      return false;
    }

#ifdef BOARD_HAS_PSRAM
    // Combined cover cache (Amendment B.1): the sleep cover decodes the
    // book's cover art once and reads it back as the file's 2-bit section —
    // the cover BMP intermediates and the second thumb decode die here.
    // The identity keys on the theme thumb height (the same pair home
    // generates with); the thresholds variant is folded into the single
    // blue-noise bake (design decision 1). GIF-covered books and any decode
    // failure fall back to the legacy per-surface BMP below.
    {
      const int themeThumbHeight = GUI.homeCoverThumbHeight(renderer);
      const int identityHeight = UITheme::coverThumbPixels(
          themeThumbHeight > 0 ? themeThumbHeight : UITheme::getInstance().getMetrics().homeCoverHeight);
      if (lastEpub.generateCoverCache(identityHeight, cropped)) {
        outPath = lastEpub.getCoverCachePath(identityHeight, cropped);
        return !outPath.empty();
      }
      LOG_DBG("SLP", "Cover cache unavailable, falling back to legacy cover BMP");
    }
#endif

    if (!lastEpub.generateCoverBmp(cropped, originalThresholds)) {
      LOG_ERR("SLP", "Failed to generate cover bmp");
      return false;
    }

    outPath = lastEpub.getCoverBmpPath(cropped, originalThresholds);
  } else {
    return false;
  }

  return !outPath.empty();
}

void SleepActivity::renderShutdownScreen(GfxRenderer& renderer) {
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  // Manual power off renders outside ActivityManager's per-render polarity
  // resolution, so normalize output polarity first: under night mode the
  // blank/logo fallback would otherwise paint an unreadable inverted panel.
  // The timer-wake path boots cold and is already normal.
  display.setInverted(false);

  renderer.clearScreen();

  const auto sleepMode = static_cast<CrossPointSettings::SLEEP_SCREEN_MODE>(SETTINGS.sleepScreen);
  // COVER_CUSTOM mirrors the sleep screen: cover art when sleeping from the
  // reader, custom art when sleeping from home (persisted for the timer-wake
  // path; set fresh in enterPowerOff for the manual one).
  const bool useCover =
      sleepMode == CrossPointSettings::SLEEP_SCREEN_MODE::COVER ||
      (sleepMode == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM && APP_STATE.lastSleepFromReader);

  bool haveImage = false;
  int progressPercent = -1;
  uint32_t timeLeftSeconds = 0;
  int pagesLeft = -1;
  if (useCover) {
    if (SETTINGS.sleepScreenCoverShowProgress && !APP_STATE.openEpubPath.empty()) {
      // Seeded by the reader at exit (and persisted at sleep entry); the SD
      // reload only serves state from before the cache existed.
      progressPercent = APP_STATE.openBookProgressPercent;
      if (progressPercent < 0) progressPercent = loadBookProgress(APP_STATE.openEpubPath);
      timeLeftSeconds = APP_STATE.openBookTimeLeftSeconds;
      pagesLeft = APP_STATE.openBookPagesLeft;
      // Pre-upgrade fallback, same guard as the sleep path: only runs when
      // the cached estimate is cold in a pre-cache state file.
      if (timeLeftSeconds == 0 && APP_STATE.openBookCacheLegacy) {
        timeLeftSeconds = loadTimeLeftFallback(APP_STATE.openEpubPath);
      }
    }
    const std::string& coverPath = APP_STATE.autoPowerOffCoverBmpPath;
    HalFile file;
    // resolveCoverBmpPath may have staged the combined cover cache — its
    // cover section opens as a sub-file view; legacy BMPs open whole-file.
    if (!coverPath.empty() &&
        imagebake::openCoverBitmap("SLP", coverPath.c_str(), 0, imagebake::CoverSection::Cover, file)) {
      haveImage = renderShutdownImageFramed(renderer, file, /*dithering=*/false, coverPath.c_str(), progressPercent,
                                            timeLeftSeconds, pagesLeft);
    }
  }

  // CUSTOM art also backs COVER_CUSTOM when its cover is missing or unusable.
  if (!haveImage && (sleepMode == CrossPointSettings::SLEEP_SCREEN_MODE::CUSTOM ||
                     sleepMode == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM)) {
    std::string customPath;
    if (selectShutdownCustomImage(customPath)) {
      HalFile file;
      if (Storage.openFileForRead("SLP", customPath, file)) {
        haveImage = renderShutdownImageFramed(renderer, file, /*dithering=*/true, customPath.c_str());
      }
    }
  }

  if (!haveImage) {
    if (sleepMode != CrossPointSettings::SLEEP_SCREEN_MODE::BLANK) {
      // Same inverted-logo treatment as renderDefaultSleepScreen.
      drawLogo120Inverted(renderer, (pageWidth - 120) / 2, (pageHeight - 120) / 2);
    }
    // BLANK stays faithful to the setting: blank panel, caption only.
    drawShutdownCaption(
        renderer, sleepMode == CrossPointSettings::SLEEP_SCREEN_MODE::BLANK ? pageHeight / 2 : pageHeight / 2 + 95);
    // Cover mode that lost its image still shows progress below the caption.
    drawReadingProgressLine(renderer, progressPercent, timeLeftSeconds, pagesLeft);
    renderer.displayBuffer(HalDisplay::HALF_REFRESH);
  }

  APP_STATE.autoPowerOffCoverBmpPath.clear();
}

void SleepActivity::renderLastScreenSleepScreen() const {
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  // Clear the rounded bottom corner too: how far its arc cuts in at the icon's bottom row.
  const int radius = BoardConfig::ACTIVE.bottomCornerRadius != 0 ? BoardConfig::ACTIVE.bottomCornerRadius
                                                                 : BoardConfig::ACTIVE.cornerRadius;
  const int d = std::max(0, radius - bottom);
  const int intrusion =
      radius > 0 ? static_cast<int>(std::ceil(radius - std::sqrt(static_cast<float>(radius * radius - d * d)))) : 0;
  renderer.drawImage(MoonIcon, std::max(left, intrusion), renderer.getScreenHeight() - bottom - MOONICON_HEIGHT,
                     MOONICON_WIDTH, MOONICON_HEIGHT);
  // Only the moon differs from the displayed frame, so a differential FAST
  // update adds it without the flashing clean pass (which sweeps the panel
  // through the inverse — a full white flash on a night-mode page).
  if (gpio.deviceIsX3()) {
    renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
  } else {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
}

void SleepActivity::renderBlankSleepScreen() const {
  renderer.clearScreen();
  renderer.displayBuffer(kSleepClean);
}
