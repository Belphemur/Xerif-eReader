#include "ProgressManager.h"

#include <Logging.h>
#include <Memory.h>

#include <cstdio>
#include <cstring>

#include "../lib/Epub/CachePath.h"
#include "MemSentinel.h"
#include "activities/reader/ProgressFile.h"
#include "activities/reader/ProgressRecord.h"

namespace {

// Unsigned-safe seconds since the last flush: millis()/1000 wraps (~49.7
// days). A wrapped 'now' must not read as a huge number (spurious flushes) —
// nor as "not elapsed" forever (progress suppression until the epoch catches
// up): the elapsed span is unknowable, so force the interval gate open once
// and let timing resume from the new epoch on the flush that follows.
uint32_t secsSinceFlush(const uint32_t lastSec) {
  const uint32_t now = static_cast<uint32_t>(millis() / 1000);
  if (now >= lastSec) return now - lastSec;
  return ProgressManager::FLUSH_INTERVAL_MS / 1000;
}
// Low priority: progress persistence must never compete with rendering or
// input. Pinned to core 0 on dual-core boards (the render task owns core 1,
// ActivityManager.cpp); on single-core boards core 0 is the only core.
// NOTE: this ESP-IDF build passes usStackDepth in BYTES (the render task
// passes 8192 directly), not FreeRTOS words.
constexpr UBaseType_t WORKER_PRIORITY = 1;
// The flush path reaches deep into SdFat (write + flush + remove + rename
// through HalStorage), which needs well over 2 KB — 2048 B overflowed the
// stack canary on the first real flush (Guru Meditation on progress_mgr).
// Device soak measured HWM 1400B free at 4096 — too thin for SD-retry
// nesting; 6144 restores a comfortable margin. Track it with the
// high-water-mark log in the worker loop.
constexpr size_t WORKER_STACK_BYTES = 6144;
constexpr char WORKER_TASK_NAME[] = "progress_mgr";
constexpr char MUTEX_TAG[] = "PRG";

// Copy fallback stages files (<dest>.tmp -> dest) so an interrupted copy leaves
// a missing destination, not a torn cache. The legacy directory is only ever
// read on this path; it remains the source of truth until the new record is
// live. The rename path moves the legacy directory itself into the new key.
constexpr size_t kMigrationCopyChunk = 1024;

bool ensureDirectoryExists(const std::string& path) {
  if (Storage.exists(path.c_str())) return true;
  if (!Storage.mkdir(path.c_str(), true)) {
    LOG_ERR(MUTEX_TAG, "Could not create migration cache dir: %s", path.c_str());
    return false;
  }
  return true;
}

struct CopyProgress {
  ProgressManager::MigrationProgressFn fn = nullptr;
  void* ctx = nullptr;
  size_t done = 0;
  size_t total = 0;

  void report() const {
    if (fn != nullptr) fn(ctx, done, total);
  }
};

// Total bytes copyCacheTree() will actually copy (existing destinations are
// skipped by copyCacheFile): lets the optional callback report a real percent.
void measureCacheTree(const std::string& from, const std::string& to, size_t& total) {
  HalFile dir = Storage.open(from.c_str());
  if (!dir || !dir.isDirectory()) return;
  for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    char name[256] = {};
    const size_t nameLen = entry.getName(name, sizeof(name));
    if (nameLen == 0 || nameLen >= sizeof(name)) return;
    const bool isDir = entry.isDirectory();
    const uint64_t fileSize = entry.fileSize64();
    entry.close();
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, "progress.bin") == 0) continue;
    const size_t len = strlen(name);
    if (len >= 4 && strcmp(name + len - 4, ".tmp") == 0) continue;
    const std::string childFrom = from + "/" + name;
    const std::string childTo = to + "/" + name;
    if (isDir) {
      measureCacheTree(childFrom, childTo, total);
    } else if (!Storage.exists(childTo.c_str())) {
      total += static_cast<size_t>(fileSize);
    }
  }
}

bool copyCacheFile(const std::string& from, const std::string& to, CopyProgress* progress = nullptr) {
  // A partially migrated tree can already contain some files: never replace
  // them, they may have been written by this firmware after the key change.
  if (Storage.exists(to.c_str())) return true;
  HalFile in;
  if (!Storage.openFileForRead(MUTEX_TAG, from, in)) {
    LOG_ERR(MUTEX_TAG, "Could not open legacy cache file: %s", from.c_str());
    return false;
  }
  const std::string staged = to + ".tmp";
  {
    HalFile out;
    if (!Storage.openFileForWrite(MUTEX_TAG, staged, out)) {
      LOG_ERR(MUTEX_TAG, "Could not stage migrated cache file: %s", staged.c_str());
      return false;
    }
    // A half-written stage is not a cache: release its SD space on every
    // failure so a full card cannot block the progress record behind it.
    const auto discardStaged = [&] {
      out.close();
      Storage.remove(staged.c_str());
    };
    uint8_t chunk[kMigrationCopyChunk];
    for (;;) {
      const int n = in.read(chunk, sizeof(chunk));
      if (n < 0) {
        discardStaged();
        LOG_ERR(MUTEX_TAG, "Failed reading legacy cache file: %s", from.c_str());
        return false;
      }
      if (n == 0) break;
      if (out.write(chunk, static_cast<size_t>(n)) != static_cast<size_t>(n)) {
        discardStaged();
        LOG_ERR(MUTEX_TAG, "Failed staging migrated cache file: %s", staged.c_str());
        return false;
      }
      if (progress != nullptr) {
        progress->done += static_cast<size_t>(n);
        progress->report();
      }
    }
    out.flush();
    if (!out.close()) {
      Storage.remove(staged.c_str());
      LOG_ERR(MUTEX_TAG, "Failed closing staged cache file: %s", staged.c_str());
      return false;
    }
  }
  if (!Storage.replaceFile(staged.c_str(), to.c_str())) {
    Storage.remove(staged.c_str());
    LOG_ERR(MUTEX_TAG, "Failed publishing migrated cache file: %s", to.c_str());
    return false;
  }
  return true;
}

bool copyCacheTree(const std::string& from, const std::string& to, CopyProgress* progress = nullptr) {
  if (!ensureDirectoryExists(to)) return false;
  HalFile dir = Storage.open(from.c_str());
  if (!dir || !dir.isDirectory()) {
    LOG_ERR(MUTEX_TAG, "Legacy cache dir not readable: %s", from.c_str());
    return false;
  }
  for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    char name[256] = {};
    const size_t nameLen = entry.getName(name, sizeof(name));
    if (nameLen == 0 || nameLen >= sizeof(name)) {
      LOG_ERR(MUTEX_TAG, "Bad name in legacy cache dir: %s", from.c_str());
      return false;
    }
    const bool isDir = entry.isDirectory();
    entry.close();
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, "progress.bin") == 0) continue;
    const size_t len = strlen(name);
    if (len >= 4 && strcmp(name + len - 4, ".tmp") == 0) continue;
    const std::string childFrom = from + "/" + name;
    const std::string childTo = to + "/" + name;
    if (isDir) {
      if (!copyCacheTree(childFrom, childTo, progress)) return false;
    } else if (!copyCacheFile(childFrom, childTo, progress)) {
      return false;
    }
  }
  return true;
}

