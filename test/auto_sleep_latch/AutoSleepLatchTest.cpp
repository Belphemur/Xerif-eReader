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

TEST(InactivityClockTest, NothingDoesNotReset) {
  EXPECT_FALSE(inactivity::shouldResetInactivity(false, false, false));
}
