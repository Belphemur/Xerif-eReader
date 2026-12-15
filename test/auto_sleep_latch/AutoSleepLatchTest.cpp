// AutoSleepLatchTest — host suite for the main-loop inactivity-clock reset
// policy (src/util/InactivityClock.h,
// docs/design/2026-12-14-auto-sleep-timeout-latch.md §4.A/§4.D). The
// regression: preventAutoSleep() latched true by a parked worker/session
// pinned lastActivityTime at "now", so the configured auto-sleep timeout never
// elapsed. The pure helper intentionally has no preventAutoSleep parameter:
// only user input and the debug web/wifi sessions reset the clock.
#include <gtest/gtest.h>

#include "util/InactivityClock.h"

TEST(InactivityClockTest, UserInputResets) {
  EXPECT_TRUE(inactivity::shouldResetInactivity(/*userInput=*/true, false, false));
  EXPECT_TRUE(inactivity::shouldResetInactivity(true, true, false));
  EXPECT_TRUE(inactivity::shouldResetInactivity(true, false, true));
  EXPECT_TRUE(inactivity::shouldResetInactivity(true, true, true));
}

// The regression itself: nothing user-visible happened, only the governor
// hint (preventAutoSleep) is latched. The helper cannot see that hint, so
// with all activity inputs false the clock must NOT reset.
TEST(InactivityClockTest, PreventAutoSleepAloneDoesNotReset) {
  EXPECT_FALSE(inactivity::shouldResetInactivity(/*userInput=*/false, /*debugWifiConnecting=*/false,
                                                 /*debugWebServerRunning=*/false));
}

TEST(InactivityClockTest, DebugWifiResets) {
  EXPECT_TRUE(inactivity::shouldResetInactivity(false, /*debugWifiConnecting=*/true, false));
}

TEST(InactivityClockTest, DebugWebServerResets) {
  EXPECT_TRUE(inactivity::shouldResetInactivity(false, false, /*debugWebServerRunning=*/true));
}

TEST(InactivityClockTest, NothingDoesNotReset) { EXPECT_FALSE(inactivity::shouldResetInactivity(false, false, false)); }

// ── Auto-sleep ACTION gate (§4.A) ──────────────────────────────────────────
// The inactivity clock is decoupled from preventAutoSleep(), but the sleep
// ACTION still yields to an activity's foreground-session guard (remote
// session, storage write in flight, SD-reading worker join). The deferral
// must NOT reset the clock: the deadline stays expired, so the sleep fires on
// the first tick the guard clears.
TEST(AutoSleepTriggerTest, ExpiredWithoutGuardTriggers) {
  EXPECT_TRUE(
      inactivity::shouldTriggerAutoSleep(/*elapsedMs=*/600000, /*timeoutMs=*/600000, /*autoSleepAllowed=*/true));
  EXPECT_TRUE(inactivity::shouldTriggerAutoSleep(601000, 600000, true));
}

TEST(AutoSleepTriggerTest, NotElapsedDoesNotTrigger) {
  EXPECT_FALSE(inactivity::shouldTriggerAutoSleep(599999, 600000, true));
  EXPECT_FALSE(inactivity::shouldTriggerAutoSleep(0, 600000, true));
}

// A foreground remote session (web server / Calibre / sync / download) holds
// the action guard: the expired timeout is DEFERRED, not lost. Once the guard
// clears the still-expired clock triggers the sleep right away.
TEST(AutoSleepTriggerTest, ExpiredGuardDefersWithoutResettingClock) {
  EXPECT_FALSE(inactivity::shouldTriggerAutoSleep(600000, 600000, /*autoSleepAllowed=*/false));
  EXPECT_FALSE(inactivity::shouldTriggerAutoSleep(900000, 600000, false));
  EXPECT_TRUE(inactivity::shouldTriggerAutoSleep(900000, 600000, /*autoSleepAllowed=*/true));
}

// A parked reader build is NOT a session guard: the reader allows the action,
// so the timeout fires mid-build (the owner bug's acceptance).
TEST(AutoSleepTriggerTest, ParkedReaderBuildTriggers) {
  EXPECT_TRUE(inactivity::shouldTriggerAutoSleep(600000, 600000, /*autoSleepAllowed=*/true));
}

TEST(AutoSleepTriggerTest, TimeoutZeroNeverTriggers) {
  // SETTINGS "Never" (31) maps to 0; CROSSPOINT_NO_AUTO_SLEEP forces 0 too.
  EXPECT_FALSE(inactivity::shouldTriggerAutoSleep(1000000, 0, true));
}

// ── GT911 touch-idle park gate (§4.A follow-up) ────────────────────────────
namespace {

inactivity::TouchParkConditions idleTouchConditions() {
  return inactivity::TouchParkConditions{
      .parkingEnabled = true,
      .wakeSourcePresent = true,
      .alreadyAsleep = false,
      .usbGate = true,
      .buttonHeld = false,
      .keepAwakeHint = false,
      .idleThresholdMet = true,
      .retryWindowOpen = true,
  };
}

}  // namespace

TEST(TouchParkTest, ParksWhenIdleAndNoKeepAwakeHint) {
  EXPECT_TRUE(inactivity::shouldParkTouch(idleTouchConditions()));
}

// The regression this pins: the inactivity clock ages while an activity holds
// preventAutoSleep() (e.g. KeyboardEntryActivity, CatalogActivity loading).
// The hint-driven wake branch at the top of the loop wakes a parked
// controller on that same hint with no user input, so parking under the hint
// would park/wake-thrash every retry interval.
TEST(TouchParkTest, KeepAwakeHintBlocksPark) {
  auto c = idleTouchConditions();
  c.keepAwakeHint = true;
  EXPECT_FALSE(inactivity::shouldParkTouch(c));
}

TEST(TouchParkTest, ExistingGuardsStillBlockPark) {
  {
    auto c = idleTouchConditions();
    c.parkingEnabled = false;
    EXPECT_FALSE(inactivity::shouldParkTouch(c));
  }
  {
    auto c = idleTouchConditions();
    c.wakeSourcePresent = false;
    EXPECT_FALSE(inactivity::shouldParkTouch(c));
  }
  {
    auto c = idleTouchConditions();
    c.alreadyAsleep = true;
    EXPECT_FALSE(inactivity::shouldParkTouch(c));
  }
  {
    auto c = idleTouchConditions();
    c.usbGate = false;
    EXPECT_FALSE(inactivity::shouldParkTouch(c));
  }
  {
    auto c = idleTouchConditions();
    c.buttonHeld = true;
    EXPECT_FALSE(inactivity::shouldParkTouch(c));
  }
  {
    auto c = idleTouchConditions();
    c.idleThresholdMet = false;
    EXPECT_FALSE(inactivity::shouldParkTouch(c));
  }
  {
    auto c = idleTouchConditions();
    c.retryWindowOpen = false;
    EXPECT_FALSE(inactivity::shouldParkTouch(c));
  }
}
