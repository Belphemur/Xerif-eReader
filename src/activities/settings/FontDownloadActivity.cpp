#include "FontDownloadActivity.h"

// On a native-TTF device class this catalog is not used at all
// (TtfFontDownloadActivity takes the Settings row), and the header compiles to
// nothing — so the translation unit does too.
#if !defined(CROSSPOINT_TTF_READER)

#include <ArduinoJson.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <esp_rom_crc.h>
#include <strings.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "CrossPointSettings.h"
#include "FontManifestReader.h"
#include "MappedInputManager.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"

namespace fui = freeink::ui;

// Manifest-fetch cap: the manifest JSON is bounded (tens of KB of font
// metadata) so a 64 KB cap is generous while protecting against hostile
// responses. At file scope so the claim floors and fetchAndParseManifest
// share it.
constexpr size_t kMaxManifestBytes = 65536;
// The memory-claim floors (docs/design/2026-11-03-memory-claims.md §3):
// free-heap is fungible, so the free floor is the tlsheap floor PLUS the
// manifest buffer's own DRAM demand — poolMalloc draws DRAM on this no-PSRAM
// class, and the gate cannot declare Proceed with budget the 64 KB buffer will
// then consume. The largest-block floor composes by MAX instead: the manifest
// buffer is one contiguous 64 KB allocation but it never has to share a block
// with the TLS transfer buffer (that check runs post-allocation, once the
// manifest is already resident), so demanding one 85 KB block would reject
// heaps that a 64 KB block plus a separate TLS-sized block serve fine. On
// PSRAM boards the buffer lands in PSRAM and both floors stay the plain
// tlsheap floors. The POST-allocation HttpDownloader::heapAvailableForTransfer()
// check stays unchanged and remains the final arbiter against what is really
// left.
#if defined(BOARD_HAS_PSRAM)
constexpr uint32_t kManifestDramBudgetBytes = 0;
#else
constexpr uint32_t kManifestDramBudgetBytes = static_cast<uint32_t>(kMaxManifestBytes);
#endif
constexpr uint32_t kClaimFreeFloor = tlsheap::kMinFreeHeap + kManifestDramBudgetBytes;
constexpr uint32_t kClaimMaxBlockFloor =
    kManifestDramBudgetBytes > tlsheap::kMinLargestBlock ? kManifestDramBudgetBytes : tlsheap::kMinLargestBlock;

FontDownloadActivity::FontDownloadActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("FontDownload", renderer, mappedInput),
      fontInstaller_(sdFontSystem.registry()),
      claim_(renderer, "FONT") {}

void FontDownloadActivity::activateIndex(const int index) {
  switch (state_) {
    case GROUP_LIST:
      app.clearTapFlash();
      enterGroup(index);
      requestUpdate();
      return;
    case FAMILY_LIST:
      nav.selected = index;
      // Activation starts a download or opens the delete prompt; a lingering
      // flash would gray an unrelated row.
      app.clearTapFlash();
      activateSelected();  // ends with requestUpdateAndWait itself
      return;
    case WIFI_SELECTION:
    case LOADING_MANIFEST:
    case DOWNLOADING:
    case COMPLETE:
    case ERROR:
      return;
  }
}

fui::ListNav& FontDownloadActivity::activeNav() { return state_ == GROUP_LIST ? groupNav_ : nav; }

void FontDownloadActivity::onBackButton() {
  if (state_ != FAMILY_LIST || !hasGroupScreen()) {
    finish();
    return;
  }

  closeRouting();
  {
    RenderLock lock(*this);
    state_ = GROUP_LIST;
    rowsDirty_ = true;
  }
  requestUpdate();
}

// --- Lifecycle ---

void FontDownloadActivity::onEnter() {
  UiListActivity::onEnter();
  WiFi.mode(WIFI_STA);
  startActivityForResult(std::make_unique<WifiSelectionActivity>(renderer, mappedInput),
                         [this](const ActivityResult& result) { onWifiSelectionComplete(!result.isCancelled); });
}

void FontDownloadActivity::onExit() {
  Activity::onExit();

  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestart();
  }
}

void FontDownloadActivity::onWifiSelectionComplete(const bool success) {
  if (!success) {
    finish();
    return;
  }

  // The claim begins at LOADING_MANIFEST entry (§3.2): it records the radio's
  // state and the pre-claim heap, and performs NO blocking call. The fetch
  // and every suspension step run on activity passes that return to the loop
  // (manifestPass(), via handleCustomInput), never inside this callback.
  // The manifest-level RETRY on the error screen re-enters through here with
  // success=true, which restarts the claim (begin() resets its counters).
  claim_.begin(kClaimFreeFloor, kClaimMaxBlockFloor);

  {
    RenderLock lock(*this);
    state_ = LOADING_MANIFEST;
    manifestStage_ = ManifestStage::Claim;
  }
  requestUpdateAndWait();
}

