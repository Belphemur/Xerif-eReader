#pragma once

// Pure inactivity policy for the main loop's auto-sleep timeout and its GT911
// touch-idle park (docs/design/2026-12-14-auto-sleep-timeout-latch.md
// §4.A/§4.D). ActivityManager::preventAutoSleep() is a CPU-governor liveness
// hint, NOT user activity: a latched background worker/session must never pin
// the auto-sleep timeout at "now". Only real input and user-visible transient
// debug sessions reset the clock.
namespace inactivity {

inline bool shouldResetInactivity(const bool userInput, const bool debugWifiConnecting,
                                  const bool debugWebServerRunning) {
  return userInput || debugWifiConnecting || debugWebServerRunning;
}

// Inactivity-triggered deep sleep ACTION gate (§4.A). The clock above measures
// user inactivity; the sleep action additionally waits for the current
// activity to allow it (a live remote session, a storage write in flight, or
// an SD-reading worker that must be cancelled and joined first). A blocked
// action DEFERS the sleep without resetting the clock, so the timeout fires as
// soon as the guard clears.
inline bool shouldTriggerAutoSleep(const unsigned long elapsedMs, const unsigned long timeoutMs,
                                   const bool autoSleepAllowed) {
  return timeoutMs > 0 && elapsedMs >= timeoutMs && autoSleepAllowed;
}

// GT911 idle-park conditions (main loop idle trunk). The park must agree with
// the hint-driven wake branch at the top of the loop: while the current
// activity holds preventAutoSleep(), that branch wakes a parked controller on
// the same hint without any user input, so parking it would park/wake-thrash
// every retry interval (~200 ms blocking handshake each way).
struct TouchParkConditions {
  bool parkingEnabled;     // touchIdleSleep || touchIdleSleepGesture
  bool wakeSourcePresent;  // hasTouchIndependentWakeSource()
  bool alreadyAsleep;      // gpio.isTouchAsleep()
  bool usbGate;            // !isUsbConnected() || bench override
  bool buttonHeld;         // gpio.anyPhysicalButtonHeld()
  bool keepAwakeHint;      // activityManager.preventAutoSleep()
  bool idleThresholdMet;   // millis() - lastActivityTime >= GT911_IDLE_SLEEP_MS
  bool retryWindowOpen;    // millis() - lastParkAttempt >= GT911_PARK_RETRY_MS
};

inline bool shouldParkTouch(const TouchParkConditions& c) {
  return c.parkingEnabled && c.wakeSourcePresent && !c.alreadyAsleep && c.usbGate && !c.buttonHeld &&
         !c.keepAwakeHint && c.idleThresholdMet && c.retryWindowOpen;
}

}  // namespace inactivity