bool endsWith(const char* s, const char* suffix) {
  const size_t slen = strlen(s);
  const size_t suflen = strlen(suffix);
  return slen >= suflen && strcmp(s + slen - suflen, suffix) == 0;
}

bool allDigits(const char* s, const size_t len) {
  if (len == 0) return false;
  for (size_t i = 0; i < len; ++i) {
    if (s[i] < '0' || s[i] > '9') return false;
  }
  return true;
}

// Home can create the new-key cache directory before the reader opens the
// book, solely to hold a freshly generated thumbnail/cover artifact. Those
// files have no reading state and can be discarded so the migration still
// takes the instant rename path; any other entry means a real conflict.
bool isThumbnailArtifactName(const char* name) {
  if (strcmp(name, "cover_legacy_v3.bmp") == 0 || strcmp(name, "cover_legacy_v3_crop.bmp") == 0 ||
      strcmp(name, "cover_original_v3.bmp") == 0 || strcmp(name, "cover_original_v3_crop.bmp") == 0 ||
      strcmp(name, ".cover.jpg") == 0 || strcmp(name, ".cover.png") == 0 || strcmp(name, ".cover.gif") == 0) {
    return true;
  }
  if (strncmp(name, "thumb_", 6) == 0 && endsWith(name, ".bmp")) {
    return allDigits(name + 6, strlen(name) - 6 - 4);
  }
  if (strncmp(name, "cover_c", 7) == 0 && endsWith(name, ".pxc")) {
    return (name[7] == 'f' || name[7] == 'k') && name[8] == '_' && allDigits(name + 9, strlen(name) - 9 - 4);
  }
  if (strncmp(name, ".cc", 3) == 0 && (endsWith(name, ".tmp") || endsWith(name, ".tmp.asm"))) {
    size_t i = 3;
    while (name[i] >= '0' && name[i] <= '9') ++i;
    return i > 3 && name[i] == '.';
  }
  return false;
}

bool destinationHasOnlyThumbnailArtifacts(const std::string& path) {
  HalFile dir = Storage.open(path.c_str());
  if (!dir || !dir.isDirectory()) return false;
  bool sawArtifact = false;
  for (HalFile entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    char name[256] = {};
    const size_t nameLen = entry.getName(name, sizeof(name));
    const bool isDir = entry.isDirectory();
    entry.close();
    if (nameLen == 0 || nameLen >= sizeof(name) || isDir) return false;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
    if (!isThumbnailArtifactName(name)) return false;
    sawArtifact = true;
  }
  // An empty destination keeps the historical conflict semantics: only a
  // directory that actually holds Home's thumbnail artifacts is discarded.
  return sawArtifact;
}

bool readExactBytes(const char* tag, const std::string& path, uint8_t* out, size_t len) {
  HalFile f;
  if (!Storage.openFileForRead(tag, path, f) || f.fileSize64() != len) return false;
  return f.read(out, len) == static_cast<int>(len);
}

ProgressManager::Record fallbackRecordFor(const ProgressRecord& decoded) {
  ProgressManager::Record rec{};
  rec.spineIndex = decoded.spineIndex;
  rec.pageNumber = decoded.pageNumber;
  rec.pageCount = decoded.pageCount;
#if defined(CROSSPOINT_TTF_READER)
  if (decoded.hasGeneration) {
    // The 16-byte slot carries a chapter char anchor, NOT a text offset.
    rec.visibleTextOffset = decoded.charOffset;
    rec.generation = decoded.generation;
    rec.hasGeneration = true;
    return rec;
  }
#endif
  if (decoded.hasOffset) {
    rec.visibleTextOffset = decoded.visibleTextOffset;
    rec.hasOffset = true;
  }
  return rec;
}

struct LegacyMigrationPlan {
  std::string newPath;
  std::string newRecord;
  std::string legacyPath;
  std::string legacyRecord;
  uint8_t bytes[progress_record::kSizeGeneration] = {};
  size_t size = 0;
  ProgressRecord decoded;
};

// Single eligibility implementation shared by willMigrateLegacyCache() and
// migrateLegacyEpubCache(). Side-effect free: reads and decodes the legacy
// record, never creates/renames/writes. Fills `plan` when non-null.
bool inspectLegacyMigration(const char* bookPath, const char* cacheDir, const char* newCachePath,
                            LegacyMigrationPlan* plan) {
  if (bookPath == nullptr || cacheDir == nullptr || newCachePath == nullptr) return false;
  const std::string newPath = newCachePath;
  const std::string newRecord = newPath + "/progress.bin";
  if (Storage.exists(newRecord.c_str())) return false;  // the new record IS the migration marker

  const std::string legacyPath = makeLegacyEpubCachePath(bookPath, cacheDir);
  if (legacyPath == newPath) return false;
  const std::string legacyRecord = legacyPath + "/progress.bin";
  HalFile f;
  if (!Storage.openFileForRead(MUTEX_TAG, legacyRecord, f)) return false;
  uint8_t bytes[progress_record::kSizeGeneration] = {};
  const size_t size = static_cast<size_t>(f.fileSize64());
  // decode() deliberately salvages any unknown length as a 6-byte base record;
  // migration must not bless a truncated 10/16-byte record as the canonical
  // marker. Only the three written layouts are eligible (D1 contract 2).
  const bool canonicalSize = size == progress_record::kSizeBase || size == progress_record::kSizeOffset ||
                             size == progress_record::kSizeGeneration;
  if (!canonicalSize || f.read(bytes, size) != static_cast<int>(size)) {
    LOG_ERR(MUTEX_TAG, "Unreadable legacy progress record: %s", legacyRecord.c_str());
    return false;
  }
  f.close();
  // decode() keys on length: a 10-byte offset record and a 16-byte generation
  // record must never be conflated.
  ProgressRecord decoded;
  if (progress_record::decode(bytes, size, decoded) != size) {
    LOG_ERR(MUTEX_TAG, "Ignoring malformed legacy progress record: %s", legacyRecord.c_str());
    return false;
  }
  if (plan != nullptr) {
    plan->newPath = newPath;
    plan->newRecord = newRecord;
    plan->legacyPath = legacyPath;
    plan->legacyRecord = legacyRecord;
    plan->size = size;
    memcpy(plan->bytes, bytes, size);
    plan->decoded = decoded;
  }
  return true;
}
}  // namespace