// One plan-act pass of the claim recheck loop, in the same pump cadence as the
// transfer-progress callbacks (TtfFontDownloadActivity's manifestPass is the
// sibling). Back is polled on every pass and cancels the claim (levers stay as
// pulled; the restore is deferred per §3.3).
void FontDownloadActivity::manifestPass() {
  if (manifestStage_ == ManifestStage::Claim) {
    const memclaim::Phase phase = claim_.pumpOnePass();
    if (phase.verdict == memclaim::Verdict::Fallback) {
      // Existing ERROR screen, STR_MEMORY_ERROR (unchanged UX; the pump has
      // logged the [MEM] claim evidence line).
      // Single RenderLock scope: renderingMutex is a non-recursive FreeRTOS
      // mutex (ActivityManager.cpp:51), so a nested take self-deadlocks the
      // main loop on exactly this out-of-memory path.
      {
        RenderLock lock(*this);
        state_ = ERROR;
        errorMessage_ = tr(STR_MEMORY_ERROR);
        // Nothing was downloaded, so the error screen offers no retry.
        downloadingFamilyIndex_ = -1;
      }
      // The pass leaves LOADING_MANIFEST: the loop returns after
      // handleCustomInput(), so without this the panel keeps the loading frame
      // until an unrelated input or the clock tick repaints.
      requestUpdate();
      return;
    }
    if (phase.verdict == memclaim::Verdict::Proceed) {
      manifestStage_ = ManifestStage::Fetch;
    }
    // Defrag: the next activity pass pulls the next lever (or re-issues the
    // radio stop). No repaint: the frame painted at state entry stays up —
    // the common path (radio already down, caches already released) costs two
    // measurements and no paint (§6 "announced vs silent").
    return;
  }

  // Fetch stage: the claim's levers are already applied; the POST-allocation
  // heapAvailableForTransfer() check inside fetchAndParseManifest() remains
  // the final arbiter (§3).
  if (!fetchAndParseManifest()) {
    // Drop whatever was parsed before the failure: it would otherwise sit in
    // the heap behind the error screen, and leave the retry path pointing at a
    // half-built family table.
    clearManifest();
    {
      RenderLock lock(*this);
      state_ = ERROR;
      // Nothing was downloaded, so the error screen offers no retry.
      downloadingFamilyIndex_ = -1;
    }
    requestUpdate();
    return;
  }
  if (!hasGroupScreen()) buildFilteredIndices(0);
  {
    RenderLock lock(*this);
    rowsDirty_ = true;  // families_ just loaded
    if (hasGroupScreen()) {
      groupNav_.reset();
      state_ = GROUP_LIST;
    } else {
      nav.reset();
      state_ = FAMILY_LIST;
    }
  }
  // Leaving LOADING_MANIFEST always needs the new frame (see the claim stage).
  requestUpdate();
}

// --- Manifest fetching ---

void FontDownloadActivity::clearManifest() {
  // Swap rather than clear: clear() keeps the capacity, and this runs to hand
  // the heap back while the error screen is up. Reverse allocation order.
  std::vector<fui::ListItem>().swap(rowItems_);
  std::vector<std::string>().swap(rowLabels_);
  std::vector<int>().swap(filteredIndices_);
  std::vector<ManifestFamily>().swap(families_);
  std::vector<StrRef>().swap(scriptGroupLabels_);
  files_.reset();
  fileEntryCount_ = 0;
  stringArena_.reset();
  arenaUsed_ = 0;
  arenaCapacity_ = 0;
}

bool FontDownloadActivity::internString(const char* text, StrRef& outRef) {
  if (text == nullptr || *text == '\0') {
    outRef = 0;
    return true;
  }
  const size_t length = std::strlen(text) + 1;
  if (arenaUsed_ + length > arenaCapacity_) {
    LOG_ERR("FONT", "Manifest string arena overflow at %u/%u bytes", arenaUsed_, arenaCapacity_);
    return false;
  }
  outRef = arenaUsed_;
  std::memcpy(stringArena_.get() + arenaUsed_, text, length);
  arenaUsed_ = static_cast<uint32_t>(arenaUsed_ + length);
  return true;
}

bool FontDownloadActivity::fetchAndParseManifest() {
  // Fetch the manifest into a PSRAM buffer (or DRAM on C3) and parse from
  // memory, avoiding the download-to-SD-then-read-back round-trip that
  // wastes I/O and risks leaving temp files on failure. kMaxManifestBytes is
  // generous for tens of KB of metadata while bounding hostile responses.

  // The unconditional pre-allocation release + registry rescan, exactly as
  // today (§3): never a lever-conditional step, so a Proceed can never skip
  // this cleanup. The synchronous no-op release still counts as pulled for
  // the claim's stepsTried (§3.2), in the same pass.
  memclaim::releaseFontCaches(renderer);
  claim_.noteFontCachesPulled();
  // Rescan installed families before any TLS or JSON buffers exist. The rescan
  // frees and reallocates every registry entry, which fragments the heap if it
  // runs while the manifest DOM and the catalog arena are live.
  clearManifest();
  sdFontSystem.refreshRegistry();

  // No downgradeRedirectsToHttp here, unlike the font transfers below: this
  // response carries the crc32 values that are the only integrity anchor for
  // those plain-HTTP downloads.
  //
  // Accumulate into a growable PoolBytes buffer so the fetch does not depend
  // on guessing the exact manifest size — poolMalloc draws from PSRAM on
  // PSRAM boards (free) and DRAM on C3 (still within the 40 KB TLS floor).
  auto manifestBuf = poolMakeBytes(kMaxManifestBytes);
  if (!manifestBuf) {
    LOG_ERR("FONT", "OOM: %zu byte manifest buffer", kMaxManifestBytes);
    errorMessage_ = tr(STR_MEMORY_ERROR);
    return false;
  }

  // Heap check after the manifest buffer is allocated: on C3 the 64 KB
  // buffer comes from DRAM, and the TLS transfer inside fetchUrl() still
  // needs its MIN_TLS_FREE_HEAP headroom on top. Checking here (after the
  // allocation) ensures both fit together, whereas checking before would
  // only validate the TLS side.
  if (!HttpDownloader::heapAvailableForTransfer()) {
    errorMessage_ = tr(STR_MEMORY_ERROR);
    return false;
  }

  size_t manifestLen = 0;
  const auto dataOk = HttpDownloader::fetchUrl(
      FONT_MANIFEST_URL,
      [&manifestBuf, &manifestLen](const uint8_t* data, size_t len) {
        if (manifestLen + len > kMaxManifestBytes) {
          LOG_ERR("FONT", "Manifest exceeds %zu bytes; aborting", kMaxManifestBytes);
          return false;
        }
        std::memcpy(manifestBuf.get() + manifestLen, data, len);
        manifestLen += len;
        return true;
      },
      /*username=*/"", /*password=*/"");
  if (!dataOk || manifestLen == 0) {
    LOG_ERR("FONT", "Failed to fetch manifest from %s", FONT_MANIFEST_URL);
    errorMessage_ = tr(STR_FETCH_FEED_FAILED);
    return false;
  }

  // HTTP client is now closed — TLS buffers freed. Parse the pool-backed
  // in-memory response with the streamed family reader; the fork keeps its
  // no-SD-temp fetch path.
  return parseManifest(manifestBuf.get(), manifestLen);
}

