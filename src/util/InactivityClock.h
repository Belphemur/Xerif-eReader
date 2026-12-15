#pragma once

// Pure inactivity-clock reset policy for the main loop's auto-sleep timeout
// (docs/design/2026-12-14-auto-sleep-timeout-latch.md §4.A/§4.D).
// ActivityManager::preventAutoSleep() is a CPU-governor liveness hint, NOT
// user activity: a latched background worker/session must never pin the
// auto-sleep timeout at "now". Only real input and user-visible transient
// debug sessions reset the clock.
namespace inactivity {

inline bool shouldResetInactivity(const bool userInput, const bool debugWifiConnecting,
                                  const bool debugWebServerRunning) {
  return userInput || debugWifiConnecting || debugWebServerRunning;
}

}  // namespace inactivity