ProgressManager progressManager;

void ProgressManager::begin() {
  if (stateMutex_ != nullptr || diskMutex_ != nullptr) return;  // idempotent
  stateMutex_ = xSemaphoreCreateMutex();
  if (stateMutex_ == nullptr) {
    LOG_ERR(MUTEX_TAG, "OOM: progress state mutex");
    return;
  }
  diskMutex_ = xSemaphoreCreateMutex();
  if (diskMutex_ == nullptr) {
    LOG_ERR(MUTEX_TAG, "OOM: progress disk mutex");
    vSemaphoreDelete(stateMutex_);
    stateMutex_ = nullptr;
    return;
  }
  LOG_DBG(MUTEX_TAG, "begin(): state and disk mutexes created");
  // Dynamic allocation via the pool (user directive): PSRAM-backed on
  // BOARD_HAS_PSRAM boards, DRAM otherwise. Null on OOM = every operation
  // becomes a safe no-op (fail closed).
  auto cur = poolMakeBytes(sizeof(ProgressManager::Record));
  auto last = poolMakeBytes(sizeof(ProgressManager::Record));
  if (cur == nullptr || last == nullptr) {
    LOG_ERR(MUTEX_TAG, "OOM: progress state");
    vSemaphoreDelete(diskMutex_);
    vSemaphoreDelete(stateMutex_);
    diskMutex_ = nullptr;
    stateMutex_ = nullptr;
    return;  // mutexes are gone; ops no-op on null state
  }
  current_ = reinterpret_cast<ProgressManager::Record*>(cur.get());
  lastFlushed_ = reinterpret_cast<ProgressManager::Record*>(last.get());
  *current_ = ProgressManager::Record{};
  *lastFlushed_ = ProgressManager::Record{};
  ttfHasFlushed_ = false;
  // Ownership released to the raw members; the destructor poolFree()s them.
  (void)cur.release();
  (void)last.release();
  // Exit handshake; see workerStopping_/workerExit_. Without the handshake
  // the worker must not run: a later destructor could otherwise free state
  // it still reads.
  workerExit_ = xSemaphoreCreateBinary();
  if (workerExit_ == nullptr) {
    LOG_ERR(MUTEX_TAG, "OOM: progress worker exit semaphore");
    releaseState();
    return;
  }
  if (xTaskCreatePinnedToCore(
          [](void* ctx) {
            auto* self = static_cast<ProgressManager*>(ctx);
            for (;;) {
              // Block until a save() queues a write; cap the block at
              // FLUSH_INTERVAL_MS so a queued write also fires within one
              // interval even if its notification raced a flush.
              bool owed = false;
              if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(FLUSH_INTERVAL_MS)) == 0) {
                if (self->workerStopping_) break;
                xSemaphoreTake(self->stateMutex_, portMAX_DELAY);
                owed = self->writeQueued_;
                xSemaphoreGive(self->stateMutex_);
                if (!owed) continue;  // interval elapsed with nothing owed
              }
              if (self->workerStopping_) break;
              LOG_INF(MUTEX_TAG, "worker: wake (queued=%d)", owed ? 1 : 0);
              const bool ok = self->flushChanged();
#if defined(CROSSPOINT_FONT_BACKEND_FT) && CROSSPOINT_FONT_BACKEND_FT
              memSentinelCheck("progress flush");
#endif
              LOG_DBG(MUTEX_TAG, "worker: stack high-water=%u bytes",
                      static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
              if (!ok) {
                LOG_ERR(MUTEX_TAG, "Worker flush failed (queued retry on next save)");
              }
            }
            xSemaphoreGive(self->workerExit_);
            vTaskDelete(nullptr);
          },
          WORKER_TASK_NAME, WORKER_STACK_BYTES, this, WORKER_PRIORITY, &worker_, 0) != pdPASS) {
    LOG_ERR(MUTEX_TAG, "Failed to create progress worker task");
    worker_ = nullptr;
    releaseState();
  }
}

void ProgressManager::releaseState() {
  if (current_ != nullptr) {
    poolFree(current_);
    current_ = nullptr;
  }
  if (lastFlushed_ != nullptr) {
    poolFree(lastFlushed_);
    lastFlushed_ = nullptr;
  }
  if (stateMutex_ != nullptr) {
    vSemaphoreDelete(stateMutex_);
    stateMutex_ = nullptr;
  }
  if (diskMutex_ != nullptr) {
    vSemaphoreDelete(diskMutex_);
    diskMutex_ = nullptr;
  }
  if (workerExit_ != nullptr) {
    vSemaphoreDelete(workerExit_);
    workerExit_ = nullptr;
  }
}

ProgressManager::~ProgressManager() {
  // Quiesce the worker BEFORE releasing the state it reads. It acknowledges
  // exactly once: after its loop leaves either a blocked wake (notification
  // below) or an in-flight flush, and before vTaskDelete().
  if (worker_ != nullptr) {
    workerStopping_ = true;
    xTaskNotifyGive(worker_);
    if (workerExit_ != nullptr) {
      // A flush can take several seconds on slow SD; waiting here is safe in
      // the only teardown path (global static destruction after loop()).
      xSemaphoreTake(workerExit_, portMAX_DELAY);
    }
    worker_ = nullptr;
  }
  releaseState();
}

void ProgressManager::armFallbackPosition(const uint16_t spineIndex) {
  if (stateMutex_ == nullptr) return;
  xSemaphoreTake(stateMutex_, portMAX_DELAY);
  fallbackArmed_ = true;
  fallbackSpine_ = spineIndex;
  xSemaphoreGive(stateMutex_);
}

bool ProgressManager::shouldKeepUnreadableFallback(const uint16_t spineIndex, const uint16_t pageNumber,
                                                   const char* cachePathForCheck) {
  if (stateMutex_ == nullptr || pageNumber != 0) return false;
  bool armed = false;
  uint16_t fallbackSpine = 0;
  char cachePath[sizeof(cachePath_)] = {};
  xSemaphoreTake(stateMutex_, portMAX_DELAY);
  armed = fallbackArmed_;
  fallbackSpine = fallbackSpine_;
  if (armed) memcpy(cachePath, cachePath_, sizeof(cachePath));
  xSemaphoreGive(stateMutex_);
  if (!armed || spineIndex != fallbackSpine || cachePath[0] == '\0') return false;
  if (cachePathForCheck != nullptr && strcmp(cachePath, cachePathForCheck) != 0) return false;
  char progressPath[sizeof(cachePath_) + 16] = {};
  snprintf(progressPath, sizeof(progressPath), "%s/progress.bin", cachePath);
  return Storage.exists(progressPath);
}

