---
title: Auto-sleep timeout latch — decouple the inactivity clock from preventAutoSleep() and bound worker non-progress waits
date: 2026-12-14
status: Draft for owner review (implementation proceeding)
owner: Antoine Aflalo (Belphemur)
target_env: x4pro (ESP32-S3, BOARD_HAS_PSRAM + CROSSPOINT_TTF_READER + CROSSPOINT_FONT_BACKEND_FT)
related:
  - docs/design/2026-09-18-freetype-backend-as-built.md §7 (preventAutoSleep governor role)
  - docs/design/2026-11-03-memory-claims.md (TtfFontDownloadActivity preventAutoSleep comment)
  - docs/design/auto-power-off.md (inactivity auto-sleep is the only main-loop timer)
authors:
  - design: "Antoine Aflalo (Belphemur), Hermes Agent"
  - implementation: pi
---

# Auto-sleep timeout latch — decouple the inactivity clock from preventAutoSleep() and bound worker non-progress waits

## 1. Problem statement

Owner report (2026-12-14): *"auto sleep stopped working [on] the x4 pro … and
pressing then sleep trigger[s] the full deep sleep. Normally the device sleeps
after the 10 mins default time / configured."* Clarified: *"the deep sleep is
working only the short sleep isn't"* — i.e. the manual power-button deep sleep
path works; the **inactivity auto-sleep after the configured timeout** no
longer fires, and the device sits awake (looking frozen) indefinitely.

## 2. Root-cause analysis (file:line)

### 2.A — The inactivity clock is reset by a liveness predicate

- `src/main.cpp:2029-2031`:
  `if (userInput || activityManager.preventAutoSleep() || debugWifiConnecting || ...) lastActivityTime = millis();`
  The `lastActivityTime` inactivity clock (checked at `main.cpp:2177-2182`:
  `sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs` →
  `enterDeepSleep(true)`) is reset on **every loop iteration** while
  `preventAutoSleep()` reports true.
- `preventAutoSleep()` is a *"real work in progress, keep the CPU at full
  speed"* signal (design 2026-09-18 §7: background builds suppress the
  low-power governor). It was **conflated** with user activity: any state that
  latches `preventAutoSleep()` true forever pins `lastActivityTime` at "now"
  and the auto-sleep timeout can never elapse. Manual power-button sleep does
  not consult `lastActivityTime`, which is exactly why it still works.

### 2.B — States that latch `preventAutoSleep()` true indefinitely

`EpubReaderActivity::preventAutoSleep()` (`EpubReaderActivity.cpp:3086-3100`)
returns true when any of:
- `fibpWorker_ != nullptr && fibpBegun_ && fibpWorker_->active()`
  (`FibpPrefetchWorker.h:130` — true from spawn to join), or
- `ttf_ != nullptr && ttf_->sessionActive() && !buildHeapPaused`, or
- `section != nullptr && section->isBuilding()`.

Three non-progress waits can hold those latches with no wall-clock bound:

1. **Worker heap-floor wait** — `FibpPrefetchWorker.cpp:682-685`:
   `while ((ESP.getFreeHeap() < kMinFreeHeap || ESP.getMaxAllocHeap() < kMinMaxAllocHeap) && !cancel && gen==gen) vTaskDelay(250 ms);`
   (`kMinFreeHeap = 32 KB`, `kMinMaxAllocHeap = 16 KB`,
   `FibpPrefetchWorker.h:145-146`). While parked here, `running_` stays true
   (`active() == true`), no page progress is made, and the loop never exits
   unless cancel/gen changes. If the heap stays below the floor for the whole
   session (the reader's ZIP index cache, cover, HTML buffers — the very
   pressure the floor protects), the worker pins the inactivity clock forever.
   Note the reader's own session term explicitly excludes the heap-paused
   state (`!buildHeapPaused`, `EpubReaderActivity.cpp:3096-3097`) — the
   worker's `active()` has no equivalent exclusion (asymmetry).
2. **`waitForParamsPublished(gen)`** — `FibpPrefetchWorker.cpp:730-744`: loops
   `vTaskDelay(1 ms)` until `paramGen_ == gen`, exiting only on cancel or a
   further generation bump. A missed publish (e.g. the mutex-publish timeout
   path at `notifyGeneration`, `FibpPrefetchWorker.cpp:472-478`) parks it
   forever with `active() == true`.
