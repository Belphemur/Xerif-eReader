#pragma once

// FibpPrefetchWorker — background chapter-index (FIBP) prefetch for the
// native-TTF reader. On S3-class builds (PSRAM + FreeType backend) it runs a
// low-priority worker task pinned to core 0 that lays out spine chapters
// ahead of the reader and commits their FIBP files to SD, so chapter entry
// hits the cache instead of the blocking "Indexing" popup. Everywhere else
// (single-core, PSRAM-less, stb rollback) the class compiles to an inert
// stub and the synchronous rebuild path is unchanged.
//
// Threading model (R2, FreeType's documented rules):
//   - FtFont face CREATE/DESTROY happens on the MAIN thread only (begin /
//     cancel), on the same thread as BookFontLoader's own face churn — the
//     documented "face creation/destruction from one thread at a time" rule
//     is satisfied without an extra lock.
//   - The worker thread only calls per-face metrics/load APIs
//     (FT_Load_Glyph and siblings), which FreeType documents as thread-safe
//     as long as each FT_Face is used by one thread at a time.
//   - All SD access goes through the runtime's adapters (HalFile /
//     storageMutex); no mutex is held across a layout step.
//   - ChapterLayout is instance-scoped (re-entrant), so the reader may keep
//     building on core 1 while the worker lays out on core 0.

#if defined(CROSSPOINT_TTF_READER)

#include <ContentProtection.h>
#include <esp_heap_caps.h>
#include <layout/ChapterLayout.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>

#include "FibpPrefetchPolicy.h"

#if defined(BOARD_HAS_PSRAM) && defined(CROSSPOINT_FONT_BACKEND_FT) && CROSSPOINT_FONT_BACKEND_FT
#define FIBP_WORKER_ENABLED 1
#else
#define FIBP_WORKER_ENABLED 0
#endif

#if FIBP_WORKER_ENABLED
#include <BookFontLoader.h>
#include <FreeRTOS.h>
#include <Memory.h>
#include <esp_heap_caps.h>
#include <semphr.h>
#include <task.h>

#include "TtfBookRuntime.h"
#endif

namespace freeink {
namespace book {

class FibpPrefetchWorker {
 public:
  // Main-thread snapshot handed to begin(). `layout`'s pointer fields
  // (font/language/stylesheet/hyphenator) are IGNORED — the worker re-binds
  // them to its own face chain and language buffer (R2: never the render
  // path's faces).
  struct BeginContext {
    static constexpr size_t kEpubPathCap = 256;
    static constexpr size_t kCacheDirCap = 192;
    static constexpr size_t kFamilyCap = 48;
    static constexpr size_t kLanguageCap = 16;
    char epubPath[kEpubPathCap] = {};
    char cacheDir[kCacheDirCap] = {};
    char familyName[kFamilyCap] = {};
    // Non-owning callback pointers need a matching owner: the worker keeps
    // this shared_ptr so a wedged/leaked task cannot outlive the decryptor.
    std::shared_ptr<freeink::content::ContentDecryptor> decryptor;
    uint16_t spineCount = 0;
    uint32_t generation = 0;
    LayoutParams layout{};  // scalar fields only; pointers re-bound
  };

#if FIBP_WORKER_ENABLED
  // NO destructor: the owner must call cancel() first. When cancel() returns
  // false (wedged join) the owner releases ownership without destroying —
  // member destruction cannot honor that conditional-leak contract.