bool FontDownloadActivity::parseManifest(const uint8_t* manifestData, size_t manifestLen) {
  FontManifestReader reader(manifestData, manifestLen);
  JsonDocument doc;
  DeserializationError err;
  {
    JsonDocument filter;
    filter["version"] = true;
    filter["baseUrl"] = true;
    filter["scriptGroups"][0]["tag"] = true;
    filter["scriptGroups"][0]["label"] = true;
    if (filter.overflowed()) {
      LOG_ERR("FONT", "OOM building manifest header filter");
      errorMessage_ = tr(STR_MEMORY_ERROR);
      return false;
    }
    err = deserializeJson(doc, reader, DeserializationOption::Filter(filter));
  }
  // manifestBuf is a PoolBytes — freed automatically on scope exit
  if (err) {
    LOG_ERR("FONT", "Manifest parse error: %s", err.c_str());
    errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
    return false;
  }

  int version = doc["version"] | 0;
  if (version != FONTS_MANIFEST_VERSION) {
    LOG_ERR("FONT", "Unsupported manifest version: %d", version);
    errorMessage_ = "Unsupported manifest version";
    return false;
  }

  baseUrl_ = doc["baseUrl"] | "";
  downloadUrl_.reserve(baseUrl_.size() + 128);

  JsonArray groupsArr = doc["scriptGroups"].as<JsonArray>();
  err = reader.locateFamilies();
  if (err) {
    LOG_ERR("FONT", "Cannot locate manifest families: %s", err.c_str());
    errorMessage_ = err == DeserializationError::NoMemory ? tr(STR_MEMORY_ERROR) : tr(STR_INVALID_FONT_MANIFEST);
    return false;
  }
  JsonDocument filter;
  filter["name"] = true;
  filter["description"] = true;
  filter["scripts"] = true;
  filter["files"][0]["name"] = true;
  filter["files"][0]["size"] = true;
  filter["files"][0]["crc32"] = true;
  if (filter.overflowed()) {
    LOG_ERR("FONT", "OOM building manifest family filter");
    errorMessage_ = tr(STR_MEMORY_ERROR);
    return false;
  }
  size_t familyCount = 0;

  // Size the arena and the file table in one pass so neither reallocates while
  // the catalog is built: a mid-build growth would both fragment the heap and
  // invalidate arena pointers already handed out below.
  const size_t groupCount = std::min(groupsArr.size(), MAX_SCRIPT_GROUPS);
  size_t arenaBytes = 1;  // leading terminator makes offset 0 the empty string
  size_t manifestFileCount = 0;
  for (size_t groupIndex = 0; groupIndex < groupCount; groupIndex++) {
    arenaBytes += std::strlen(groupsArr[groupIndex]["label"] | "") + 1;
  }
  JsonDocument entry;
  const auto readFamily = [&] {
    err = reader.nextFamily(entry, filter);
    if (err) {
      LOG_ERR("FONT", "Manifest family parse error: %s", err.c_str());
      errorMessage_ = err == DeserializationError::NoMemory ? tr(STR_MEMORY_ERROR) : tr(STR_INVALID_FONT_MANIFEST);
    }
    return !err && !entry.isNull();
  };
  while (readFamily()) {
    JsonObject fObj = entry.as<JsonObject>();
    // List actions carry a signed 16-bit row index, including the two bulk actions.
    if (++familyCount > INT16_MAX - 1) {
      LOG_ERR("FONT", "Too many manifest families");
      errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
      return false;
    }
    arenaBytes += std::strlen(fObj["name"] | "") + 1;
    arenaBytes += std::strlen(fObj["description"] | "") + 1;
    for (JsonObject fileObj : fObj["files"].as<JsonArray>()) {
      arenaBytes += std::strlen(fileObj["name"] | "") + 1;
      manifestFileCount++;
    }
  }
  if (err) return false;
  stringArena_ = makeUniqueNoThrow<char[]>(arenaBytes);
  if (!stringArena_) {
    LOG_ERR("FONT", "OOM: %zu byte string arena", arenaBytes);
    errorMessage_ = tr(STR_MEMORY_ERROR);
    return false;
  }
  stringArena_[0] = '\0';
  arenaUsed_ = 1;
  arenaCapacity_ = static_cast<uint32_t>(arenaBytes);
  files_ = makeUniqueNoThrow<ManifestFile[]>(manifestFileCount);
  if (!files_) {
    LOG_ERR("FONT", "OOM: %zu manifest file entries", manifestFileCount);
    errorMessage_ = tr(STR_MEMORY_ERROR);
    return false;
  }

  // With exceptions disabled, vector::reserve aborts on OOM. Check each block
  // against the heap left by the preceding reservations.
  const auto reserveRows = [this](auto& rows, size_t count) {
    if (count <= rows.capacity()) return true;
    const size_t bytes = count * sizeof(rows[0]);
    if (HalMemory::getDefaultHeap().largestBlockBytes < bytes) {
      LOG_ERR("FONT", "OOM: %zu byte manifest table", bytes);
      errorMessage_ = tr(STR_MEMORY_ERROR);
      return false;
    }
    rows.reserve(count);
    return true;
  };
  if (!reserveRows(scriptGroupLabels_, groupCount)) return false;
  if (groupsArr.size() > MAX_SCRIPT_GROUPS) {
    LOG_ERR("FONT", "Manifest declares more than %zu script groups; extra groups ignored", MAX_SCRIPT_GROUPS);
  }
  for (size_t groupIndex = 0; groupIndex < groupCount; groupIndex++) {
    JsonObject groupObj = groupsArr[groupIndex].as<JsonObject>();
    const char* tag = groupObj["tag"] | "";
    const char* label = groupObj["label"] | "";
    if (*tag == '\0' || *label == '\0') {
      LOG_ERR("FONT", "Malformed script group at index %zu", groupIndex);
      errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
      return false;
    }
    StrRef labelRef = 0;
    if (!internString(label, labelRef)) {
      errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
      return false;
    }
    scriptGroupLabels_.push_back(labelRef);
  }

  if (!reserveRows(families_, familyCount) || !reserveRows(filteredIndices_, familyCount)) return false;

  if (!reader.rewindFamilies()) {
    LOG_ERR("FONT", "Cannot rewind manifest families");
    errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
    return false;
  }
  while (readFamily()) {
    JsonObject fObj = entry.as<JsonObject>();
    if (families_.size() == familyCount) {
      LOG_ERR("FONT", "Manifest family count changed while reading");
      errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
      return false;
    }
    ManifestFamily family;
    if (!internString(fObj["name"] | "", family.name) || !internString(fObj["description"] | "", family.description)) {
      errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
      return false;
    }

    for (JsonVariant script : fObj["scripts"].as<JsonArray>()) {
      const char* familyTag = script.as<const char*>();
      if (!familyTag) continue;
      for (size_t groupIndex = 0; groupIndex < scriptGroupLabels_.size(); groupIndex++) {
        JsonObject groupObj = groupsArr[groupIndex].as<JsonObject>();
        const char* groupTag = groupObj["tag"] | "";
        if (std::strcmp(familyTag, groupTag) == 0) {
          family.scriptMask |= uint32_t{1} << groupIndex;
          break;
        }
      }
    }

    family.fileStart = fileEntryCount_;
    for (JsonObject fileObj : fObj["files"].as<JsonArray>()) {
      ManifestFile file;
      if (!internString(fileObj["name"] | "", file.name)) {
        errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
        return false;
      }
      file.size = fileObj["size"] | 0u;

      if (!fileObj["crc32"].is<uint32_t>()) {
        LOG_ERR("FONT", "Malformed manifest file entry: missing or invalid crc32 for %s", str(file.name));
        errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
        return false;
      }
      file.crc32 = fileObj["crc32"].as<uint32_t>();

      family.totalSize += file.size;
      if (fileEntryCount_ >= manifestFileCount) {
        LOG_ERR("FONT", "Manifest file count changed while reading");
        errorMessage_ = tr(STR_INVALID_FONT_MANIFEST);
        return false;
      }
      files_[fileEntryCount_++] = file;
    }
    family.fileCount = fileEntryCount_ - family.fileStart;

    const auto* localFamily = fontInstaller_.findFamily(str(family.name));
    family.installed = localFamily != nullptr;

    // Detect updates by comparing manifest file sizes with files on disk.
    // Not a checksum, but a size mismatch reliably indicates a rebuild in practice.
    // The legacy registry is .cpfont-only on the fork; native TTF families are
    // managed separately by TtfFontDownloadActivity (CROSSPOINT_TTF_READER).
    if (localFamily) {
      for (uint32_t i = 0; i < family.fileCount; i++) {
        const ManifestFile& file = files_[family.fileStart + i];
        char path[128];
        FontInstaller::buildFontPath(str(family.name), str(file.name), path, sizeof(path));
        HalFile f;
        if (Storage.openFileForRead("FONT", path, f)) {
          size_t actual = f.fileSize();
          f.close();
          if (actual != file.size) {
            family.hasUpdate = true;
            break;
          }
        } else {
          // File missing on disk but family dir exists — treat as update
          family.hasUpdate = true;
          break;
        }
      }
    }

    families_.push_back(family);
  }

  if (err) return false;

  const size_t rowCapacity = std::max(families_.size() + 2, scriptGroupLabels_.size() + 1);
  if (!reserveRows(rowLabels_, rowCapacity) || !reserveRows(rowItems_, rowCapacity)) return false;

  LOG_DBG("FONT", "Manifest loaded: %zu families, %zu script groups", families_.size(), scriptGroupLabels_.size());
  return true;
}