bool ProgressManager::openBook(const char* cachePath, uint16_t& spineIndex, uint16_t& pageNumber, uint16_t& pageCount,
                               uint32_t& visibleTextOffset) {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "openBook(): unavailable (disk mutex/state null)");
    return false;
  }
  LOG_DBG(MUTEX_TAG, "openBook(): path=%s", cachePath ? cachePath : "null");
  // Full reset: a previous book's state must never seed this book's gate.
  xSemaphoreTake(stateMutex_, portMAX_DELAY);
  *current_ = ProgressManager::Record{};
  *lastFlushed_ = ProgressManager::Record{};
  ttfHasFlushed_ = false;
  closing_ = false;
  writeQueued_ = false;
  fallbackArmed_ = false;
  fallbackSpine_ = 0;
  lastFlushSec_ = static_cast<uint32_t>(millis() / 1000);
  xSemaphoreGive(stateMutex_);
  LOG_DBG(MUTEX_TAG, "openBook(): prior state reset");

  if (cachePath == nullptr || cachePath[0] == '\0') {
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    cachePath_[0] = '\0';
    bookOpen_ = false;
    xSemaphoreGive(stateMutex_);
    LOG_DBG(MUTEX_TAG, "openBook(): empty path, disabled");
    return false;
  }
  char localPath[sizeof(cachePath_)] = {};
  const int written = snprintf(localPath, sizeof(localPath), "%s", cachePath);
  if (written < 0 || static_cast<size_t>(written) >= sizeof(localPath)) {
    // Truncated path would scatter progress.bin into a wrong directory;
    // disable rather than write there (Copilot, PR #107).
    LOG_ERR(MUTEX_TAG, "Cache path too long: %s", cachePath);
    LOG_DBG(MUTEX_TAG, "openBook(): aborted (path too long)");
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    cachePath_[0] = '\0';
    bookOpen_ = false;
    xSemaphoreGive(stateMutex_);
    return false;
  }
  // Book activation + the baseline disk read hold diskMutex_ so a worker's
  // commitRecord — which validates the session under the same lock before
  // its disk write — can never land a stale record into this open (or be
  // read by this load). The generation bump invalidates any snapshot the
  // previous session's worker still carries.
  xSemaphoreTake(diskMutex_, portMAX_DELAY);
  xSemaphoreTake(stateMutex_, portMAX_DELAY);
  memcpy(cachePath_, localPath, sizeof(localPath));
  bookOpen_ = true;
  ++bookGeneration_;
  xSemaphoreGive(stateMutex_);

  // A migration fallback is single-use and book-scoped; a later open must
  // never inherit another book's legacy record.
  const Record fallback = legacyFallback_;
  const bool useFallback = legacyFallbackAvailable_;
  legacyFallbackAvailable_ = false;
#if defined(CROSSPOINT_TTF_READER)
  ttfLegacyFallbackApplied_ = false;
#endif
  size_t size = load(cachePath_, spineIndex, pageNumber, pageCount, visibleTextOffset);
  if (size == 0 && useFallback) {
    spineIndex = fallback.spineIndex;
    pageNumber = fallback.pageNumber;
    pageCount = fallback.pageCount;
    visibleTextOffset = fallback.visibleTextOffset;
    size = legacyFallbackHasGeneration_
               ? progress_record::kSizeGeneration
               : (fallback.hasOffset ? progress_record::kSizeOffset : progress_record::kSizeBase);
#if defined(CROSSPOINT_TTF_READER)
    ttfLegacyFallbackApplied_ = legacyFallbackHasGeneration_;
#endif
    LOG_INF(MUTEX_TAG, "Restoring unpublished migration position: spine=%u page=%u", spineIndex, pageNumber);
  }
  xSemaphoreGive(diskMutex_);
  if (size > 0) {
    // A generation-tagged (16-byte) TTF record read through the legacy open
    // degrades: its charOffset slot is NOT a visible text offset.
    const bool hasOffset = (size == progress_record::kSizeOffset);
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    current_->spineIndex = spineIndex;
    current_->pageNumber = pageNumber;
    current_->pageCount = pageCount;
    current_->hasOffset = hasOffset;
    current_->visibleTextOffset = visibleTextOffset;
#if defined(CROSSPOINT_TTF_READER)
    if (ttfLegacyFallbackApplied_) {
      current_->hasOffset = false;
      current_->hasGeneration = true;
      current_->generation = fallback.generation;
    }
#endif
    *lastFlushed_ = *current_;  // disk state IS the baseline
    ttfHasFlushed_ = true;
    xSemaphoreGive(stateMutex_);
    LOG_INF(MUTEX_TAG, "Progress loaded: spine=%u page=%u/%u", spineIndex, pageNumber, pageCount);
  } else {
    LOG_DBG(MUTEX_TAG, "openBook(): no existing progress record (size=%u)", size);
  }
  return size > 0;
}

bool ProgressManager::willMigrateLegacyCache(const char* bookPath, const char* cacheDir,
                                             const char* newCachePath) const {
  if (diskMutex_ == nullptr || current_ == nullptr) return false;
  return inspectLegacyMigration(bookPath, cacheDir, newCachePath, nullptr);
}

