# Design: disable the GT911 idle touch park / gesture-wake logic (auto-sleep conflict)

**Date:** 2026-12-15
**Status:** Accepted — owner directive (implementation proceeding)
**Owner:** Antoine Aflalo (Belphemur)
**Target:** x4pro (GT911, ESP32-S3)
**Related:**
- `docs/design/2026-09-24-gt911-idle-sleep.md` (§3 Tier B — the park this record retires)
- `docs/design/2026-11-09-gt911-park-recovery.md` (addendum — park recovery ladder, retired with it)
- `docs/design/2026-12-14-auto-sleep-timeout-latch.md` (§4.A idle trunk; §4.D `shouldParkTouch`, needs the park term removed on the branch that carries it)
**Authors:**
- design: "Antoine Aflalo (Belphemur), Hermes Agent"
- implementation: pi

## 1. Problem statement (owner report)

Owner, on the device: *"If I move the auto sleep at 5 minutes no issue, at 10
minutes nothing happens. … I think we should disable all that logic of putting
the touchscreen to sleep after inactivity it's conflicting with the auto sleep
when they are at the same time."*

Observed behavior on the X4 Pro:

- auto-sleep timeout = **5 minutes** → the device deep-sleeps as configured.
- auto-sleep timeout = **10 minutes** (the default) → **nothing happens**; the
  device stays awake indefinitely.
- Manual power-button deep sleep still works.

## 2. Root-cause analysis (file:line, develop `bacfb2ad4`)

### 2.A — The only 5-minute timer in the firmware is the GT911 idle park

- `lib/hal/HalPowerManager.h:64`: `GT911_IDLE_SLEEP_MS = 5 * 60 * 1000` (5 min).
  No other 5-minute inactivity timer exists in `src/` or `lib/`.
- `src/main.cpp:2367-2381`: the idle trunk parks the controller once
  `millis() - lastActivityTime >= GT911_IDLE_SLEEP_MS` (and
  `SETTINGS.touchIdleSleep` is on — **default 1**, `CrossPointSettings.h:397`).
  Parking runs `gpio.setTouchSleep(true)` (or `setTouchSleepGesture()` when
  `SETTINGS.touchIdleSleepGesture` is on).

### 2.B — The auto-sleep check runs on the same clock, in the same pass

- `src/main.cpp:2177-2182`: `if (sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs) enterDeepSleep(true);`
- Loop order: the **sleep timeout check (line 2177) precedes the idle-trunk
  park (line 2367)**. With a 5-minute timeout both thresholds (`>= 5 min`)
  are crossed in the same pass and the sleep check wins — the park never
  lands, and the device sleeps. With the default 10-minute timeout the
  park fires at 5 min first, and from then on the auto-sleep never fires.

### 2.C — Parked state also feeds the inactivity clock (the 10-min stall)

Once the controller is parked, the app's park/wake glue keeps both the
controller state and the clock moving without user input:

- `src/main.cpp:2088-2095`: while `isTouchAsleep()` and a wake edge is
  latched, `lastActivityTime = millis()` — **a clock reset**. On the
  2026-11-16 gesture-park build the INT line can pulse while parked, so the
  drain path re-stamps the inactivity clock without a real touch.
- `src/main.cpp:2043-2046`: whenever the top-of-loop branch is hot
  (`userInput || activityManager.preventAutoSleep() || debugWifiConnecting ||
  debugWebServerRunning`), a parked controller is woken — with
  `preventAutoSleep()` held by any background build, this is a wake/park
  handshake loop on the same 30 s `GT911_PARK_RETRY_MS`
  (`HalPowerManager.h:72`).
- `src/main.cpp:2065-2071`: the held-contact wake path also wakes a parked
  controller after the idle slice.

Result: at the 10-minute mark the inactivity clock has been re-stamped (or
the sleep is deferred by a park/wake cycle) and the timeout never elapses.
The 5-minute case works only because the sleep check wins the race before
the park ever runs.

## 3. Decision

**Retire the GT911 idle touch park and its gesture-wake machinery from the
app idle trunk.** The owner's directive: the park conflicts with auto-sleep
when the two thresholds coincide (`GT911_IDLE_SLEEP_MS` vs the configured
`sleepTimeoutMinutes`), and the power saving it buys (70–120 µA on a 5-minute
idle) does not justify breaking the primary inactivity timeout.

Ordered by the project's paradigm priority (DRY > SOLID > KISS):