// --- Download ---

void FontDownloadActivity::downloadAll() {
  cancelRequested_ = false;
  for (const int familyIndex : filteredIndices_) {
    if (families_[familyIndex].installed) continue;
    downloadFamily(families_[familyIndex]);
    if (state_ == ERROR || cancelRequested_) return;
  }

  {
    RenderLock lock(*this);
    state_ = COMPLETE;
  }
}

void FontDownloadActivity::updateAll() {
  cancelRequested_ = false;
  for (const int familyIndex : filteredIndices_) {
    if (!families_[familyIndex].hasUpdate) continue;
    downloadFamily(families_[familyIndex]);
    if (state_ == ERROR || cancelRequested_) return;
  }

  {
    RenderLock lock(*this);
    state_ = COMPLETE;
  }
}

bool FontDownloadActivity::showDownloadAllRow() const {
  for (const int familyIndex : filteredIndices_) {
    if (!families_[familyIndex].installed) return true;
  }
  return false;
}

bool FontDownloadActivity::showUpdateAllRow() const {
  for (const int familyIndex : filteredIndices_) {
    if (families_[familyIndex].hasUpdate) return true;
  }
  return false;
}

int FontDownloadActivity::specialRowCount() const {
  return (showDownloadAllRow() ? 1 : 0) + (showUpdateAllRow() ? 1 : 0);
}