bool ProgressManager::migrateLegacyEpubCache(const char* bookPath, const char* cacheDir, const char* newCachePath,
                                             const MigrationProgressFn progressFn, void* progressCtx) {
  // Same availability guard as willMigrateLegacyCache(), but one inspection:
  // the reader's probe is the only pre-check, and migration re-verifies once
  // so a direct caller still gets the full eligibility contract.
  if (diskMutex_ == nullptr || current_ == nullptr) return false;
  LegacyMigrationPlan plan;
  if (!inspectLegacyMigration(bookPath, cacheDir, newCachePath, &plan)) return false;

  // Keep the decoded position even if publishing fails: the open below is
  // still required to restore it (D1 §3, position restore over cache copies).
  xSemaphoreTake(diskMutex_, portMAX_DELAY);
  legacyFallback_ = fallbackRecordFor(plan.decoded);
  legacyFallbackHasGeneration_ = plan.decoded.hasGeneration;
  legacyFallbackAvailable_ = true;
  xSemaphoreGive(diskMutex_);

  // Rename-first: when the destination is absent (or holds only a Home-
  // generated thumbnail, which has no reading state), a same-filesystem
  // directory rename makes the legacy dir BE the new dir (instant, no data
  // movement). A failed rename or a destination with real cache state takes
  // the copy-merge fallback below, which keeps the legacy dir intact.
  //
  // SdFat's directory rename is not power-loss atomic: it creates the new
  // directory entry, then removes the old one (FatFile::rename). Power loss in
  // that window leaves both names aliasing one cluster. Next open still
  // restores: Epub::findCachePath returns the new key, progress.bin already
  // exists there so no re-migration runs, and the shared bytes are valid. The
  // alias is an accepted residual (ADR 2026-12-12 §9): a manual deletion of
  // the stale legacy name on the card could free the shared chain.
  bool canRename = false;
  if (!Storage.exists(plan.newPath.c_str())) {
    canRename = true;
  } else if (destinationHasOnlyThumbnailArtifacts(plan.newPath)) {
    if (Storage.removeDir(plan.newPath.c_str())) {
      LOG_INF(MUTEX_TAG, "Discarded thumbnail-only destination before rename: %s", plan.newPath.c_str());
      canRename = true;
    } else {
      LOG_ERR(MUTEX_TAG, "Could not discard thumbnail-only destination: %s", plan.newPath.c_str());
    }
  }
  bool renamed = false;
  if (canRename) {
    if (Storage.rename(plan.legacyPath.c_str(), plan.newPath.c_str())) {
      renamed = true;
      LOG_INF(MUTEX_TAG, "Migrated legacy cache by rename: %s -> %s", plan.legacyPath.c_str(), plan.newPath.c_str());
    } else {
      LOG_ERR(MUTEX_TAG, "Legacy cache rename failed; falling back to copy: %s -> %s", plan.legacyPath.c_str(),
              plan.newPath.c_str());
    }
  }
  if (!renamed) {
    CopyProgress progress;
    progress.fn = progressFn;
    progress.ctx = progressCtx;
    CopyProgress* progressPtr = nullptr;
    if (progress.fn != nullptr) {
      progressPtr = &progress;
      measureCacheTree(plan.legacyPath, plan.newPath, progress.total);
      progress.report();
    }
    // Caches first, record last. A failure here keeps both trees and still lets
    // the position restore proceed; the legacy dir is never a victim.
    if (!ensureDirectoryExists(plan.newPath) || !copyCacheTree(plan.legacyPath, plan.newPath, progressPtr)) {
      LOG_ERR(MUTEX_TAG, "Legacy cache copy incomplete; restoring position only");
    }
    if (progressPtr != nullptr) progressPtr->report();  // final bytesDone == bytesTotal on success
  }

  xSemaphoreTake(diskMutex_, portMAX_DELAY);
  bool published = false;
  if (renamed) {
    // The rename moved the already-decoded progress.bin into place. Keep it:
    // ProgressFile::writeAtomic is a tmp write + remove/rename, and the legacy
    // dir is gone after the rename, so a power loss in that window would
    // strand the position. Verify the moved bytes in place instead.
    uint8_t verify[progress_record::kSizeGeneration] = {};
    published =
        readExactBytes(MUTEX_TAG, plan.newRecord, verify, plan.size) && memcmp(verify, plan.bytes, plan.size) == 0;
    if (!published) {
      LOG_ERR(MUTEX_TAG, "Moved legacy progress failed verification: %s", plan.newRecord.c_str());
    } else {
      // A leftover staging file from an interrupted earlier save moved with
      // the directory; the canonical record is already live, so drop it.
      Storage.remove((plan.newPath + "/progress.bin.tmp").c_str());
    }
  } else {
    published = ProgressFile::writeAtomic(plan.newPath, plan.bytes, plan.size);
    if (published) {
      uint8_t verify[progress_record::kSizeGeneration] = {};
      published =
          readExactBytes(MUTEX_TAG, plan.newRecord, verify, plan.size) && memcmp(verify, plan.bytes, plan.size) == 0;
      if (!published) {
        LOG_ERR(MUTEX_TAG, "Migrated progress failed verification: %s", plan.newRecord.c_str());
        // Copy path: allow a clean retry on the next open (the legacy dir is
        // intact and still holds the source record).
        Storage.remove(plan.newRecord.c_str());
      }
    }
  }
  xSemaphoreGive(diskMutex_);
  if (!published) {
    LOG_ERR(MUTEX_TAG, "Could not publish legacy progress: %s", plan.newRecord.c_str());
    return false;
  }
  LOG_INF(MUTEX_TAG, "Migrated legacy progress%s: spine=%u page=%u/%u bytes=%u", renamed ? " (renamed)" : "",
          plan.decoded.spineIndex, plan.decoded.pageNumber, plan.decoded.pageCount, static_cast<unsigned>(plan.size));
  return true;
}

#if defined(CROSSPOINT_TTF_READER)
bool ProgressManager::openBookTtf(const char* cachePath, uint16_t& spineIndex, uint16_t& pageNumber,
                                  uint16_t& pageCount, uint32_t& charOffset, uint32_t& generation,
                                  bool& hasGeneration) {
  charOffset = 0;
  generation = 0;
  hasGeneration = false;
  // Base restore first: spine/page/pageCount + legacy-shape degrade.
  uint32_t baseOffset = 0;
  if (!openBook(cachePath, spineIndex, pageNumber, pageCount, baseOffset)) return false;

  // Inspect the on-disk layout for the generation-tagged shape (same mutex
  // discipline as openBook's read).
  xSemaphoreTake(diskMutex_, portMAX_DELAY);
  HalFile f;
  bool gen = false;
  if (Storage.openFileForRead(MUTEX_TAG, std::string(cachePath) + "/progress.bin", f)) {
    const uint64_t fileSize = f.fileSize64();
    uint8_t data[progress_record::kSizeGeneration + 1];
    const size_t bytesToRead = fileSize > progress_record::kSizeGeneration ? progress_record::kSizeGeneration + 1
                                                                           : static_cast<size_t>(fileSize);
    const int n = f.read(data, bytesToRead);
    ProgressRecord rec;
    if (n == static_cast<int>(bytesToRead) &&
        progress_record::decode(data, static_cast<size_t>(n), rec) == progress_record::kSizeGeneration) {
      // Single-snapshot restore: the base triple comes from THIS read, not
      // openBook()'s earlier pass, so an interleaved flush/bypass save can
      // never pair one revision's spine/page with another's char offset.
      charOffset = rec.charOffset;
      generation = rec.generation;
      hasGeneration = true;
      spineIndex = rec.spineIndex;
      pageNumber = rec.pageNumber;
      pageCount = rec.pageCount;
      gen = true;
    }
  }
  xSemaphoreGive(diskMutex_);
#if defined(CROSSPOINT_TTF_READER)
  // Publication failed but the decoded record is still live: its anchor and
  // generation belong to this open, and the classic base pass already seeded
  // the spine/page/count from the same fallback.
  if (!gen && ttfLegacyFallbackApplied_) {
    charOffset = legacyFallback_.visibleTextOffset;
    generation = legacyFallback_.generation;
    hasGeneration = true;
    spineIndex = legacyFallback_.spineIndex;
    pageNumber = legacyFallback_.pageNumber;
    pageCount = legacyFallback_.pageCount;
    gen = true;
  }
#endif
  if (gen) {
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    current_->spineIndex = spineIndex;
    current_->pageNumber = pageNumber;
    current_->pageCount = pageCount;
    current_->hasOffset = false;
    current_->hasGeneration = true;
    current_->generation = generation;
    current_->visibleTextOffset = charOffset;  // char-offset carrier
    *lastFlushed_ = *current_;
    ttfHasFlushed_ = true;
    xSemaphoreGive(stateMutex_);
    LOG_INF(MUTEX_TAG, "TTF progress loaded: spine=%u page=%u charOffset=%u gen=%u", spineIndex, pageNumber, charOffset,
            generation);
  } else {
    LOG_DBG(MUTEX_TAG, "openBookTtf(): legacy-shape record — restores by page hint");
  }
  return true;
}

