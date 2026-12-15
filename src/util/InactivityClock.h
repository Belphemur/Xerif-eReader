#pragma once

// Pure inactivity policy for the main loop's auto-sleep timeout
// (docs/design/2026-12-14-auto-sleep-timeout-latch.md §4.A/§4.D). ActivityManager::preventAutoSleep() is a CPU-governor
// liveness hint, NOT user activity: a latched background worker/session must never pin the auto-sleep timeout at "now".
// Only real input and user-visible transient debug sessions reset the clock.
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

}  // namespace inactivity