bool FontDownloadActivity::isDownloadAllRow(int index) const { return showDownloadAllRow() && index == 0; }

bool FontDownloadActivity::isUpdateAllRow(int index) const {
  return showUpdateAllRow() && index == (showDownloadAllRow() ? 1 : 0);
}

int FontDownloadActivity::listItemCount() const {
  return filteredIndices_.empty() ? 0 : static_cast<int>(filteredIndices_.size()) + specialRowCount();
}

int FontDownloadActivity::listCount() const {
  switch (state_) {
    case GROUP_LIST:
      return groupListItemCount();
    case FAMILY_LIST:
      return listItemCount();
    case WIFI_SELECTION:
    case LOADING_MANIFEST:
    case DOWNLOADING:
    case COMPLETE:
    case ERROR:
      return 0;
  }
  return 0;
}

int FontDownloadActivity::familyIndexFromList(const int listIndex) const {
  const int filteredIndex = listIndex - specialRowCount();
  if (filteredIndex < 0 || filteredIndex >= static_cast<int>(filteredIndices_.size())) return -1;
  return filteredIndices_[filteredIndex];
}

int FontDownloadActivity::groupMemberCount(const int scriptGroupIndex) const {
  if (scriptGroupIndex < 0 || scriptGroupIndex >= static_cast<int>(scriptGroupLabels_.size())) return 0;
  const uint32_t groupBit = uint32_t{1} << scriptGroupIndex;
  int count = 0;
  for (const auto& family : families_) {
    if (family.scriptMask & groupBit) count++;
  }
  return count;
}

void FontDownloadActivity::buildFilteredIndices(const int groupListIndex) {
  filteredIndices_.clear();
  filteredIndices_.reserve(families_.size());
  if (groupListIndex <= 0) {
    for (int familyIndex = 0; familyIndex < static_cast<int>(families_.size()); familyIndex++) {
      filteredIndices_.push_back(familyIndex);
    }
    return;
  }

  const uint32_t groupBit = uint32_t{1} << (groupListIndex - 1);
  for (int familyIndex = 0; familyIndex < static_cast<int>(families_.size()); familyIndex++) {
    if (families_[familyIndex].scriptMask & groupBit) filteredIndices_.push_back(familyIndex);
  }
}

void FontDownloadActivity::enterGroup(const int groupListIndex) {
  closeRouting();
  buildFilteredIndices(groupListIndex);
  {
    RenderLock lock(*this);
    nav.reset();
    state_ = FAMILY_LIST;
    rowsDirty_ = true;
  }
}

size_t FontDownloadActivity::totalDownloadSize() const {
  size_t total = 0;
  for (const int familyIndex : filteredIndices_) {
    if (!families_[familyIndex].installed) total += families_[familyIndex].totalSize;
  }
  return total;
}

size_t FontDownloadActivity::totalUpdateSize() const {
  size_t total = 0;
  for (const int familyIndex : filteredIndices_) {
    if (families_[familyIndex].hasUpdate) total += families_[familyIndex].totalSize;
  }
  return total;
}

// Standard CRC32 matching zlib/Python zlib.crc32().
bool FontDownloadActivity::computeFileCrc32(const char* path, uint32_t& outCrc) {
  HalFile f;
  if (!Storage.openFileForRead("FONT", path, f)) {
    return false;
  }
  constexpr size_t BUF_SIZE = 128;
  uint8_t buf[BUF_SIZE];
  uint32_t crc = 0;
  while (f.available()) {
    const int n = f.read(buf, BUF_SIZE);
    if (n <= 0) break;
    crc = esp_rom_crc32_le(crc, buf, static_cast<uint32_t>(n));
  }
  outCrc = crc;
  return true;
}

void FontDownloadActivity::suspendFontsForMutation(const char* familyName) {
  if (fontsSuspended_ || (strcasecmp(familyName, SETTINGS.uiFontFamilyName) != 0 &&
                          strcasecmp(familyName, SETTINGS.sdFontFamilyName) != 0))
    return;
  RenderLock lock(*this);
  sdFontSystem.releaseForStorage(renderer);
  fontsSuspended_ = true;
}

