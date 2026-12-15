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

**Sleep ACTION guard (review round 4).** The clock stays user-input only, but
the sleep ACTION must yield to the states that are NOT an inactivity clock:
`Activity::autoSleepAllowed()` (default `!preventAutoSleep()`) is asked once
the timeout has expired, before `enterDeepSleep(true)`. A false answer
DEFERS the action to a later loop tick WITHOUT resetting the deadline, so the
foreground-session protection that previously came from resetting the clock
(web server / Calibre transfer, USB drive, plugin catalog polling/download,
KOReader sync/auth, font download, OTA/Dev-Ota/SD firmware flash, keyboard,
Wi-Fi selection) is preserved — except the reader, which OVERRIDES the guard:
its `preventAutoSleep()` worker/session/section term is a CPU-governor hint,
not a sleep blocker (decision log §9), so the reader's `autoSleepAllowed()`
returns true and only cancels/joins its SD-reading workers first (§4.C).
Pure helper: `inactivity::shouldTriggerAutoSleep(elapsedMs, timeoutMs,
autoSleepAllowed)`.

**GT911 park/wake agreement (review round 4).** The idle-clock decoupling
lets `lastActivityTime` age while an activity holds `preventAutoSleep()`
(keyboard, catalog loading, ...). The hint-driven wake branch at the top of
the loop wakes a parked controller on that same hint without user input, so
the idle trunk must not park under the hint: park and wake decisions agree
that a keep-awake hint keeps the controller awake. Pure helper:
`inactivity::shouldParkTouch(TouchParkConditions)` — its `keepAwakeHint`
term is `activityManager.preventAutoSleep()`; the existing guards (live
contact, USB gate, wake source, retry window) are unchanged.

### 4.B — Worker non-progress waits become bounded

In `FibpPrefetchWorker`:
- **Heap-floor wait** (`FibpPrefetchWorker.cpp:682-685`): bound the parked
  duration — track the wait start; if the floor stays unmet past a budget
  (new `kHeapFloorMaxWaitMs`, default 5000 ms), leave the loop as if
  cancelled: clear `building_`, do NOT mark the spine failed (it was never
  attempted), and **self-exit** the task so `active()` returns false and a
  later trigger/replan can respawn it. Log one
  `[PREF] heap floor wait exceeded — worker parking (free=%u max=%u)` line.
  **Stack retention (review round 4 correction):** the self-exit yields the
  task (task slot, `active()`/`progressing()` false), NOT the 32 KB stack:
  the static stack is the session-persistent one-shot DRAM reserve from the
  #279 fragmentation fix (`FibpPrefetchWorker.h` `taskStack_` comment), kept
  across every self-exit respawn and freed only by `cancel()` at reader
  teardown. Returning it per heap-park would undo that reserve-at-entry
  guarantee (a spawn-time re-reserve is what failed under fragmentation in
  the 2nd soak).
  **Trigger preservation + respawn gate (review round 4):** the parked exit
  re-arms `lastPrefetchFiredSpine_` (so a trigger accepted before/during the
  wait is not permanently deduped away for that chapter) and sets
  `heapParked_`; `ensureTask()` respawns only once the parked task is gone
  AND the heap floor cleared (`fibp::heapFloorClear` /
  `heapParkedRespawnReady`), so repeated reports cannot spawn/park churn
  while memory stays low. A deferred report leaves the dedup unset, so the
  next report retries for free.
