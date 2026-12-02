#pragma once

// CoverCacheRegenWorker — one-shot, reader-owned regeneration of the
// combined home-cover cache. The home render path only shows the old cache;
// this low-priority worker does the metadata load and cover decode after the
// book is open, then records the produced template. The owning activity
// publishes it to RecentBooksStore on the main task after a successful join.
// PSRAM boards only; other targets use the inert stub below.

#include <cstddef>

#if defined(BOARD_HAS_PSRAM)

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

class CoverCacheRegenWorker {
 public:
  // Main-thread snapshot; no pointers into the activity or its Epub.
  struct BeginContext {
    static constexpr size_t kPathCap = 256;
    char epubPath[kPathCap] = {};
    int thumbHeight = 0;
    bool cropped = false;
  };

  // The owner must call cancel() before destruction. If cancel() reports a
  // wedged join, release ownership without destroying: the task still holds
  // this object's state (the FibpPrefetchWorker leak-beats-UAF contract).
  bool begin(const BeginContext& ctx);
  bool cancel();
  bool active() const { return running_.load(std::memory_order_acquire); }

  // Valid only after cancel() reported a successful join; the semaphore
  // handoff publishes the worker's write before the owner reads it.
  const char* bookPath() const { return epubPath_; }
  const char* producedTemplate() const { return producedTemplate_; }

  static constexpr uint32_t kStackBytes = 24 * 1024;

 private:
  static void taskTrampoline(void* arg);
  void run();

  static constexpr UBaseType_t kPriority = 1;
  static constexpr BaseType_t kCore = 0;  // the render loop runs on core 1
  static constexpr uint32_t kJoinTimeoutMs = 2000;

  char epubPath_[BeginContext::kPathCap] = {};
  char producedTemplate_[BeginContext::kPathCap] = {};
  int thumbHeight_ = 0;
  bool cropped_ = false;
  std::atomic<bool> cancel_{false};
  std::atomic<bool> running_{false};
  SemaphoreHandle_t exitedSem_ = nullptr;
  TaskHandle_t task_ = nullptr;
};

#else  // BOARD_HAS_PSRAM

class CoverCacheRegenWorker {
 public:
  struct BeginContext {
    static constexpr size_t kPathCap = 256;
    char epubPath[kPathCap] = {};
    int thumbHeight = 0;
    bool cropped = false;
  };
  // No task exists on PSRAM-less targets; the flag stays false and keeps
  // these queries instance-bound (same liveness contract as the real worker).
  bool begin(const BeginContext&) {
    running_ = false;
    return false;
  }
  bool cancel() {
    running_ = false;
    return true;
  }
  bool active() const { return running_; }
  static const char* bookPath() { return ""; }
  static const char* producedTemplate() { return ""; }

 private:
  bool running_ = false;
};

#endif  // BOARD_HAS_PSRAM