void FontDownloadActivity::downloadFamily(ManifestFamily& family) {
  {
    RenderLock lock(*this);
    state_ = DOWNLOADING;
    downloadingFamilyIndex_ = static_cast<int>(&family - families_.data());
    fileProgress_ = 0;
    fileTotal_ = 0;
    cancelRequested_ = false;
    goHomeRequested_ = false;
  }
  requestUpdateAndWait();

  // Rebuildable SD-font caches (glyph/kern arenas, CJK fallback tables) can
  // hold tens of KB the TLS session needs; release them up front rather than
  // starving the transfer. They repopulate on demand after the download.
  // Shared helper + claim note (§4): the per-family transfers run with the
  // claim already open, so this re-pull is a no-op for the claim's recorder
  // (idempotent step bit) but keeps the counter truthful.
  memclaim::releaseFontCaches(renderer);
  claim_.noteFontCachesPulled();
  LOG_DBG("FONT", "Free heap after SD font cache release: %d bytes", ESP.getFreeHeap());
  suspendFontsForMutation(str(family.name));

  // Check before touching the family directory so a failed update leaves the
  // installed family unchanged.
  if (!HttpDownloader::heapAvailableForTransfer()) {
    RenderLock lock(*this);
    state_ = ERROR;
    errorMessage_ = tr(STR_MEMORY_ERROR);
    return;
  }

  if (!fontInstaller_.ensureFamilyDir(str(family.name))) {
    RenderLock lock(*this);
    state_ = ERROR;
    errorMessage_ = "Failed to create font directory";
    return;
  }

  for (uint32_t i = 0; i < family.fileCount; i++) {
    const ManifestFile& file = files_[family.fileStart + i];

    {
      RenderLock lock(*this);
      fileProgress_ = 0;
      fileTotal_ = file.size;
    }
    requestUpdateAndWait();

    char destPath[128];
    FontInstaller::buildFontPath(str(family.name), str(file.name), destPath, sizeof(destPath));

    downloadUrl_.assign(baseUrl_).append(str(file.name));

    auto result = HttpDownloader::downloadToFile(
        downloadUrl_, destPath,
        [this](size_t downloaded, size_t total) {
          fileProgress_ = downloaded;
          fileTotal_ = total;
          mappedInput.update(true);
          if (mappedInput.isPressed(MappedInputManager::Button::Back) ||
              mappedInput.wasPressed(MappedInputManager::Button::Back)) {
            cancelRequested_ = true;
          }
          // Home remains available now; other configured actions are deferred to
          // the next main-loop pass by the transfer input pump.
          if (mappedInput.wasHomeGesture()) {
            cancelRequested_ = true;
            goHomeRequested_ = true;
          }
          // Progress arrives on every chunk, and each fast repaint drives the
          // screen's black pixels again; repaint at most every 5 s.
          if (millis() - lastProgressRepaintMs_ >= 5000) {
            lastProgressRepaintMs_ = millis();
            requestUpdate(true);
          }
        },
        // Bulk font transfers follow GitHub's release-asset redirect over plain
        // HTTP: the CRC check below (manifest fetched over TLS) covers
        // integrity, and skipping the second TLS session keeps the C3 heap out
        // of MEMORY_E territory.
        &cancelRequested_, "", "", /*headers=*/{}, /*downgradeRedirectsToHttp=*/true);

    if (result == HttpDownloader::ABORTED) {
      fontInstaller_.deleteFamily(str(family.name));
      family.installed = false;
      family.hasUpdate = false;
      if (goHomeRequested_) {
        onGoHome();
        return;
      }
      {
        RenderLock lock(*this);
        state_ = FAMILY_LIST;
        rowsDirty_ = true;  // installed/hasUpdate just changed above
      }
      return;
    }

    if (result != HttpDownloader::OK) {
      LOG_ERR("FONT", "Download failed: %s (%d)", str(file.name), result);
      fontInstaller_.deleteFamily(str(family.name));
      family.installed = false;
      family.hasUpdate = false;
      RenderLock lock(*this);
      state_ = ERROR;
      errorMessage_ = std::string("Download failed: ") + str(file.name);
      return;
    }

    uint32_t actualCrc = 0;
    if (!computeFileCrc32(destPath, actualCrc)) {
      LOG_ERR("FONT", "Failed to open file for CRC check: %s", destPath);
      fontInstaller_.deleteFamily(str(family.name));
      family.installed = false;
      family.hasUpdate = false;
      RenderLock lock(*this);
      state_ = ERROR;
      errorMessage_ = std::string("Failed to compute checksum: ") + str(file.name);
      return;
    }
    if (actualCrc != file.crc32) {
      LOG_ERR("FONT", "CRC32 mismatch for %s: got %08x expected %08x", str(file.name), actualCrc, file.crc32);
      fontInstaller_.deleteFamily(str(family.name));
      family.installed = false;
      family.hasUpdate = false;
      RenderLock lock(*this);
      state_ = ERROR;
      errorMessage_ = std::string("Checksum mismatch: ") + str(file.name);
      return;
    }
    LOG_DBG("FONT", "Downloaded %s (size=%u crc32=%08x)", str(file.name), file.size, actualCrc);

    if (!fontInstaller_.validateCpfontFile(destPath)) {
      LOG_ERR("FONT", "Invalid .cpfont: %s", destPath);
      fontInstaller_.deleteFamily(str(family.name));
      family.installed = false;
      family.hasUpdate = false;
      RenderLock lock(*this);
      state_ = ERROR;
      errorMessage_ = std::string("Invalid font file: ") + str(file.name);
      return;
    }
    currentFileIndex_++;
  }

  sdFontSystem.refreshRegistry();
  family.installed = true;
  family.hasUpdate = false;

  {
    RenderLock lock(*this);
    state_ = COMPLETE;
  }
}

void FontDownloadActivity::promptDeleteSelectedFamily() {
  const int pendingDeleteFamilyIndex = familyIndexFromList(nav.selected);
  if (pendingDeleteFamilyIndex < 0 || pendingDeleteFamilyIndex >= static_cast<int>(families_.size())) {
    return;
  }

  std::string heading = tr(STR_DELETE);
  const auto& family = families_[pendingDeleteFamilyIndex];
  std::string body = str(family.name);
  startActivityForResult(std::make_unique<ConfirmationActivity>(renderer, mappedInput, heading, body),
                         [this](const ActivityResult& result) { onDeleteConfirmationResult(result); });
}