void ProgressManager::saveTtf(const uint16_t spineIndex, const uint16_t pageNumber, const uint16_t pageCount,
                              const uint32_t charOffset, const uint32_t generation) {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "saveTtf(): DROPPED (state mutex/state null)");
    return;
  }
  const bool lowBat = lowBattery();
  bool due = false;
  bool available = false;
  bool changed = false;
  uint32_t sinceFlushSec = 0;
  bool queued = false;
  {
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    available = bookOpen_ && !closing_;
    if (available) {
      current_->spineIndex = spineIndex;
      current_->pageNumber = pageNumber;
      current_->pageCount = pageCount;
      current_->hasOffset = false;
      current_->hasGeneration = true;
      current_->generation = generation;
      current_->visibleTextOffset = charOffset;  // char-offset carrier

      changed = !(*current_ == *lastFlushed_);
      sinceFlushSec = secsSinceFlush(lastFlushSec_);
      const bool intervalElapsed = sinceFlushSec >= (FLUSH_INTERVAL_MS / 1000);
      // A chapter start always flushes: a crash mid-chapter must resume at
      // the chapter boundary, not the last throttled checkpoint.
      const bool chapterStart = !ttfHasFlushed_ || current_->spineIndex != lastFlushed_->spineIndex;
      due = changed && (intervalElapsed || lowBat || writeQueued_ || chapterStart);
      if (due) writeQueued_ = true;
      queued = writeQueued_;
    }
    xSemaphoreGive(stateMutex_);
  }
  if (!available) {
    LOG_DBG(MUTEX_TAG, "saveTtf(): DROPPED (book closed)");
    return;
  }
  LOG_INF(MUTEX_TAG,
          "saveTtf(): spine=%u page=%u/%u charOffset=%u gen=%u changed=%d sinceFlush=%lus lowbat=%d queued=%d due=%d",
          spineIndex, pageNumber, pageCount, charOffset, generation, changed ? 1 : 0,
          static_cast<unsigned long>(sinceFlushSec), lowBat ? 1 : 0, queued ? 1 : 0, due ? 1 : 0);
  if (due && worker_ != nullptr) {
    xTaskNotifyGive(worker_);
  }
}
#endif

void ProgressManager::save(const uint16_t spineIndex, const uint16_t pageNumber, const uint16_t pageCount,
                           const bool hasOffset, const uint32_t visibleTextOffset) {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "save(): DROPPED (disk mutex/state null)");
    return;
  }
  // Battery and SD I/O stay outside stateMutex_. Only the in-memory record
  // update and flush-gate comparison are protected.
  const bool lowBat = lowBattery();
  bool due = false;
  bool available = false;
  bool changed = false;
  uint32_t sinceFlushSec = 0;
  bool queued = false;
  {
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    available = bookOpen_ && !closing_;
    if (available) {
      current_->spineIndex = spineIndex;
      current_->pageNumber = pageNumber;
      current_->pageCount = pageCount;
      current_->hasOffset = hasOffset;
      current_->visibleTextOffset = visibleTextOffset;
#if defined(CROSSPOINT_TTF_READER)
      // A legacy-shape save (Txt/Xtc readers, bitmap reader) migrates the
      // record back down; the next TTF save rewrites the 16-byte shape.
      current_->hasGeneration = false;
      current_->generation = 0;
#endif

      // Gate (design §4.2): write only when the position changed since the
      // last flush AND the interval elapsed — unless low battery or a write
      // is already owed (§4.5).
      changed = !(*current_ == *lastFlushed_);
      sinceFlushSec = secsSinceFlush(lastFlushSec_);
      const bool intervalElapsed = sinceFlushSec >= (FLUSH_INTERVAL_MS / 1000);
      due = changed && (intervalElapsed || lowBat || writeQueued_);
      if (due) writeQueued_ = true;
      queued = writeQueued_;
    }
    xSemaphoreGive(stateMutex_);
  }
  if (!available) {
    LOG_DBG(MUTEX_TAG, "save(): DROPPED (book closed)");
    return;
  }
  LOG_INF(MUTEX_TAG, "save(): spine=%u page=%u/%u offset=%u changed=%d sinceFlush=%lus lowbat=%d queued=%d due=%d",
          spineIndex, pageNumber, pageCount, visibleTextOffset, changed ? 1 : 0,
          static_cast<unsigned long>(sinceFlushSec), lowBat ? 1 : 0, queued ? 1 : 0, due ? 1 : 0);
  if (due && worker_ != nullptr) {
    // Wake the worker now: it performs the write on core 0, off the reader
    // task. The notification is consumed together with writeQueued_.
    xTaskNotifyGive(worker_);
  }
}

bool ProgressManager::saveNow(const char* cachePath, const uint16_t spineIndex, const uint16_t pageNumber,
                              const uint16_t pageCount, const bool hasOffset, const uint32_t visibleTextOffset) {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "saveNow(): unavailable (disk mutex/state null)");
    return false;
  }
  Record rec;
  rec.spineIndex = spineIndex;
  rec.pageNumber = pageNumber;
  rec.pageCount = pageCount;
  rec.hasOffset = hasOffset;
  rec.visibleTextOffset = visibleTextOffset;
  const bool ok = saveNowRecord(cachePath, rec);
  return ok;
}

#if defined(CROSSPOINT_TTF_READER)
bool ProgressManager::saveNowTtf(const char* cachePath, const uint16_t spineIndex, const uint16_t pageNumber,
                                 const uint16_t pageCount, const uint32_t charOffset, const uint32_t generation) {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "saveNowTtf(): unavailable (disk mutex/state null)");
    return false;
  }
  LOG_DBG(MUTEX_TAG, "saveNowTtf(): spine=%u page=%u/%u charOffset=%u gen=%u", spineIndex, pageNumber, pageCount,
          charOffset, generation);
  Record rec;
  rec.spineIndex = spineIndex;
  rec.pageNumber = pageNumber;
  rec.pageCount = pageCount;
  rec.hasOffset = false;
  rec.hasGeneration = true;
  rec.generation = generation;
  rec.visibleTextOffset = charOffset;
  return saveNowRecord(cachePath, rec);
}
#endif