3. **Pending restore waiting for `haveTotal`** — #372's chapter-boundary
   `Previous` arms `PendingTarget::LastPage` with `OriginNone`
   (`EpubReaderActivity.cpp:7548-7557`). `LastPage` (and `Percent`) cannot
   resolve from a partial prefix (`TtfResolvePolicy.cpp:43-48`: `if (haveTotal)
   … return {false, 0, true}; // needFullBuild`), and while unresolved
   `renderBookTtf` repaints the Indexing popup and re-requests updates on a
   poll cadence (`EpubReaderActivity.cpp:4521-4535`). Combined with a build
   session that cannot drain (heap-gated at `buildHeapPaused`, worker parked
   at 2.B.1), the pass never resolves and `preventAutoSleep()` stays true —
   the screen shows a static Indexing popup (the "frozen" symptom) and
   auto-sleep never fires.

### 2.C — What is NOT wrong

- `enterDeepSleep(true)` and `goToSleep()` commit partial builds and cancel
  the worker (bounded join, `FibpPrefetchWorker.cpp:495+`), so letting the
  timeout fire during a background build is safe.
- `getSleepTimeoutMs()` (`CrossPointSettings.cpp:477-483`) and the settings
  round-trip are correct (default 10 min → 600000 ms; "Never" = 31).
- `EpubReaderActivity::preventAutoSleep()` itself is the RIGHT signal for the
  CPU governor (`powerManager.setPowerSaving(false)`); the defect is using it
  as an inactivity-clock reset.

## 3. Scope

- **In scope**: `main.cpp` inactivity-clock reset condition; the worker's two
  unbounded non-progress waits (heap floor, params publish); the reader's
  `preventAutoSleep()` liveness (no latch while parked/no progress); a bounded
  worker non-progress self-exit; host tests for the decision logic.
- **Out of scope**: the manual power-button deep sleep / power-off paths,
  `enterDeepSleep`/`goToSleep` semantics, the sleep-screen modes, Quick
  Resume, `idleDisplayWhileAwake` / GT911 parking, the auto-sleep *setting*
  UI, the Indexing-popup gate, any migration work.

## 4. Design

### 4.A — Decouple the inactivity clock from `preventAutoSleep()` (`main.cpp`)

The `lastActivityTime` reset (line 2029-2031) is driven by **user input and
user-visible transient activity only**:

```cpp
// Inactivity clock = user input only. preventAutoSleep() is a CPU-governor
// liveness hint, NOT activity — a latched worker/session must never pin the
// auto-sleep timeout at "now" (the 2026-12-14 x4pro auto-sleep latch).
if (userInput || debugWifiConnecting || (debugWebServer && debugWebServer->isRunning())) {
  lastActivityTime = millis();
}
// Keep the governor and touch-wake branches as they are; split the
// powerManager.setPowerSaving(false) call out so preventAutoSleep() still
// restores normal CPU frequency without touching the clock.
if (userInput || activityManager.preventAutoSleep() || debugWifiConnecting ||
    (debugWebServer && debugWebServer->isRunning())) {
  powerManager.setPowerSaving(false);
  ... existing touch-wake branch unchanged ...
}
```

With this, the configured timeout fires after 10 min of **no input**, even
mid-build; `enterDeepSleep(true)` → `goToSleep()` commits the partial and
cancels the worker (existing bounded join). Manual power press unchanged.

### 4.B — Worker non-progress waits become bounded

In `FibpPrefetchWorker`:
- **Heap-floor wait** (`FibpPrefetchWorker.cpp:682-685`): bound the parked
  duration — track the wait start; if the floor stays unmet past a budget
  (new `kHeapFloorMaxWaitMs`, default 5000 ms), leave the loop as if
  cancelled: clear `building_`, do NOT mark the spine failed (it was never
  attempted), and **self-exit** the task (release the stack — R1) so
  `active()` returns false and a later trigger/replan can respawn it. Log one
  `[PREF] heap floor wait exceeded — worker parking (free=%u max=%u)` line.
- **`waitForParamsPublished`** (`FibpPrefetchWorker.cpp:730-744`): same
  treatment — a `kParamsPublishMaxWaitMs` bound (default 500 ms) returning
  false → the run loop treats it like the existing not-published path and
  continues/exits under cancel/gen rules; it must not spin forever on a
  missed publish.
- `active()` keeps meaning "task alive" (used by cancel/join); the reader's
  `preventAutoSleep()` no longer depends on it for the clock (4.A), so no
  semantic change to the join logic is needed.

### 4.C — Reader `preventAutoSleep()` liveness guard

`EpubReaderActivity::preventAutoSleep()` keeps its governor role but must not
report "working" when no progress is possible:
- The TTF session term already excludes `buildHeapPaused` — keep.
- The worker term: only report true when the worker is **actually progressing**
  (building a spine, not parked at the heap floor / waiting for params). Expose
  a non-blocking `FibpPrefetchWorker::progressing()` (e.g. `building_.load() !=
  fibp::kNoChapter` and the worker is not in a parked wait — a `parked_` atomic
  set around the bounded waits, or `building_` cleared during waits) and use it
  in `preventAutoSleep()`.