void FontDownloadActivity::onDeleteConfirmationResult(const ActivityResult& result) {
  if (result.isCancelled) {
    requestUpdate();
    return;
  }

  const int familyIndex = familyIndexFromList(nav.selected);
  if (familyIndex < 0) {
    requestUpdate();
    return;
  }
  auto& family = families_[familyIndex];

  suspendFontsForMutation(str(family.name));
  if (fontInstaller_.deleteFamily(str(family.name)) != FontInstaller::Error::OK) {
    RenderLock lock(*this);
    state_ = ERROR;
    errorMessage_ = "Failed to delete font";
    downloadingFamilyIndex_ = -1;  // Retry reloads the list instead of downloading
  } else {
    sdFontSystem.refreshRegistry();
    family.installed = fontInstaller_.findFamily(str(family.name)) != nullptr;
    family.hasUpdate = false;
    // Unlike the other family_ mutations, this one stays in FAMILY_LIST (no
    // state_ transition to hang the rebuild off), so it must set the flag
    // directly.
    rowsDirty_ = true;
  }

  requestUpdate();
}

bool FontDownloadActivity::isSelectedFamilyDeletable() const {
  if (isDownloadAllRow(nav.selected) || isUpdateAllRow(nav.selected)) return false;
  if (nav.selected < specialRowCount() || nav.selected >= listItemCount()) return false;
  const auto& family = families_[familyIndexFromList(nav.selected)];
  return family.installed && !family.hasUpdate;
}

void FontDownloadActivity::activateSelected() {
  if (filteredIndices_.empty()) return;
  if (isDownloadAllRow(nav.selected)) {
    currentFileIndex_ = 0;
    currentFileTotal_ = 0;
    for (const int familyIndex : filteredIndices_) {
      if (!families_[familyIndex].installed) currentFileTotal_ += families_[familyIndex].fileCount;
    }
    downloadAll();
  } else if (isUpdateAllRow(nav.selected)) {
    currentFileIndex_ = 0;
    currentFileTotal_ = 0;
    for (const int familyIndex : filteredIndices_) {
      if (families_[familyIndex].hasUpdate) currentFileTotal_ += families_[familyIndex].fileCount;
    }
    updateAll();
  } else {
    // The special rows disappear when a download starts, so a stale selection
    // can map past the family table.
    const int familyIndex = familyIndexFromList(nav.selected);
    if (familyIndex < 0 || familyIndex >= static_cast<int>(families_.size())) return;
    auto& family = families_[familyIndex];
    if (!family.installed || family.hasUpdate) {
      currentFileIndex_ = 0;
      currentFileTotal_ = family.fileCount;
      downloadFamily(family);
    } else {
      promptDeleteSelectedFamily();
      return;
    }
  }
  requestUpdateAndWait();
}

void FontDownloadActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Content below the GUI.drawHeader band, above the button hints.
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (state_ == FAMILY_LIST && filteredIndices_.empty()) {
    screen.centeredText(tr(STR_NO_FONTS_AVAILABLE), screen.theme().bodyText);
    return;
  }

  if (rowsDirty_) {
    rebuildRowItems();
    rowsDirty_ = false;
  }

  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;               // air between the status and the row edge
  syncListViewport(screen, props);
  screen.list(props);
}

void FontDownloadActivity::rebuildRowItems() {
  switch (state_) {
    case GROUP_LIST:
      rebuildGroupRowItems();
      return;
    case FAMILY_LIST:
      rebuildFamilyRowItems();
      return;
    case WIFI_SELECTION:
    case LOADING_MANIFEST:
    case DOWNLOADING:
    case COMPLETE:
    case ERROR:
      rowLabels_.clear();
      rowItems_.clear();
      return;
  }
}

void FontDownloadActivity::rebuildGroupRowItems() {
  const int listSize = groupListItemCount();
  rowLabels_.assign(listSize, std::string());
  rowItems_.clear();
  rowItems_.reserve(listSize);
  for (int rowIndex = 0; rowIndex < listSize; rowIndex++) {
    fui::ListItem item;
    item.label = rowIndex == 0 ? tr(STR_ALL_FONTS) : str(scriptGroupLabels_[rowIndex - 1]);
    const int memberCount = rowIndex == 0 ? static_cast<int>(families_.size()) : groupMemberCount(rowIndex - 1);
    rowLabels_[rowIndex] = std::to_string(memberCount);
    item.value = rowLabels_[rowIndex].c_str();
    item.actionValue = static_cast<int16_t>(rowIndex);
    rowItems_.push_back(item);
  }
}

void FontDownloadActivity::rebuildFamilyRowItems() {
  const int listSize = listItemCount();
  rowLabels_.assign(listSize, std::string());
  rowItems_.clear();
  rowItems_.reserve(listSize);
  for (int i = 0; i < listSize; i++) {
    fui::ListItem item;
    if (isDownloadAllRow(i)) {
      rowLabels_[i] = std::string(tr(STR_DOWNLOAD_ALL)) + " (" + formatSize(totalDownloadSize()) + ")";
      item.label = rowLabels_[i].c_str();
    } else if (isUpdateAllRow(i)) {
      rowLabels_[i] = std::string(tr(STR_UPDATE_ALL)) + " (" + formatSize(totalUpdateSize()) + ")";
      item.label = rowLabels_[i].c_str();
    } else {
      const auto& family = families_[familyIndexFromList(i)];
      item.label = str(family.name);
      if (family.description != 0) item.subtitle = str(family.description);
      if (family.hasUpdate) {
        item.value = tr(STR_UPDATE_AVAILABLE);
      } else if (family.installed) {
        item.value = tr(STR_INSTALLED);
      }
    }
    item.actionValue = static_cast<int16_t>(i);
    rowItems_.push_back(item);
  }
}

// --- Input handling ---

