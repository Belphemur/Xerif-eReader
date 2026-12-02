#include "CoverCacheRegenWorker.h"

#if defined(BOARD_HAS_PSRAM)

#include <CoverCache.h>
#include <Epub.h>
#include <Logging.h>
#include <Memory.h>
#include <Txt.h>

#include <cstdio>

#include "RecentBooksStore.h"

namespace {

void publishTemplate(const char* path, const std::string& produced, const std::string& titleFallback,
                     const std::string& authorFallback) {
  if (produced.empty()) return;
  for (const auto& book : RECENT_BOOKS.getBooks()) {
    if (book.path != path) continue;
    if (book.coverBmpPath == produced) return;  // no write churn on an unchanged template
    RECENT_BOOKS.updateBook(path, titleFallback.empty() ? book.title : titleFallback,
                            authorFallback.empty() ? book.author : authorFallback, produced);
    return;
  }
}

}  // namespace

bool CoverCacheRegenWorker::begin(const BeginContext& ctx) {
  if (task_ != nullptr) return false;
  snprintf(epubPath_, sizeof(epubPath_), "%s", ctx.epubPath);
  thumbHeight_ = ctx.thumbHeight;
  cropped_ = ctx.cropped;
  cancel_.store(false, std::memory_order_release);
  running_.store(true, std::memory_order_release);
  exitedSem_ = xSemaphoreCreateBinary();
  if (exitedSem_ == nullptr) {
    running_.store(false, std::memory_order_release);
    LOG_ERR("CVREG", "Semaphore alloc failed — cover regeneration disabled");
    return false;
  }
  if (xTaskCreatePinnedToCore(taskTrampoline, "covregen", kStackBytes, this, kPriority, &task_, kCore) != pdPASS) {
    vSemaphoreDelete(exitedSem_);
    exitedSem_ = nullptr;
    task_ = nullptr;
    running_.store(false, std::memory_order_release);
    LOG_ERR("CVREG", "Task alloc failed (%u B) — cover regeneration disabled", static_cast<unsigned>(kStackBytes));
    return false;
  }
  return true;
}

bool CoverCacheRegenWorker::cancel() {
  if (task_ == nullptr) {
    if (exitedSem_ != nullptr) {
      vSemaphoreDelete(exitedSem_);
      exitedSem_ = nullptr;
    }
    return true;
  }
  cancel_.store(true, std::memory_order_release);
  if (xSemaphoreTake(exitedSem_, pdMS_TO_TICKS(kJoinTimeoutMs)) != pdTRUE) {
    // The task still owns this object's state: caller must release, not destroy.
    return false;
  }
  task_ = nullptr;
  vSemaphoreDelete(exitedSem_);
  exitedSem_ = nullptr;
  return true;
}

void CoverCacheRegenWorker::taskTrampoline(void* arg) { static_cast<CoverCacheRegenWorker*>(arg)->run(); }

void CoverCacheRegenWorker::run() {
  if (!Txt::isTxtOrMd(epubPath_) && thumbHeight_ > 0 && !cancel_.load(std::memory_order_acquire)) {
    auto epub = makeUniqueNoThrow<Epub>(epubPath_, "/.crosspoint");
    if (epub) {
      epub->setupCacheDir();
      const std::string cachePath = epub->getCoverCachePath(thumbHeight_, cropped_);
      if (!imagebake::coverBitmapIsValid(cachePath.c_str(), thumbHeight_, imagebake::CoverSection::Thumb)) {
        imagebake::discardInvalidCoverCache(cachePath.c_str(), thumbHeight_, imagebake::CoverSection::Thumb);
        if (epub->load(/*buildIfMissing=*/false, /*skipLoadingCss=*/true) &&
            !cancel_.load(std::memory_order_acquire)) {
          bool ok = epub->generateCoverCache(thumbHeight_, cropped_);
          if (!ok && !cancel_.load(std::memory_order_acquire)) {
            ok = epub->generateThumbBmpFromSource(thumbHeight_, cropped_);
          }
          if (ok && !cancel_.load(std::memory_order_acquire)) {
            publishTemplate(epubPath_.c_str(), epub->lastThumbTemplate(), epub->getTitle(), epub->getAuthor());
          }
        }
      }
    } else {
      LOG_ERR("CVREG", "OOM: EPUB cover regeneration object");
    }
  }

  running_.store(false, std::memory_order_release);
  if (exitedSem_ != nullptr) xSemaphoreGive(exitedSem_);
  vTaskDelete(nullptr);
}

#endif  // BOARD_HAS_PSRAM
