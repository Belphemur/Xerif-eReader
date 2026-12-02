#pragma once

// CoverCacheRegenWorker — one-shot, reader-owned regeneration of the
// combined home-cover cache. The home render path only shows the old cache;
// this low-priority worker does the metadata load and cover decode after the
// book is open, then publishes the produced template to RecentBooksStore so
// the next home render picks it up. PSRAM boards only; other targets use the
// inert stub below.

#include <cstddef>

#if defined(BOARD_HAS_PSRAM)

#include <FreeRTOS.h>
#include <semphr.h>
#include <task.h>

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

  static constexpr uint32_t kStackBytes = 24 * 1024;

 private:
  static void taskTrampoline(void* arg);
  void run();

  static constexpr UBaseType_t kPriority = 1;
  static constexpr BaseType_t kCore = 0;  // the render loop runs on core 1
  static constexpr uint32_t kJoinTimeoutMs = 2000;

  char epubPath_[BeginContext::kPathCap] = {};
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
  bool begin(const BeginContext&) { return false; }
  bool cancel() { return true; }
  bool active() const { return false; }
};

#endif  // BOARD_HAS_PSRAM