- **`waitForParamsPublished`** (`FibpPrefetchWorker.cpp:730-744`): same
  treatment — a `kParamsPublishMaxWaitMs` bound (default 500 ms, the
  `paramsMux_` take INCLUDED in the budget) returns an outcome:
  `Published`, `Abandoned` (cancel or generation bump → existing
  continue/claim-release rule), or `TimedOut` → the pass is abandoned and
  the worker exits; both callers preserve a pending resume claim. `TimedOut`
  latches `publishStale_` and a failed `notifyGeneration` publish latches it
  too; `ensureTask()` refuses respawns while it holds and only a successful
  publish clears it (the next successful generation change re-arms). It
  never retries the unpublished generation in place.
  **Timeout verification + re-arm (review r5):** before latching
  `publishStale_`, the timed-out wait re-takes `paramsMux_` once with a short
  bounded take (20 ms) and re-checks `paramGen_ == gen`; the successful
  publish path clears `publishStale_` under the same mutex, so an obsolete
  timeout can never clobber a landed publish. A newer generation already
  published or in flight (gen_ moved) supersedes the timeout instead of
  latching stale: the pass is abandoned and the loop continues under the new
  generation. The wait also sets
  `timeoutExit_` before that verification. A successful publish that lands
  while the task is still `running_` but committed to a timeout exit clears
  the spawn dedup (`shouldRearmAfterPublish`), and `ensureTask()` refuses to
  report "running" while `timeoutExit_` holds so a trigger during the exit
  window is not deduped away; the exit tail clears `timeoutExit_` after
  `running_` drops.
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
- Sleep ACTION gate (review round 4): `EpubReaderActivity::autoSleepAllowed()`
  returns true (the reader's `preventAutoSleep()` is a governor hint only) but
  first cancels and joins its SD-reading workers — `FibpPrefetchWorker` and
  `ImagePredecodeWorker` — because the sleep teardown calls
  `SDCardManager::shutdown()`, which per the SDK contract may only run after
  every file user stopped. A join timeout DEFERS the sleep action (deadline
  stays expired, ownership kept) and the loop retries; both workers' `cancel()`
  is retry-safe (`exitJoined_` skips a consumed exit-token take and re-checks
  only the reap). **Deferred cancellation recovery (review r5):** if the user
  resumes reading before the retry completes, the reader's idle loop finishes
  the cancellation once the old task has stopped (`!active()` then the
  retrying `cancel()` join/reap) and re-arms the worker — `updateFibpWorker()`
  for the prefetch worker, `reserve()` + `begin()` for image predecode — so a
  timed-out sleep attempt never leaves either worker disabled for the rest of
  the session. Cancellation is never cleared while the old task can still run.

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
| `kHeapFloorMaxWaitMs` | `FibpPrefetchWorker.h` | 5000 | A worker parked on the heap floor does no work; after 5 s it should self-exit (yield the task; the session-persistent stack stays reserved until `cancel()`) and let a later trigger respawn it once the floor clears, instead of latching `active()`. |
| `kParamsPublishMaxWaitMs` | `FibpPrefetchWorker.h` | 500 | A missed params publish is a recoverable state (generation/notifyGeneration re-publishes); spinning at 1 ms forever is never right. The budget includes the `paramsMux_` take; a timeout abandons the pass until a successful publish re-arms the worker. |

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

- The accepted `docs/design/2026-09-18-freetype-backend-as-built.md` record
  is NOT edited in place: accepted records are never rewritten (coding
  guidelines). The clarification that `preventAutoSleep()` is a CPU-governor
  hint (not an inactivity-clock reset, and not an auto-sleep action guard)
  lives in this record and in the `Activity::autoSleepAllowed()` /
  `EpubReaderActivity::preventAutoSleep()` source comments.
- This record flips to `Accepted — implemented in PR #N` post-squash.

## 9. Decision log (append-only)

| Date | Decision | Rationale |
|---|---|---|
| 2026-12-14 | Inactivity clock resets on user input (plus debug web/wifi sessions) only; `preventAutoSleep()` keeps the CPU-governor restore but no longer resets `lastActivityTime`. | Owner: device must auto-sleep after the configured idle time. The predicate is a liveness hint that can latch true with no progress; manual deep sleep (which ignores the clock) still worked — exactly the reported asymmetry. |
| 2026-12-14 | Bound the worker's heap-floor wait (5 s) and params-publish wait (500 ms); a parked worker self-exits instead of latching `active() == true`. | A wait with no progress must not hold a "working" latch forever; self-exit releases the 32 KB stack (R1) and allows a later respawn. |
| 2026-12-14 | Reader `preventAutoSleep()` worker term requires actual progress (`progressing()`), mirroring the existing `!buildHeapPaused` exclusion for the inline session. | Removes the asymmetry that let a heap-parked worker keep the governor/clock term true. |
| 2026-12-14 | Auto-sleep during an in-progress build is allowed: `goToSleep()` already cancels the worker (bounded join) and commits partials. | Timeout is defined as inactivity, not "no background job"; no position loss (partial commit path already guarantees it). |
| 2026-12-14 (review r4) | The sleep ACTION is gated by `Activity::autoSleepAllowed()` (default `!preventAutoSleep()`, reader overrides): foreground sessions keep their old timeout protection without resetting the clock. | Review finding: removing preventAutoSleep() from the clock also let deep sleep cut live remote sessions (web server, Calibre, catalog sign-in, sync, downloads, firmware flash). The clock stays user-input only; the action has its own guard list. |
| 2026-12-14 (review r4) | GT911 park conditions include `!activityManager.preventAutoSleep()`. | Review finding: the hint-driven wake branch wakes a parked controller on the same hint, so parking under the hint park/wake-thrashed every retry interval. Park and wake must agree on a hint-only keep-awake state. |
| 2026-12-14 (review r4) | The heap-park self-exit yields the task, not the 32 KB session-persistent stack; the design-labelled "release the stack — R1" claim is dropped. | Review finding: the exit path left the stack reserved until `cancel()`. That is the #279 fragmentation fix's deliberate invariant (one-shot DRAM reserve kept across self-exits; a spawn-time re-reserve failed under fragmentation in the 2nd soak). Reconciled the record with the existing trade-off instead of claiming memory recovery. |
| 2026-12-14 (review r4) | Heap-parked exit re-arms `lastPrefetchFiredSpine_` and gates respawns on task exit + heap-floor recovery; a params-publish timeout abandons the pass and latches `publishStale_` until a successful publish. | Review findings: the parked exit could permanently drop an accepted chapter trigger; a deferred report must not spawn/park churn while memory stays low; a timed-out publish must not be retried immediately by both run-loop callers forever. |
| 2026-12-14 (review r4) | The reader's `autoSleepAllowed()` cancels and joins the prefetch and image-predecode workers before allowing the sleep action; join timeout defers and is retried (workers' `cancel()` retry-safe). | Review finding: `enterDeepSleep(true)` reached `SDCardManager::shutdown()` while a worker leaked on a join timeout could still read the card, violating the SDK's "call only after all file users stopped" contract. |
| 2026-12-14 (review r5) | A params-publish timeout re-takes `paramsMux_` (20 ms bounded) and re-checks `paramGen_ == gen` before latching `publishStale_`; the successful publish clears the latch under the same mutex, and a newer generation supersedes the timeout (pass abandoned). | Review finding: the unconditional timeout latch could clobber a publication that landed between the last failed check and the store, including a newer generation's publish, leaving `ensureTask()` refusing respawns after a successful publish. |
| 2026-12-14 (review r5) | A successful publish while a worker is committed to a timeout exit clears the dedup and `ensureTask()` does not report "running" during that exit window; `timeoutExit_` is cleared after the task's `running_` drops. | Review finding: a publish landing while the timed-out task still reported `running_=true` skipped the re-arm, and the task then exited without clearing the chapter dedup, suppressing same-chapter prefetch until another recovery event. |
| 2026-12-14 (review r5) | The reader's idle loop completes a deferred auto-sleep cancellation once the old task has stopped and re-arms cancelled workers (`updateFibpWorker()` / image `reserve()` + `begin()`). | Review finding: if the user resumed reading after a join timeout, new input reset the idle clock so the timeout gate never retried, leaving the cancelled prefetch/image workers permanently disabled for the session. |