- Pending-restore popup spin: no behaviour change required for the sleep fix
  (4.A already lets the timeout fire); ensure the spin does not block the main
  loop (it returns after `requestUpdate()` — verified at
  `EpubReaderActivity.cpp:4521-4535`).

### 4.D — Pure, testable decision helpers

To make the contract host-testable without device stubs:
- `fibp`/`reader` helper for the inactivity clock: a pure
  `shouldResetInactivity(userInput, debugWifiConnecting, debugWebServerRunning)`
  (or a tiny `InactivityClock` struct with `tick(now, events…)`), tested for:
  user input resets; preventAutoSleep alone does NOT reset; debug web/wifi
  reset.
- A pure `shouldParkWorkerAfterWait(waitMs, maxMs)` or the bounded-wait
  condition used by both worker waits, tested for boundary (equal, under,
  over).

## 5. New constants

| Symbol | Location | Value | Rationale |
|---|---|---|---|
| `kHeapFloorMaxWaitMs` | `FibpPrefetchWorker.h` | 5000 | A worker parked on the heap floor does no work; after 5 s it should yield the stack and let a later trigger respawn, instead of latching `active()`. |
| `kParamsPublishMaxWaitMs` | `FibpPrefetchWorker.h` | 500 | A missed params publish is a recoverable state (generation/notifyGeneration re-publishes); spinning at 1 ms forever is never right. |

## 6. Test plan (host)

- Inactivity clock predicate: user input ⇒ reset; `preventAutoSleep()==true`
  with no input ⇒ NO reset (the regression); debug web/wifi ⇒ reset;
  no events ⇒ no reset.
- Worker bounded wait: wait duration below max ⇒ continue waiting; at/over max
  ⇒ park/exit decision true; heap floor satisfied ⇒ no wait.
- Existing worker/policy host suites stay green (`FibpPrefetchPolicyTest`,
  `chapter_index_engine`, reader host harnesses if present).
- Device soak markers: `[SLP] Auto-sleep triggered after 600000 ms of
  inactivity` appears ~10 min after the last input on a normally idle reader
  (and on Home); a parked worker logs `[PREF] heap floor wait exceeded …`; the
  worker still resumes indexing after wake/next trigger.

## 7. Verification gates

```bash
cd _worktrees/x4pro-auto-sleep/test && cmake -B build -DCROSSPOINT_BUILD_BENCH=OFF && cmake --build build && ctest --test-dir build --output-on-failure
export PATH="$HOME/.platformio/penv/bin:$PATH"
pio run -e x4pro && pio run -e default
mkdir -p .cppcheck-build && pio check -e cppcheck --fail-on-defect low --fail-on-defect medium --fail-on-defect high
./bin/clang-format-fix -g && git diff --exit-code
python3 scripts/build_design_index.py && python3 scripts/build_design_index.py --check
```

## 8. Documentation lockstep

- `docs/design/2026-09-18-freetype-backend-as-built.md` §7: one line
  clarifying `preventAutoSleep()` is a CPU-governor hint, not an
  inactivity-clock reset (the 2026-12-14 fix).
- This record flips to `Accepted — implemented in PR #N` post-squash.

## 9. Decision log (append-only)

| Date | Decision | Rationale |
|---|---|---|
| 2026-12-14 | Inactivity clock resets on user input (plus debug web/wifi sessions) only; `preventAutoSleep()` keeps the CPU-governor restore but no longer resets `lastActivityTime`. | Owner: device must auto-sleep after the configured idle time. The predicate is a liveness hint that can latch true with no progress; manual deep sleep (which ignores the clock) still worked — exactly the reported asymmetry. |
| 2026-12-14 | Bound the worker's heap-floor wait (5 s) and params-publish wait (500 ms); a parked worker self-exits instead of latching `active() == true`. | A wait with no progress must not hold a "working" latch forever; self-exit releases the 32 KB stack (R1) and allows a later respawn. |
| 2026-12-14 | Reader `preventAutoSleep()` worker term requires actual progress (`progressing()`), mirroring the existing `!buildHeapPaused` exclusion for the inline session. | Removes the asymmetry that let a heap-parked worker keep the governor/clock term true. |
| 2026-12-14 | Auto-sleep during an in-progress build is allowed: `goToSleep()` already cancels the worker (bounded join) and commits partials. | Timeout is defined as inactivity, not "no background job"; no position loss (partial commit path already guarantees it). |