  // Main thread. Builds the worker's own face chain from the selected
  // family (reading the same font bytes) and spawns the worker task.
  // Returns false (worker inert, sync path unchanged) when the family is
  // unknown, a face fails, or the task cannot start.
  bool begin(const BeginContext& ctx);
  // Main thread. Reports the reader's current position (0-based page inside
  // the spine, pageCount total pages of that chapter). The WORKER applies
  // the 15%-remaining policy (fibp::shouldPrefetchNext): the next chapter is
  // enqueued only when the position crosses the threshold — page turns
  // inside the same spine store the position but never rebuild the queue.
  // `lengthFinal` is false while a build still owns the chapter, so a
  // growing page watermark is never mistaken for a short chapter.
  void notifyChapterProgress(uint16_t spine, uint16_t page, uint16_t pageCount, bool lengthFinal = true);
  // Main thread. Settings/geometry changed: the worker aborts any in-flight
  // session at the next chunk boundary and re-seeds the queue under the new
  // generation (scalar params are swapped under paramsMux_).
  // Respawns the task when it had already finished ("fully indexed").
  void notifyGeneration(uint32_t generation, const LayoutParams& pods);
  // Main thread. Marks the one-shot task stack as reserved (see the
  // taskStack_ members) WITHOUT spawning. Called by the reader at reader
  // entry, before the EPUB open loads the ZIP index cache — that cache can
  // leave no contiguous 32 KB DRAM block for the first spawn (2nd soak,
  // build 0e652a97). Idempotent; returns false once the reserve failed, and
  // the reserve is NOT retried later (prefetch stays disabled for the
  // session, same failure shape as a failed first spawn). The StaticTask_t
  // TCB needs no allocation: it is the DRAM-resident member taskTcb_,
  // pinned by the static_assert below.
  bool reserveStack();
  // Main thread. Spawns the worker task when it is not running (initial
  // spawn and self-exit respawns — the capped window makes the task exit
  // after each window drains, so chapter entries must respawn it). Returns
  // true when a task is (or already was) running.
  bool ensureTask();
  // Main thread. Soak addendum: the reader hands a PARTIAL current chapter
  // to the worker so it finishes off-task while the reader paints its target
  // page from the partial immediately. Idempotent; the run loop claims it at
  // the next pass boundary. Cleared by the worker after it builds (or finds
  // the cache already complete) and invalidated on cancel().
  void requestResumeClaim(uint16_t spine) { resumeSpine_.store(spine, std::memory_order_release); }
  // Main thread. Stops the task (bounded join) and frees the worker's
  // faces, bytes, and runtime. Returns false when the join times out: the
  // caller must then RELEASE ownership without destroying the object (its
  // state is still touched by the wedged task — leak beats use-after-free).
  bool cancel();
  // True while the worker task is alive (spawning → joined).
  bool active() const { return running_.load(std::memory_order_acquire); }
  // True while the worker is actually laying out a spine (not alive-but-idle):
  // false while parked in a bounded wait (heap floor / params publish). The
  // reader's preventAutoSleep() uses this instead of active() so a parked
  // worker never latches the CPU-governor signal.
  bool progressing() const {
    return running_.load(std::memory_order_acquire) && building_.load(std::memory_order_acquire) != fibp::kNoChapter &&
           !parked_.load(std::memory_order_acquire);
  }
  // Spine the task is currently laying out (fibp::kNoChapter when idle) —
  // the reader defers its own build of that chapter to the worker.
  uint16_t buildingSpine() const { return building_.load(std::memory_order_acquire); }
  // Pages the current build session has laid out (0 when none) — the
  // reader's estimate refines with this while a resume claim is in flight.
  uint16_t buildingProgressPages() const { return progressPages_.load(std::memory_order_acquire); }

  // R1 stack budget: 32KB DRAM start (Adobe CFF frames are deep even for
  // advance-only loads). 24KB overflowed on device: a long 93-page spine
  // measured HWM 1792B — below the 8KB floor this telemetry is gated on.
  // Validated via the per-spine HWM telemetry.
  static constexpr size_t kStackBytes = 32 * 1024;
  // Heap floors mirrored from the reader's background build gate (R1 DRAM
  // budget): the worker waits instead of indexing below these.
  static constexpr size_t kMinFreeHeap = 32 * 1024;
  static constexpr size_t kMinMaxAllocHeap = 16 * 1024;
  // Bounded non-progress waits (docs/design/2026-12-14-auto-sleep-timeout-latch.md §5):
  // a worker parked on the heap floor self-exits after 5 s so a later trigger
  // can respawn it; a missed params publish is abandoned after 500 ms.
  static constexpr uint32_t kHeapFloorMaxWaitMs = 5000;
  static constexpr uint32_t kParamsPublishMaxWaitMs = 500;
  // Short bounded mutex take for the timeout-exit verification (the wait
  // budget is already spent; this only closes the race with a publish landing
  // between the last check and the timeout latch).
  static constexpr uint32_t kParamsPublishVerifyMs = 20;