1. **Remove the park decision from the idle trunk (KISS).** Drop the
   `if ((SETTINGS.touchIdleSleep || gesturePark) && …)` block at
   `src/main.cpp:2367-2381` (with its `lastParkAttempt` latch) — no park is
   ever entered from `main.cpp`. The GT911 stays in Normal mode while awake;
   deep sleep's rail cut/park is unchanged.
2. **Remove the park's wake glue (KISS).** Drop the three wake blocks that
   only exist because of the park: the top-of-loop wake
   (`src/main.cpp:2043-2046`), the held-contact wake (`:2065-2071`) and the
   gesture wake-edge drain (`:2088-2095`, including its `lastActivityTime =
   millis()` reset). Nothing in the app must wake a parked controller any more.
3. **Retire the two settings (DRY: remove the dead combination).** Remove
   `touchIdleSleep` and `touchIdleSleepGesture` from `CrossPointSettings`
   (fields, `toJson`/`fromJson`), the `STR_TOUCH_IDLE_GESTURE` menu row in
   `SettingsList.cpp` and its `isHiddenOnDevice()` case in `SettingsList.h`,
   the `STR_TOUCH_IDLE_GESTURE` key in `I18nKeys.h` and the English label.
   A pre-existing saved `touchIdleSleep: 1` / `touchIdleSleepGesture` key
   loads as an ignored value (no migration, no crash).
4. **Keep the SDK API (SOLID: don't break the library contract).** The
   `InputManager`/`HalGPIO` park, wake and gesture methods
   (`setTouchSleep`, `setTouchSleepGesture`, `isTouchAsleep`,
   `wasTouchWakeEdgePending`, `clearTouchWakeEdge`) stay in the SDK —
   `prepareForDeepSleep()`'s disarm and the deep-sleep rail cut still use
   the park state; only the app's idle-trunk entry points disappear.
5. **Tests.** Delete `test/test_settings_idle_gesture.py` (the settings it
   pins no longer exist) and any host test that references the removed
   symbols. Nothing else in the host suite covers the park.

**Rejected alternatives:**

- *Default `touchIdleSleep = 0` only.* Keeps the gesture-wake machinery and
  the wake-edge clock reset alive, and leaves the owner one toggle away from
  the bug; the feature bought ~70–120 µA against a broken auto-sleep.
- *Gate the park off whenever `sleepTimeoutMs <= GT911_IDLE_SLEEP_MS` derived
  threshold.* Reintroduces the conflict at any timeout above 5 min and adds a
  second timeout comparison to the trunk; the owner asked to disable the
  park, not to tune it.
- *Move the sleep check after the idle trunk.* Does not help: the park still
  fires at 5 min for a 10-min timeout, and the wake-edge clock reset still
  re-stamps `lastActivityTime`.

## 4. Consequences

- The X4 Pro GT911 stays in Normal mode while awake (idle draw +~5–8 mA
  during awake-idle vs the park; the device still reaches deep sleep on the
  configured timeout, which was the point).
- `GT911_IDLE_SLEEP_MS`, `GT911_WAKE_RETRY_MS` and `GT911_PARK_RETRY_MS` are
  unused by `main.cpp` after the change; leave the constants in
  `HalPowerManager.h` (shared header diameter) or remove them only if nothing
  else references them — grep first.
- `SETTINGS.touchIdleSleep` / `touchIdleSleepGesture` keys disappear from the
  saved JSON; an old file's extra keys are ignored by `fromJson`.
- `docs/design/2026-09-24-gt911-idle-sleep.md` and
  `docs/design/2026-11-09-gt911-park-recovery.md` are superseded in part by
  this record (their Status lines are flipped in the same commit as this
  record's landing).
- PR #381 (auto-sleep timeout latch) touches the same idle trunk and its
  `InactivityClock.h` carries `shouldParkTouch`; that branch is rebased after
  this change lands and drops its park term.
- No user-facing menu entry changes for users who never enabled
  `touchIdleSleepGesture` (default OFF); the gesture toggle and its row are
  removed.

## 5. Verification

- Host ctest green (`test/` fresh configure, park/settings test removed or
  updated).
- `pio run -e x4pro` and `pio run -e default` SUCCESS.
- `grep -n "touchIdleSleep\|setTouchSleep\|wasTouchWakeEdgePending\|GT911_IDLE_SLEEP_MS" src/ lib/`
  shows no app-side park/wake call sites left (SDK definitions and
  `HalGPIO` passthroughs may remain).
- On device: auto-sleep fires at the configured timeout for both 5 and 10
  minutes (log line `[SLP] Auto-sleep triggered after <N> ms of inactivity`).