// Shared body of the synchronous bypass saves (legacy + TTF record shapes).
bool ProgressManager::saveNowRecord(const char* cachePath, const Record& rec) {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "saveNow(): unavailable (disk mutex/state null)");
    return false;
  }
  if (shouldKeepUnreadableFallback(rec.spineIndex, rec.pageNumber, cachePath)) {
    LOG_ERR(MUTEX_TAG, "Saved position could not be read; keeping it");
    return true;
  }
  // Bypass saves (KOReader sync, cache-clear backup, footnote origin) are
  // authoritative: commitRecord adopts the record as the live mirror when it
  // differs from current_, so a worker or closeBook() flush cannot overwrite
  // the just-saved record with a different snapshot (Copilot, PR #112).
  return commitRecord(cachePath, rec, /*adopt=*/true);
}

void ProgressManager::closeBook() {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "closeBook(): unavailable (disk mutex/state null)");
    return;
  }
  LOG_DBG(MUTEX_TAG, "closeBook(): flushing pending progress");
  // Mark the session closing before the flush: save()/saveTtf() from the
  // render task can still run while this task closes the book — without the
  // flag a late save would update current_ after the flush snapshot and its
  // record would be silently discarded by the reset below.
  xSemaphoreTake(stateMutex_, portMAX_DELAY);
  closing_ = true;
  xSemaphoreGive(stateMutex_);
  const bool flushed = flushChanged();
  // Session state changes hold diskMutex_ too: a worker mid-commitRecord
  // (which validates the session under the same lock before its disk write)
  // can never land a stale record after this reset.
  xSemaphoreTake(diskMutex_, portMAX_DELAY);
  xSemaphoreTake(stateMutex_, portMAX_DELAY);
  if (flushed) {
    *current_ = ProgressManager::Record{};
    *lastFlushed_ = ProgressManager::Record{};
    ttfHasFlushed_ = false;
    cachePath_[0] = '\0';
    bookOpen_ = false;
    writeQueued_ = false;
  } else {
    // The flush reported an uncommitted record (CodeRabbit, PR #112):
    // preserve the owed state so a later flushNow() (enterPowerOff) can
    // retry the write if the SD error was transient. The next openBook()
    // resets this state either way; clearing it here would silently lose
    // the newest position.
    LOG_ERR(MUTEX_TAG, "closeBook(): flush failed — progress state preserved for retry");
  }
  xSemaphoreGive(stateMutex_);
  xSemaphoreGive(diskMutex_);
  LOG_DBG(MUTEX_TAG, "Book closed, progress state reset");
}

bool ProgressManager::flushNow() {
  if (diskMutex_ == nullptr || current_ == nullptr) {
    LOG_DBG(MUTEX_TAG, "flushNow(): unavailable (disk mutex/state null)");
    return true;
  }
  LOG_DBG(MUTEX_TAG, "flushNow(): forcing flush");
  return flushChanged();
}

bool ProgressManager::flushChanged() {
  // Bounded repair loop: a save() racing the write leaves newer state owed
  // and the file momentarily behind the mirror — rewrite it immediately
  // instead of waiting for the next interval gate (Copilot, PR #112).
  for (int attempt = 0; attempt < kMaxFlushAttempts; ++attempt) {
    Record snapshot = {};
    char cachePath[sizeof(cachePath_)] = {};
    uint32_t sinceFlushSec = 0;
    uint32_t generation = 0;
    bool hasWork = false;
    {
      xSemaphoreTake(stateMutex_, portMAX_DELAY);
      if (!bookOpen_ || cachePath_[0] == '\0') {
        writeQueued_ = false;
      } else if (*current_ == *lastFlushed_) {
        writeQueued_ = false;
      } else {
        snapshot = *current_;
        memcpy(cachePath, cachePath_, sizeof(cachePath));
        generation = bookGeneration_;
        sinceFlushSec = secsSinceFlush(lastFlushSec_);
        hasWork = true;
      }
      xSemaphoreGive(stateMutex_);
    }
    if (!hasWork) {
      LOG_DBG(MUTEX_TAG, "flushChanged(): nothing to flush");
      return true;  // nothing to do
    }

    LOG_INF(MUTEX_TAG, "flushChanged(): flushing spine=%u page=%u/%u sinceFlush=%lus", snapshot.spineIndex,
            snapshot.pageNumber, snapshot.pageCount, static_cast<unsigned long>(sinceFlushSec));
    const bool ok = commitRecord(cachePath, snapshot, /*adopt=*/false, generation);
    if (!ok) {
      // Transient SD failures retry within the bounded loop (CodeRabbit,
      // PR #112): writeQueued_ stays set either way, and the exit check
      // below reports failure while the record remains uncommitted.
      LOG_ERR(MUTEX_TAG, "Progress save FAILED: spine=%u page=%u/%u (attempt %d)", snapshot.spineIndex,
              snapshot.pageNumber, snapshot.pageCount, attempt + 1);
      continue;
    }
    bool caughtUp = false;
    {
      xSemaphoreTake(stateMutex_, portMAX_DELAY);
      caughtUp = !bookOpen_ || *current_ == *lastFlushed_;
      xSemaphoreGive(stateMutex_);
    }
    if (caughtUp) {
      LOG_INF(MUTEX_TAG, "Progress saved: spine=%u page=%u/%u", snapshot.spineIndex, snapshot.pageNumber,
              snapshot.pageCount);
      return true;
    }
    // A save raced the write: loop to repair the file with the newest state
    // before declaring the flush complete.
  }
  // Exit state decides the verdict (CodeRabbit, PR #112): false while the
  // newest record is still owed (persistent write failure, or retry budget
  // exhausted with newer state queued). Callers closeBook()/flushNow() treat
  // false as "not committed" instead of assuming success.
  bool caughtUp = false;
  {
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    caughtUp = !bookOpen_ || *current_ == *lastFlushed_;
    xSemaphoreGive(stateMutex_);
  }
  if (caughtUp) {
    LOG_INF(MUTEX_TAG, "flushChanged(): newer state remains queued (converged)");
    return true;
  }
  LOG_INF(MUTEX_TAG, "flushChanged(): record remains uncommitted");
  return false;
}