 private:
  static void taskTrampoline(void* arg);
  void run();  // worker task context (self-deletes when done)
  bool buildFaces();
  void teardownFaces();
  void copyScalarParams(const LayoutParams& from);
  // True when a complete or partial cache for spine+generation exists on
  // SD (the reader serves those; a rename over an open reader cache is
  // avoided by never rebuilding existing files).
  bool spineHasCache(uint16_t spine, uint32_t generation);
  // Runs one spine's build session to completion (or the next cancel /
  // generation change). Returns the run outcome.
  ChapterRun buildSpine(uint16_t spine, uint32_t generation);
  // Outcome of the params-publish wait (docs/design/2026-12-14-auto-sleep-timeout-latch.md
  // §4.B): Published — paramGen_ reached the generation, the caller may build;
  // Abandoned — cancel or a generation bump ended the pass (the run loop's
  // existing continue/claim-release rule applies); TimedOut — the publish
  // never landed within kParamsPublishMaxWaitMs (mutex take included in the
  // budget), so the pass is abandoned without retrying and the worker exits
  // until a later notifyGeneration publishes successfully and re-arms it.
  enum class ParamsWait : uint8_t { Published, Abandoned, TimedOut };
  // Waits until paramGen_ (read under paramsMux_) reaches `gen` —
  // notifyGeneration stores gen_ before the params swap, so a build without
  // this wait snapshots stale scalars and buildSpine's last-line guard rejects
  // them as Cancelled. Bounded by kParamsPublishMaxWaitMs.
  ParamsWait waitForParamsPublished(uint32_t gen);
  // Replans the queue from the current notified spine (capped window) and
  // returns the spine snapshot the plan was built from — callers must use it
  // for their notified-spine change detection so plan and comparison share
  // one read.
  uint16_t replan(uint32_t generation);
  // static-spawn helper (dram-x3 Finding 1): spawns the worker task on the
  // reserved stack. Before spawning it re-checks the reap state NON-
  // BLOCKINGLY: a self-deleted previous static task stays linked on
  // xTasksWaitingTermination until the idle task unlinks it, and reusing the
  // buffers too early would corrupt the new task (the exitedSem_ join alone
  // does not exclude that). When the name still shows up, ReapBlocked leaves
  // the exit token back on exitedSem_ so the next trigger retries the same
  // probe instead of blocking the render path (CodeRabbit: a timed-out
  // worker must not cost 50 ms per render — the bounded reap wait lives only
  // in cancel(), off the render path). Spawn failure keeps today's
  // delete-sem invariant.
  enum class SpawnResult : uint8_t { Started, Failed, ReapBlocked };
  SpawnResult spawnTask();
  static bool yieldHook(void* ctx, uint16_t pagesBuilt);

  static constexpr UBaseType_t kPriority = 1;
  static constexpr BaseType_t kCore = 0;         // the loop task (all rendering) runs on core 1
  static constexpr uint32_t kPageDelayMs = 1;    // R4: vTaskDelay(1+) between pages
  static constexpr uint32_t kSpineDelayMs = 30;  // R4: 20-50ms between spines
  static constexpr uint32_t kHeapWaitMs = 250;
  static constexpr uint32_t kJoinTimeoutMs = 3000;
  // Soak addendum: indexing progress is LOG_INF every N pages (first and
  // last page always log) so a stuck build is diagnosable at any LOG_LEVEL.
  static constexpr uint16_t kIndexingProgressLogEveryPages = 10;

  std::atomic<bool> cancel_{false};
  std::atomic<bool> running_{false};
  std::atomic<uint32_t> gen_{0};
  std::atomic<uint16_t> notifiedSpine_{fibp::kNoChapter};
  std::atomic<uint16_t> lastPrefetchFiredSpine_{fibp::kNoChapter};  // spawn dedup (notifyChapterProgress)
  std::atomic<uint16_t> building_{fibp::kNoChapter};                // spine the task is laying out
  std::atomic<bool> parked_{false};                                 // inside a bounded non-progress wait
  // Set by run() when the 5 s heap-floor wait expired and the task is about
  // to self-exit; ensureTask() defers respawns while it holds until the heap
  // floor clears (no task churn while memory stays low). Cleared on spawn and
  // in cancel()/begin().
  std::atomic<bool> heapParked_{false};
  // Set when a params publish timed out (notifyGeneration could not take
  // paramsMux_, or the worker's wait expired): ensureTask() refuses respawns
  // until a successful publish clears it — a worker under a stale paramGen_
  // can only time out again. Cleared by a successful notifyGeneration publish,
  // begin() and cancel().
  std::atomic<bool> publishStale_{false};
  // Set by the worker once waitForParamsPublished() decides TimedOut (before
  // its final verification), cleared when that verification still sees the
  // publish landed, on exit, begin() and cancel(). While it holds the task is
  // committed to exit without replanning: notifyGeneration() treats a publish
  // as re-arm-worthy even with running_=true, and ensureTask() refuses to
  // report "running" (so a trigger is not deduped away for an exiting task).
  std::atomic<bool> timeoutExit_{false};
  std::atomic<uint16_t> resumeSpine_{fibp::kNoChapter};  // reader-requested partial resume claim
  SemaphoreHandle_t exitedSem_ = nullptr;                // worker gives before self-delete
  SemaphoreHandle_t paramsMux_ = nullptr;                // guards params_ scalar swaps
  TaskHandle_t task_ = nullptr;