bool FontDownloadActivity::handleCustomInput() {
  if (state_ == GROUP_LIST || state_ == FAMILY_LIST) {
    // The base list protocol (Back/Confirm, touch routing, swipe scroll,
    // button navigation) handles both list states.
    return false;
  }

  if (state_ == LOADING_MANIFEST) {
    // Back is polled every pass here, never locked out (§5): the claim pumps
    // one suspension lever per pass and the loop returns control in between.
    int x = 0;
    int y = 0;
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) || mappedInput.wasScreenTapped(x, y)) {
      // Levers stay as pulled; the claim ends with the activity (RAII member)
      // and the radio restore is deferred to the runtime re-arm (§3.3).
      onBackButton();
      return true;
    }
    manifestPass();
    return true;
  }

  if (state_ == COMPLETE) {
    int x = 0;
    int y = 0;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
      {
        RenderLock lock(*this);
        state_ = FAMILY_LIST;
        rowsDirty_ = true;  // the completed download changed installed/hasUpdate
      }
      requestUpdate();
    }
  } else if (state_ == ERROR) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      if (families_.empty()) {
        // Nothing was ever loaded (manifest-stage failure): the empty family
        // list would say less than the error screen — leave instead.
        finish();
        return true;
      }
      {
        RenderLock lock(*this);
        state_ = FAMILY_LIST;
        rowsDirty_ = true;  // the failed download reset installed/hasUpdate
      }
      requestUpdate();
    } else {
      int x = 0;
      int y = 0;
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
        if (downloadingFamilyIndex_ >= 0 && downloadingFamilyIndex_ < static_cast<int>(families_.size())) {
          downloadFamily(families_[downloadingFamilyIndex_]);
          requestUpdateAndWait();
          return true;
        }
        onWifiSelectionComplete(true);
        requestUpdate();
      }
    }
  }

  return true;
}

// --- Rendering ---

std::string FontDownloadActivity::formatSize(size_t bytes) {
  char buf[32];
  if (bytes >= 1024 * 1024) {
    snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  } else if (bytes >= 1024) {
    snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(bytes) / 1024.0);
  } else {
    snprintf(buf, sizeof(buf), "%zu B", bytes);
  }
  return buf;
}

void FontDownloadActivity::drawChrome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();

  const char* headerSubtitle = nullptr;
  if (state_ == FAMILY_LIST && hasGroupScreen()) {
    const int scriptGroupIndex = groupNav_.selected - 1;
    headerSubtitle = scriptGroupIndex >= 0 && scriptGroupIndex < static_cast<int>(scriptGroupLabels_.size())
                         ? str(scriptGroupLabels_[scriptGroupIndex])
                         : tr(STR_ALL_FONTS);
  }
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_FONT_BROWSER),
                 headerSubtitle);
}

void FontDownloadActivity::drawFooter() {
  if (state_ == GROUP_LIST) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_OPEN), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else if (state_ == FAMILY_LIST) {
    const bool hasVisibleFamilies = !filteredIndices_.empty();
    const char* confirmLabel = !hasVisibleFamilies            ? ""
                               : isSelectedFamilyDeletable()  ? tr(STR_DELETE)
                               : isUpdateAllRow(nav.selected) ? tr(STR_UPDATE)
                                                              : tr(STR_DOWNLOAD);
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, hasVisibleFamilies ? tr(STR_DIR_UP) : "",
                                              hasVisibleFamilies ? tr(STR_DIR_DOWN) : "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
}

void FontDownloadActivity::render(RenderLock&& lock) {
  if (state_ == GROUP_LIST || state_ == FAMILY_LIST) {
    UiListActivity::render(std::move(lock));
    return;
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const auto centerY = (pageHeight - lineHeight) / 2;
  // Each file starts with a synchronous zero-progress frame containing its name and controls.
  const bool progressOnly = state_ == DOWNLOADING && fileProgress_ > 0;
  const int barY = centerY + metrics.verticalSpacing;
  const int barHeight = metrics.progressBarHeight + BaseTheme::PROGRESS_LABEL_GAP + lineHeight;
  if (progressOnly) {
    renderer.fillRect(0, barY, pageWidth, barHeight, false);
  } else {
    renderer.clearScreen();
    drawChrome();
  }

  if (state_ == LOADING_MANIFEST) {
    renderer.drawCenteredText(UI_10_FONT_ID, centerY, tr(STR_LOADING_FONT_LIST));
  } else if (state_ == DOWNLOADING) {
    if (!progressOnly) {
      const auto& family = families_[downloadingFamilyIndex_];

      std::string statusText = std::string(tr(STR_DOWNLOADING)) + " " + str(family.name) + " (" +
                               std::to_string(currentFileIndex_ + 1) + "/" + std::to_string(currentFileTotal_) + ")";
      renderer.drawCenteredText(UI_10_FONT_ID, centerY - lineHeight, statusText.c_str());
    }

    float progress = 0;
    if (fileTotal_ > 0) {
      progress = static_cast<float>(fileProgress_) / static_cast<float>(fileTotal_);
    }

    GUI.drawProgressBar(
        renderer,
        Rect{metrics.contentSidePadding, barY, pageWidth - metrics.contentSidePadding * 2, metrics.progressBarHeight},
        static_cast<int>(progress * 100), 100);
    if (progressOnly) {
      renderer.displayWindow(0, barY, pageWidth, barHeight);
      return;
    }

    const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else if (state_ == COMPLETE) {
    renderer.drawCenteredText(UI_10_FONT_ID, centerY, tr(STR_FONT_INSTALLED), true, EpdFontFamily::BOLD);
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  } else if (state_ == ERROR) {
    renderer.drawCenteredText(UI_10_FONT_ID, centerY - lineHeight, tr(STR_FONT_INSTALL_FAILED), true,
                              EpdFontFamily::BOLD);
    if (!errorMessage_.empty()) {
      renderer.drawCenteredText(UI_10_FONT_ID, centerY + metrics.verticalSpacing, errorMessage_.c_str());
    }
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_RETRY), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }

  renderer.displayBuffer();
}

#endif  // !CROSSPOINT_TTF_READER