bool ProgressManager::commitRecord(const char* cachePath, const Record& rec, const bool adopt,
                                   const uint32_t generation) {
  // Lock order diskMutex_ → stateMutex_ (no path holds stateMutex_ across a
  // diskMutex_ acquire, so no inversion). Holding diskMutex_ across the
  // baseline commit makes "disk write + memory baseline" indivisible: two
  // concurrent writers finish in a total order, and disk + memory end up
  // describing the same record.
  xSemaphoreTake(diskMutex_, portMAX_DELAY);
  // Session check BEFORE the disk write (Copilot, PR #113): a worker that
  // snapshotted before closeBook() must not land a stale record on a file a
  // reopened book may be about to read. Only the deferred flush path is
  // validated — adopt=true bypass saves are synchronous and authoritative by
  // contract, and may legitimately target a different book (KOReader sync of
  // the previous book while reading). closeBook()/openBook() mutate session
  // state under diskMutex_ too, so the verdict cannot go stale between here
  // and the write.
  if (!adopt) {
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    const bool active =
        bookOpen_ && strcmp(cachePath_, cachePath) == 0 && (generation == 0 || bookGeneration_ == generation);
    xSemaphoreGive(stateMutex_);
    if (!active) {
      xSemaphoreGive(diskMutex_);
      LOG_DBG(MUTEX_TAG, "commitRecord(): session ended — dropping stale snapshot");
      return true;  // nothing owed to the closed session
    }
    if (shouldKeepUnreadableFallback(rec.spineIndex, rec.pageNumber, cachePath)) {
      // Preserve an existing unreadable progress.bin until the reader moves
      // off its fallback page. Settle the in-memory baseline so flushChanged
      // reports success, but leave the latch armed until a real write lands.
      LOG_ERR(MUTEX_TAG, "Saved position could not be read; keeping it");
      xSemaphoreTake(stateMutex_, portMAX_DELAY);
      if (bookOpen_ && strcmp(cachePath_, cachePath) == 0) {
        *lastFlushed_ = rec;
        lastFlushSec_ = static_cast<uint32_t>(millis() / 1000);
        writeQueued_ = false;
      }
      xSemaphoreGive(stateMutex_);
      xSemaphoreGive(diskMutex_);
      return true;
    }
  }
  const bool ok = saveRecord(cachePath, rec);
  if (ok) {
    xSemaphoreTake(stateMutex_, portMAX_DELAY);
    const bool sameBook = bookOpen_ && strcmp(cachePath_, cachePath) == 0;
    if (sameBook) {
      fallbackArmed_ = false;
      if (*current_ == rec) {
        *lastFlushed_ = rec;
        ttfHasFlushed_ = true;
        lastFlushSec_ = static_cast<uint32_t>(millis() / 1000);
        writeQueued_ = false;
      } else if (adopt) {
        // Authoritative bypass save: adopt the record as the live mirror so a
        // later flush cannot overwrite the just-written file with an older
        // position (KOReader sync / cache-clear guarantee).
        *current_ = rec;
        *lastFlushed_ = rec;
        ttfHasFlushed_ = true;
        lastFlushSec_ = static_cast<uint32_t>(millis() / 1000);
        writeQueued_ = false;
      } else {
        // Stale worker snapshot: a newer save raced the write. Keep the newer
        // state owed; flushChanged()'s repair loop writes it immediately.
        writeQueued_ = true;
      }
    }
    xSemaphoreGive(stateMutex_);
  }
  xSemaphoreGive(diskMutex_);
  return ok;
}

bool ProgressManager::saveRecordLocked(const char* cachePath, const Record& rec) {
  xSemaphoreTake(diskMutex_, portMAX_DELAY);
  const bool ok = saveRecord(cachePath, rec);
  xSemaphoreGive(diskMutex_);
  return ok;
}

// Gate semantics (design §4.5): below LOW_BATTERY_PERCENT, gauge HEALTHY,
// NOT charging — charging means external power, so there is nothing to
// protect. Pure HAL reads (the singleton's own cached values): static,
// no member state touched.
bool ProgressManager::lowBattery() {
  if (powerManager.isBatteryCharging()) return false;
  if (powerManager.getBatteryHealthState() != HalPowerManager::BatteryHealthState::HEALTHY) return false;
  return powerManager.getBatteryPercentage() < LOW_BATTERY_PERCENT;
}

size_t ProgressManager::load(const char* cachePath, uint16_t& spineIndex, uint16_t& pageNumber, uint16_t& pageCount,
                             uint32_t& visibleTextOffset) {
  HalFile f;
  if (!Storage.openFileForRead(MUTEX_TAG, std::string(cachePath) + "/progress.bin", f)) {
    LOG_DBG(MUTEX_TAG, "load(): no progress.bin at %s", cachePath);
    return 0;
  }
  const uint64_t fileSize = f.fileSize64();
  if (fileSize < progress_record::kSizeBase) {
    LOG_DBG(MUTEX_TAG, "load(): progress record too short (%llu bytes)", static_cast<unsigned long long>(fileSize));
    return 0;
  }
  uint8_t data[progress_record::kSizeGeneration + 1];
  const size_t bytesToRead = fileSize > progress_record::kSizeGeneration ? progress_record::kSizeGeneration + 1
                                                                         : static_cast<size_t>(fileSize);
  const int n = f.read(data, bytesToRead);
  ProgressRecord rec;
  const size_t size =
      n == static_cast<int>(bytesToRead) ? progress_record::decode(data, static_cast<size_t>(n), rec) : 0;
  if (size == 0) {
    LOG_DBG(MUTEX_TAG, "load(): malformed record (read=%d)", n);
    return 0;  // missing / garbage / short record
  }
  // A 16-byte TTF record read through the legacy path keeps only the base
  // triple (hasOffset false): charOffset is NOT a visible text offset.
  spineIndex = rec.spineIndex;
  pageNumber = rec.pageNumber;
  pageCount = rec.pageCount;
  visibleTextOffset = rec.visibleTextOffset;
  return size;
}

bool ProgressManager::saveRecord(const char* cachePath, const Record& rec) {
  uint8_t data[progress_record::kSizeGeneration];
  const size_t dataSize = progress_record::encode(rec.hasOffset,
#if defined(CROSSPOINT_TTF_READER)
                                                  rec.hasGeneration,
#else
                                                  false,
#endif
                                                  rec.spineIndex, rec.pageNumber, rec.pageCount, rec.visibleTextOffset,
                                                  rec.visibleTextOffset,
#if defined(CROSSPOINT_TTF_READER)
                                                  rec.generation,
#else
                                                  0,
#endif
                                                  data, sizeof(data));
  if (dataSize == 0) {
    return false;
  }
  if (!ProgressFile::writeAtomic(cachePath, data, dataSize)) {
    return false;
  }
  LOG_DBG(MUTEX_TAG, "Record written: spine=%u offset=%u page=%u", rec.spineIndex, rec.visibleTextOffset,
          rec.pageNumber);
  return true;
}