  // Session-persistent static task storage (dram-x3 Finding 1): the worker
  // self-exits per one-spine plan, and respawning a dynamically-created task
  // frees its 32 KB stack right where fractional DRAM blocks (image pages)
  // pinch the hole — after a few cycles MaxAlloc settles below the spawn
  // requirement and prefetch dies for the session. Allocating the stack once
  // and reusing it with a static TCB removes the create/destroy churn: a
  // respawn can never fail on fragmentation because its required block is
  // never returned to the heap. 32.8 KB DRAM is then held for the whole
  // session — acceptable while reading, where no other subsystem requests
  // >32 KB DRAM (inflate/TTF-scratch/image decode go to PSRAM).
  //
  // Stack and TCB must stay DRAM-internal (a task stack in PSRAM would fault
  // the windowed ABI once the cache flips); heap_caps_aligned_alloc with
  // FreeRTOS' portBYTE_ALIGNMENT satisfies the kernel's stack-alignment
  // assert. Reuse is legal only after the previous task is fully deleted:
  // ensureTask() reuses them behind the exitedSem_ join plus a bounded wait
  // for the idle task's unlink of the self-deleted task.
  uint8_t* taskStack_ = nullptr;  // one-shot kStackBytes DRAM block, freed in cancel()
  StaticTask_t taskTcb_ = {};     // static TCB, part of this (DRAM-resident) object
  // Set by reserveStack() and cleared again in cancel() (the session
  // boundary). While set, spawnTask() never allocates: a failed reader-entry
  // reserve keeps prefetch disabled for the session (no spawn-time retry),
  // and a successful one makes the spawn-path allocation dead code.
  bool stackReserveAttempted_ = false;
  // Set when ensureTask() actually created a task (SpawnResult::Started) and
  // cleared in cancel(). A worker whose spawns were all deferred (ReapBlocked
  // on a name still owned by another object's task) never created one: its
  // cancel() must not wait on the "fibpprefetch" name, which belongs to that
  // other task and could time out and leak this object's 32 KB stack for
  // nothing (CodeRabbit).
  bool taskCreated_ = false;
  // True once cancel() consumed the exitedSem_ exit token: a retried cancel()
  // (deferred auto-sleep retry after a join or reap timeout) skips the take
  // and re-checks only the reap, so it can never dead-wait on a consumed token.
  bool exitJoined_ = false;

  char epubPath_[BeginContext::kEpubPathCap] = {};
  char cacheDir_[BeginContext::kCacheDirCap] = {};
  char familyName_[BeginContext::kFamilyCap] = {};
  char language_[BeginContext::kLanguageCap] = {};
  uint16_t spineCount_ = 0;

  // Own face set (R2): created on the main thread, used by the worker task,
  // destroyed on the main thread after the join. Bytes are PSRAM-only
  // (poolMakeBytes with the loader's per-face size guard) so the fingerprint
  // the worker derives is content-identical to the loader's. The chain holds
  // non-owning pointers; the owners outlive it (reset after chain teardown).
  std::unique_ptr<NativeFace> faceOwners_[4] = {};
  FontChain chain_;
  PoolBytes fontBytes_[4];
  // §14.5 parity: streamed faces (beyond the loader's residency guard) get
  // their own open HalFile + PSRAM head prefix; created/destroyed with the
  // faces on the main thread.
  struct StreamSource {
    HalFile file;
    PoolBytes prefix;
    uint32_t prefixLen = 0;
  };
  StreamSource streamSources_[4];
  static unsigned long streamReadThunk(void* ctx, unsigned long offset, unsigned char* buffer, unsigned long count);
  uint32_t fingerprint_ = 0;  // content parity with BookFontLoader::computeFingerprint()

  // Session params: pointer fields bound to worker-owned objects at begin;
  // the scalar fields are swapped under paramsMux_ on notifyGeneration and
  // copied out at each spine start. paramGen_ is the generation the current
  // scalar set belongs to; it is published under paramsMux_ together with
  // the params (gen_ alone lands earlier, to abort the in-flight session),
  // so the worker never pairs a new generation with stale parameters.
  LayoutParams params_{};
  uint32_t paramGen_ = 0;  // guarded by paramsMux_ (set lock-free only in begin, pre-spawn)

  // Worker-thread build state.
  // Keeps byteDecryptFn()/byteDecryptContext() valid even when the reader
  // releases Epub before an unjoinable worker is intentionally leaked.
  std::shared_ptr<freeink::content::ContentDecryptor> decryptor_;
  std::unique_ptr<TtfBookRuntime> runtime_;
  std::vector<uint8_t> failed_;  // 1 per spine that hard-failed this book
  std::vector<uint16_t> queue_;  // pending spine indices (worker-local)
  uint16_t queueCursor_ = 0;     // next index into queue_ to consider
  uint32_t sessionGen_ = 0;      // generation the current pass builds under
  uint32_t lastPages_ = 0;       // telemetry: pages of the last build (also the chain predicate's input)
  uint16_t chainDepth_ = 0;      // bounded short-chapter chain depth (reset in replan)
  // Live indexing progress for the reader's page-count estimate while the
  // worker holds a resume claim (0 when idle). Worker-task written, reader
  // polled — relaxed is fine for a display estimate.
  std::atomic<uint16_t> progressPages_{0};
  // Progress-log state (soak addendum): spine being indexed, build start,
  // and the previous yield's timestamp for the per-page PROF sample.
  uint16_t logSpine_ = 0;
  uint32_t buildStartMs_ = 0;
  uint32_t lastHookMs_ = 0;
#else
  // Inert stub (single-core / PSRAM-less / stb-rollback builds).
  bool begin(const BeginContext&) { return false; }
  // No session buffer to reserve (kody): the rollback build has no
  // task/stack at all, so the reader's reserve call stays compilable and a
  // no-op that reports "not reserved".
  bool reserveStack() { return false; }
  void notifyChapterProgress(uint16_t, uint16_t, uint16_t, bool) {}
  void notifyGeneration(uint32_t, const LayoutParams&) {}
  void requestResumeClaim(uint16_t) {}
  bool cancel() { return true; }
  bool active() const { return false; }
  bool progressing() const { return false; }
  uint16_t buildingSpine() const { return fibp::kNoChapter; }
  uint16_t buildingProgressPages() const { return 0; }
#endif  // FIBP_WORKER_ENABLED
};

#if FIBP_WORKER_ENABLED
#if defined(__has_include)
#if __has_include(<sdkconfig.h>)
#include <sdkconfig.h>
#endif
#endif
#if !defined(CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL)
#error \
    "CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL missing from sdkconfig.h — FibpPrefetchWorker's TCB residency guard cannot compile; the object could silently be placed in PSRAM (invalid for a task TCB)"
#endif
// Secondary guard only (kody-rr9): staying <= the threshold makes the
// PSRAM-preferred default path correct in the common case, but the real
// residency guarantee is makeFibpWorkerInternal()'s MALLOC_CAP_INTERNAL
// allocation — the default new can still fall back to PSRAM under a
// fragmented heap.
static_assert(sizeof(FibpPrefetchWorker) <= CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL,
              "FibpPrefetchWorker grew past the PSRAM-prefer threshold; taskTcb_ would no longer be DRAM-resident");
#endif

// kody-rr9: the task TCB is a member of the worker object, and a TCB in
// PSRAM is invalid — but the default allocator only PREFERS internal DRAM
// below CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL and falls back to PSRAM under a
// fragmented heap (Memory.h). Every allocation of the worker therefore goes
// through the hard-capped factory below; the size static_assert stays as a
// secondary guard only (≤ threshold means the usual PSRAM-preferred path
// would almost always be correct — not that it must be).
inline FibpPrefetchWorker* makeFibpWorkerInternal() {
  void* raw = heap_caps_aligned_alloc(alignof(FibpPrefetchWorker), sizeof(FibpPrefetchWorker),
                                      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (raw == nullptr) return nullptr;
  return new (raw) FibpPrefetchWorker();
}

// Pairs with makeFibpWorkerInternal(): explicit destructor + heap free (the
// memory did not come from operator new).
struct FibpWorkerRawDelete {
  void operator()(FibpPrefetchWorker* p) const {
    if (p == nullptr) return;
    p->~FibpPrefetchWorker();
    heap_caps_free(p);
  }
};
using FibpWorkerPtr = std::unique_ptr<FibpPrefetchWorker, FibpWorkerRawDelete>;

}  // namespace book
}  // namespace freeink

#endif  // CROSSPOINT_TTF_READER
