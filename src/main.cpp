#include <Arduino.h>
#include <BlePageTurner.h>
#include <BoardConfig.h>
#include <BookFontLoader.h>
#include <BookTypes.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <LogFileSink.h>
#include <Logging.h>
#include <Memory.h>
// The recovery hatch repoints otadata at slot 0 — an ESP32 boot-ROM concept
// with no simulator counterpart, and the sim env's lib_deps carry no
// RecoveryBoot include path (platformio.ini [env:simulator]).
#if !defined(SIMULATOR)
#include <RecoveryBoot.h>
#endif
#include <SPI.h>
#include <TrustedTime.h>
#include <WiFi.h>
#include <XteinkDetect.h>
#ifdef CROSSPOINT_PACKED_BUILTIN_FONTS
#include <BuiltinFontsShared.generated.h>
#else
// Builds and runs, but without the shared tables and compact glyph records.
#warning "share_builtin_tables.py did not run; built-in fonts are unpacked and use more flash"
#include <builtinFonts/all.h>
#endif
#include <esp_heap_caps.h>
#include <esp_ota_ops.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <freertos/task.h>
#if FREEINK_CAP_TOUCH
#include <esp_sntp.h>
#endif
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "BoardFeatures.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "FrontlightControl.h"
#include "KOReaderCredentialStore.h"
#include "LcpPassphraseStore.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "OpdsTokenStore.h"
#include "ProgressManager.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SleepFrameHash.h"
#include "TtfUiFallback.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/boot_sleep/SleepActivity.h"
#include "activities/settings/DevOtaActivity.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/CrossPointWebServer.h"
#include "network/DevOtaClient.h"
#include "network/OtaSlots.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "sync/SyncEngine.h"
#include "util/ButtonNavigator.h"
#include "util/InactivityClock.h"
#include "util/PluginEvents.h"
#include "util/ScreenshotUtil.h"
#include "util/SlideSwitch.h"
#include "util/TaskWatchdog.h"
#include "util/WakeReleaseSwallow.h"

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts());
static unsigned long allowSleepAt = 0;

// Profiling counters for Phase 1 memory instrumentation. g_psram_free_at_boot
// is the boot-time PSRAM baseline (defined here, extern'd in Logging.h). The
// central-directory and file-open counters live in ZipFile.cpp; do not duplicate
// them as static (internal-linkage) here or they will report 0 forever.
size_t g_psram_free_at_boot = 0;

// Defined in the book namespace so it matches the header's
// `extern BookFontLoader fontLoader;` declaration (design §3.2).
namespace freeink {
namespace book {
BookFontLoader fontLoader;
}  // namespace book
}  // namespace freeink

// TTF Phase 0 wiring proof: a link-time reference to the FreeInkBook engine.
// File scope + gnu::used defeats the optimizer on every build variant (valid
// for a namespace-scope variable on both the RISC-V and Xtensa GCC targets).
// gnu::used alone does not guarantee retention under --gc-sections; gnu::retain
// would, but the S3 framework's Xtensa GCC rejects it with -Wattributes at
// namespace scope, so the LOG_DBG reference in setup() anchors the section
// instead.
using BookStatusProbe = const char* (*)(freeink::book::BookStatus);
[[gnu::used]] static const BookStatusProbe bookStatusProbe = &freeink::book::bookStatusName;

// A wake hold must never become an in-app power-button action.  Boot may continue
// while the button is held; swallow the one release that ends that wake gesture.
static bool wakePowerReleasePending = false;
// The same contact should also be suppressed inside the upstream #4407
// wake/restart state machine (beginPowerInput) so its release cannot
// dispatch there either. Consumed at the beginPowerInput call.
static bool wakeSwallowSuppress = false;

// Debug hook: CMD:WIFI:<ssid>:<password> over serial joins WiFi and starts
// the web server directly, bypassing on-device button navigation. Useful for
// exercising the web server (e.g. reproducing network-related bugs) without
// physical access to the device.
static bool debugWifiConnecting = false;
static unsigned long debugWifiStartedAt = 0;
// A join that has not finished by then is a bad network or credentials; the
// hook gives up so the device can return to its normal sleep behavior.
static constexpr unsigned long kWifiDebugConnectTimeoutMs = 30000;
static std::unique_ptr<CrossPointWebServer> debugWebServer;

// Fonts
// 14 pt stays outside OMIT_FONTS: the always-available default reader font.
// (Formerly NotoSerif 14; the built-in family is Atkinson since upstream #4022.)
EpdFont atkinson_hn14RegularFont(&atkinson_hn_14_regular);
EpdFont atkinson_hn14BoldFont(&atkinson_hn_14_bold);
EpdFont atkinson_hn14ItalicFont(&atkinson_hn_14_italic);
EpdFont atkinson_hn14BoldItalicFont(&atkinson_hn_14_bolditalic);
EpdFontFamily atkinson_hn14FontFamily(14, &atkinson_hn14RegularFont, &atkinson_hn14BoldFont, &atkinson_hn14ItalicFont,
                                      &atkinson_hn14BoldItalicFont);
#ifndef OMIT_FONTS
EpdFont atkinson_hn12RegularFont(&atkinson_hn_12_regular);
EpdFont atkinson_hn12BoldFont(&atkinson_hn_12_bold);
EpdFont atkinson_hn12ItalicFont(&atkinson_hn_12_italic);
EpdFont atkinson_hn12BoldItalicFont(&atkinson_hn_12_bolditalic);
EpdFontFamily atkinson_hn12FontFamily(12, &atkinson_hn12RegularFont, &atkinson_hn12BoldFont, &atkinson_hn12ItalicFont,
                                      &atkinson_hn12BoldItalicFont);
EpdFont atkinson_hn16RegularFont(&atkinson_hn_16_regular);
EpdFont atkinson_hn16BoldFont(&atkinson_hn_16_bold);
EpdFont atkinson_hn16ItalicFont(&atkinson_hn_16_italic);
EpdFont atkinson_hn16BoldItalicFont(&atkinson_hn_16_bolditalic);
EpdFontFamily atkinson_hn16FontFamily(16, &atkinson_hn16RegularFont, &atkinson_hn16BoldFont, &atkinson_hn16ItalicFont,
                                      &atkinson_hn16BoldItalicFont);
EpdFont atkinson_hn18RegularFont(&atkinson_hn_18_regular);
EpdFont atkinson_hn18BoldFont(&atkinson_hn_18_bold);
EpdFont atkinson_hn18ItalicFont(&atkinson_hn_18_italic);
EpdFont atkinson_hn18BoldItalicFont(&atkinson_hn_18_bolditalic);
EpdFontFamily atkinson_hn18FontFamily(18, &atkinson_hn18RegularFont, &atkinson_hn18BoldFont, &atkinson_hn18ItalicFont,
                                      &atkinson_hn18BoldItalicFont);

#endif  // OMIT_FONTS

EpdFont smallFont(&atkinson_hn_8_regular);
EpdFontFamily smallFontFamily(8, &smallFont);

EpdFont ui10MediumFont(&ubuntu_10_medium);
EpdFont ui10BoldFont(&ubuntu_10_bold);
EpdFontFamily ui10FontFamily(10, &ui10MediumFont, &ui10BoldFont);

EpdFont ui12MediumFont(&ubuntu_12_medium);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(12, &ui12MediumFont, &ui12BoldFont);

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;
constexpr uint32_t SILENT_REBOOT_TARGET_SETTINGS = 2;
constexpr uint32_t SILENT_REBOOT_TARGET_JOIN_NETWORK = 3;
constexpr uint32_t SILENT_REBOOT_TARGET_HOTSPOT = 4;
constexpr uint32_t SILENT_REBOOT_TARGET_BLE_SETTINGS = 5;
constexpr uint32_t SILENT_REBOOT_TARGET_MAX = SILENT_REBOOT_TARGET_BLE_SETTINGS;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;
constexpr uint32_t SILENT_REBOOT_SUPPRESS_POWER = 1U << 1;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;
// Boot-route classification captured in setup() and consumed by bootFinalize()
// (top of the first loop pass): a pending dev-install resume must not displace
// the recovery-firmware picker or the crash-report screen.
static bool bootRecoveryFirmwareMode = false;
static bool bootRebootedFromPanic = false;

// Latched true before enterPowerOff() tears down the current activity: WiFi
// activities call silentRestart() in onExit() to clear heap fragmentation,
// but a power-off is a full rail cut — rebooting here would power the device
// back up against the user's power gesture. Also makes main-loop sleep
// checks inert while the shutdown teardown runs.
static bool powerOffInProgress = false;

#if FREEINK_CAP_TOUCH
static bool finishWifiSessionWithoutRestart() {
  if (!BoardConfig::hasTouch()) return false;

  // A software reset does not cycle externally powered touch/frontlight rails.
  // Shut down the network stack in place so those peripherals retain state.
  if (esp_sntp_enabled()) {
    esp_sntp_stop();
  }
  WiFi.mode(WIFI_OFF);
  delay(100);
  LOG_DBG("MAIN", "WiFi stopped without restart on touch device");
  return true;
}
#endif

static unsigned long lastInputTime = 0;

// Screens that block auto-sleep can hold one static image for as long as they
// run. Once input stops, power the panel down as sleep does; the next paint wakes it.
// The EEGO A4 does this on every screen, as its stock firmware does: its panel
// fuzzes and shows earlier screens when left powered. Its driver times the
// power-off itself, 500 ms after the last refresh, whatever the input does.
static void idleDisplayWhileAwake() {
  if (!BoardConfig::isEegoA4() && (!activityManager.preventAutoSleep() || millis() - lastInputTime < 30000)) return;
  RenderLock lock(RenderLock::Mode::Try);
  if (lock.ownsLock()) display.controllerIdle();
}

// A silent restart is internal maintenance, so the light must come back exactly
// as the user left it. SETTINGS.frontlightOn is the saved preference and
// legitimately diverges from the live state (a wake with Restore Light on Wake
// off leaves the light off while the saved "was on" preference is kept), so
// carry the live state across the reboot instead of re-deriving it from
// settings. Cleared with the magic in setup().
static void armSilentReboot(const uint32_t target) {
  silentRebootTarget = target;
  silentRebootPayload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  if (mappedInputManager.suppressPowerAfterRestart()) silentRebootPayload |= SILENT_REBOOT_SUPPRESS_POWER;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
}

// Returns instead of rebooting when sleep or power-off supersedes the reboot;
// callers keep running in that case.
static void silentRestartTo(const uint32_t target, const char* targetName) {
  if (deepSleepInProgress || powerOffInProgress) return;  // sleeping/powering off supersedes the heap-defrag reboot
#if FREEINK_CAP_TOUCH
  if (finishWifiSessionWithoutRestart()) return;
#endif
  armSilentReboot(target);
  LOG_DBG("MAIN", "Silent restart (target=%s)", targetName);
  // E-ink retains the previous frame until the target's first paint lands
  // (~2-3s). Without an overlay, users don't see the reboot and fire input
  // through to the new activity. On Home, Select on the default
  // selectorIndex=0 opens the most-recent book, looking like a trampoline back
  // to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestart() { silentRestartTo(SILENT_REBOOT_TARGET_HOME, "home"); }

void silentRestartToReader() { silentRestartTo(SILENT_REBOOT_TARGET_READER, "reader"); }

void silentRestartToSettings() { silentRestartTo(SILENT_REBOOT_TARGET_SETTINGS, "settings"); }

// Radio-entry variant of silentRestartTo(): runs on the way *into* a flow that
// brings a radio up (the WiFi web-server flows, the BLE pairing screen), so
// touch boards skip the reboot entirely (a software reset would cycle their
// externally powered touch/frontlight rails; they proceed into the flow on the
// current heap instead). Carries the deepSleep/powerOff guards that the radio
// reboot must honor, same as silentRestartTo. True when the reboot is armed;
// false when the host declined.
static bool silentRestartForRadioFlow(const uint32_t target, const char* targetName) {
  if (deepSleepInProgress || powerOffInProgress)
    return false;  // sleeping/powering off supersedes the heap-defrag reboot
#if FREEINK_CAP_TOUCH
  if (BoardConfig::hasTouch()) return false;
#endif
  armSilentReboot(target);
  LOG_DBG("MAIN", "Silent restart (target=%s)", targetName);
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
  return true;  // not reached: ESP.restart() does not return
}

void silentRestartToJoinNetwork() { silentRestartForRadioFlow(SILENT_REBOOT_TARGET_JOIN_NETWORK, "join-network"); }

void silentRestartToHotspot() { silentRestartForRadioFlow(SILENT_REBOOT_TARGET_HOTSPOT, "hotspot"); }

bool silentRestartToBleSettings() {
  return silentRestartForRadioFlow(SILENT_REBOOT_TARGET_BLE_SETTINGS, "ble-settings");
}

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress || powerOffInProgress) return;  // sleeping/powering off supersedes the storage handoff reboot
  armSilentReboot(SILENT_REBOOT_TARGET_HOME);
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void toggleFrontlight() {
#if FREEINK_CAP_FRONTLIGHT
  if (!Frontlight.present()) return;
  const bool lightOn = !Frontlight.isOn();
  Frontlight.setOn(lightOn);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
#endif
}

// Run a configured capacitive Home-key action. Returns true when something ran.
// Reader-only actions (Reader Menu) no-op outside the reader; Sleep and
// Screenshot are global. GO_HOME uses goHome() so the home screen re-renders.
void enterDeepSleep(bool fromTimeout);
void enterPowerOff();

// Global Home-key actions run before activity input. Reader-scoped actions are
// consumed by EpubReaderActivity; a single tap is inert on the device home
// screen, while double-tap and hold deliveries remain available there.
bool dispatchGlobalHomeButtonAction() {
  const auto action = mappedInputManager.homeButtonAction();
  if (action == HomeButtonAction::Ignore) return false;
  if (mappedInputManager.homeButtonGesture() == HomeButtonGesture::Tap && activityManager.isOnHomeScreen()) {
    return true;  // consume the frame without delivering the tap action
  }

  switch (action) {
    case HomeButtonAction::ToggleFrontlight:
      toggleFrontlight();
      return false;  // the frame may still carry ordinary input
    case HomeButtonAction::Refresh:
      LOG_DBG("MAIN", "Manual screen refresh triggered");
      if (!activityManager.handleForcedRefresh()) {
        RenderLock lock;
        renderer.displayBuffer(HalDisplay::HALF_REFRESH);
      }
      return false;
    case HomeButtonAction::Sleep:
      LOG_INF("MAIN", "Sleep triggered by Home-key shortcut");
      enterDeepSleep(false);
      return true;
    case HomeButtonAction::Screenshot: {
      RenderLock lock;
      ScreenshotUtil::takeScreenshot(renderer);
      return true;
    }
    case HomeButtonAction::GoBack:
      // The current activity gets first claim: in the reader this closes an
      // open popup/panel/toolbar sheet instead of leaving the book. At the top
      // of the stack it falls back to the home screen (mirroring the X4's
      // left-edge back swipe).
      if (activityManager.handleBackOnCurrent()) return true;
      activityManager.popActivity();
      return true;
    default:
      return false;
  }
}

// Applies the slide switch's position to the bound function at boot, on each
// change, and when its binding changes; the physical position stays the source
// of truth, as on stock.
void handleSlideSwitch() {
  static int appliedAction = -1;
  static int appliedOn = -1;
  if (!gpio.hasToggleSwitch()) return;
  // Compare the position, not the change edge: transfer loops poll input and
  // clear the edge before this runs.
  const bool on = gpio.isToggleSwitchOn();
  if (appliedAction == SETTINGS.slideSwitchAction && appliedOn == static_cast<int>(on)) return;
  appliedAction = SETTINGS.slideSwitchAction;
  appliedOn = on;
  switch (SETTINGS.slideSwitchAction) {
    case CrossPointSettings::SLIDE_SWITCH_NIGHT_MODE:
      if ((SETTINGS.screenInverted != 0) == on) return;
      SETTINGS.screenInverted = on ? 1 : 0;
      break;
    case CrossPointSettings::SLIDE_SWITCH_TOUCH_CONTROLS:
      if ((SETTINGS.touchReaderControls != CrossPointSettings::TOUCH_READER_OFF) == on) return;
      SETTINGS.touchReaderControls = on ? CrossPointSettings::TOUCH_READER_ON : CrossPointSettings::TOUCH_READER_OFF;
      break;
    default:
      // Also compare the saved state: setup() lit the light from the switch
      // without updating it.
      if (!Frontlight.present() || (Frontlight.isOn() == on && (SETTINGS.frontlightOn != 0) == on)) return;
      Frontlight.setOn(on);
      SETTINGS.frontlightOn = on ? 1 : 0;
      break;
  }
  SETTINGS.saveToFile();
  activityManager.requestUpdate();
  LOG_INF("SWITCH", "Slide switch %s", on ? "on" : "off");
}

bool handleX4ProFrontlightDoubleClick() {
  // Window ownership moved into MappedInputManager (soak-fix7 JFhK): the
  // manager holds the first release out of the served mask until the window
  // resolves, so Sleep/Force-Refresh handlers cannot fire on an ambiguous
  // click. This consumes only the resolved double-click verdict. The ACTION
  // is upstream's doublePwrBtn selector (ported action surface): Frontlight
  // toggles the light; the other SHORT_PWRBTN actions run their loop-path
  // equivalents on the double-click (Sleep / ForceRefresh; Footnotes and
  // PWR_CONFIRM are reader-activity actions with no global equivalent, so
  // they fall back to Frontlight).
  if (mappedInputManager.consumePowerDoubleClick()) {
    const uint8_t action = SETTINGS.doublePwrBtn;
    switch (action) {
      case CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH:
        LOG_DBG("MAIN", "Power double-click: manual refresh");
        if (!activityManager.handleForcedRefresh()) {
          RenderLock lock;
          renderer.displayBuffer(HalDisplay::HALF_REFRESH);
        }
        return true;
      case CrossPointSettings::SHORT_PWRBTN::SLEEP:
        LOG_INF("MAIN", "Power double-click: sleep");
        enterDeepSleep(false);
        return true;
      case CrossPointSettings::SHORT_PWRBTN::IGNORE:
        return true;  // window resolved but the action is disabled: consume it
      default:
        toggleFrontlight();
        return true;
    }
  }
  return false;
}

// Bluetooth page turner (lib/BlePageTurner): what the module may ask of this firmware. The module
// owns the radio; loop() tells it what is on screen, and the screen changes and sleep ask it to stop.
namespace pageturner {
std::atomic<bool> holdsCpu{false};

bleturner::Heap heap() {
  const auto h = HalMemory::getInternalHeap();
  return {h.freeBytes, h.largestBlockBytes};
}

// Runs on the radio's start task. Only TRIES the render lock: the render task can hold it through a
// chapter build that is waiting for this very radio.
bool releaseCaches() {
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) return false;
  fontCacheManager.releaseSdFontCaches();
  return true;
}

bool deliver(const bleturner::Action action) {
  switch (action) {
    case bleturner::Action::NextPage:
      return activityManager.remoteTurn(true, false);
    case bleturner::Action::PrevPage:
      return activityManager.remoteTurn(false, false);
    case bleturner::Action::NextChapter:
      return activityManager.remoteTurn(true, true);
    case bleturner::Action::PrevChapter:
      return activityManager.remoteTurn(false, true);
    case bleturner::Action::Confirm:
      return activityManager.remoteClick(RemoteButton::Confirm);
    case bleturner::Action::Back:
      return activityManager.remoteClick(RemoteButton::Back);
    case bleturner::Action::ReaderMenu:
      return activityManager.remoteShortcut(true);
    case bleturner::Action::SaveQuote:
      return activityManager.remoteShortcut(false);
    case bleturner::Action::None:
      return false;
  }
  return false;
}

bool yieldForRadio() { return true; }        // the reader keeps no parser alive between pages
bool fileTransferActive() { return false; }  // file transfer is a screen of its own: the radio is off there
void restartIntoBook() { silentRestartToReader(); }
bool restartIntoPairing() { return silentRestartToBleSettings(); }

// The radio needs a steady clock while it is up or changing state.
void holdFullSpeed(const bool hold) {
  holdsCpu.store(hold);
  if (hold) powerManager.setPowerSaving(false);
}

void log(const bool error, const char* format, va_list args) {
#ifdef ENABLE_SERIAL_LOG
  if (!error && LOG_LEVEL < 1) return;
  char line[160];
  vsnprintf(line, sizeof(line), format, args);
  logPrintf(error ? "ERR" : "INF", "BLE", "%s", line);
#else
  (void)error;
  (void)format;
  (void)args;
#endif
}

const bleturner::Host host{
    heap,          releaseCaches, deliver, yieldForRadio, fileTransferActive, restartIntoBook, restartIntoPairing,
    holdFullSpeed, log,           nullptr};
}  // namespace pageturner

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";
constexpr char SLEEP_FRAME_TMP[] = "/.crosspoint/sleep_frame.bin.tmp";

static void saveSleepFrameBuffer() {
  const uint8_t* fb = renderer.getFrameBuffer();
  const size_t fbSize = renderer.getBufferSize();
  const uint32_t newHash = sleepFrameAdler32(fb, fbSize);

  // Skip the rewrite when the on-disk frame is unchanged (SD wear dedup).
  // A file of any other size (e.g. a pre-trailer file from before an OTA)
  // falls through to the full rewrite and self-heals.
  if (Storage.exists(SLEEP_FRAME_FILE)) {
    HalFile existing;
    if (Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, existing) && existing.size() == fbSize + sizeof(uint32_t) &&
        existing.seek(fbSize)) {
      uint8_t stored[sizeof(uint32_t)];
      if (existing.read(stored, sizeof(stored)) == static_cast<int>(sizeof(stored))) {
        uint32_t storedHash;
        memcpy(&storedHash, stored, sizeof(storedHash));
        if (storedHash == newHash) {
          LOG_DBG("SLP", "Sleep frame unchanged, skipping write");
          return;
        }
      }
    }
  }

  // Stage the full new frame (framebuffer + 4-byte Adler-32 trailer) beside
  // the current file, synced and closed, BEFORE touching the destination.
  // The panel already shows the new sleep screen, so the on-disk baseline
  // must never outlive its match: any detected staging failure (open,
  // short write, failed sync/close) drops the old frame as well, leaving
  // no-frame sleep — the safe direction. Publication is one replace
  // (remove + rename under the storage mutex), so a power cut can only
  // leave the old frame, the complete new temp, or neither — never a torn
  // file. A power cut DURING staging (undetectable afterwards) can leave a
  // stale-but-valid baseline that quick-resume restores; accepted, since
  // the alternative destroys the old frame before the new one exists.
  // Layout: [<framebuffer bytes> | <4-byte Adler-32 of the framebuffer>].
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_TMP, file)) {
    Storage.remove(SLEEP_FRAME_FILE);
    return;
  }
  const size_t fbWritten = file.write(fb, fbSize);
  uint8_t trailer[sizeof(uint32_t)];
  memcpy(trailer, &newHash, sizeof(trailer));
  const size_t trailerWritten = file.write(trailer, sizeof(trailer));
  file.flush();
  const bool synced = file.sync();
  const bool closed = file.close();
  if (fbWritten != fbSize || trailerWritten != sizeof(trailer) || !synced || !closed) {
    // With the trailer appended, up to 3 missing framebuffer bytes would read
    // back as trailer bytes; a failed sync/close could leave torn tmp data.
    // Never install such a file.
    LOG_ERR("SLP", "Bad sleep-frame tmp write (%u/%u + %u/4, sync=%d close=%d)", (unsigned)fbWritten, (unsigned)fbSize,
            (unsigned)trailerWritten, synced, closed);
    Storage.remove(SLEEP_FRAME_TMP);
    Storage.remove(SLEEP_FRAME_FILE);
    return;
  }
  if (!Storage.replaceFile(SLEEP_FRAME_TMP, SLEEP_FRAME_FILE)) {
    LOG_ERR("SLP", "Could not install sleep frame");
    Storage.remove(SLEEP_FRAME_TMP);
    return;
  }
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t fileSize = file.size();
  const bool hasTrailer = fileSize == bufferSize + sizeof(uint32_t);
  if (fileSize != bufferSize && !hasTrailer) {
    // Neither legacy (framebuffer-only) nor trailer format: treat as corrupt.
    file.close();
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  bool valid = bytesRead == bufferSize;
  if (valid && hasTrailer) {
    // Validate the trailer so a corrupted payload (bit rot, USB host edit)
    // is dropped instead of being restored on quick resume.
    uint8_t stored[sizeof(uint32_t)];
    valid = file.read(stored, sizeof(stored)) == static_cast<int>(sizeof(stored));
    if (valid) {
      uint32_t storedHash;
      memcpy(&storedHash, stored, sizeof(storedHash));
      valid = storedHash == sleepFrameAdler32(display.getFrameBuffer(), bufferSize);
    }
  }
  file.close();
  if (!valid) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  // The file is kept: the next saveSleepFrameBuffer() compares hashes against
  // it, and every non-quick-resume path removes it (see the stale-frame kill
  // sites around this file's other Storage.remove calls).
  return true;
}

// Stage the shutdown cover for the power off screen while the book is still
// available; at wake it is only read back and painted. requireTimerEnabled
// gates staging on the auto power off setting for deep-sleep entry; manual
// power off passes false. Only modes whose shutdown screen shows the staged
// cover (COVER, or COVER_CUSTOM from the reader) pay for cover generation;
// renderShutdownScreen falls back per sleepScreen otherwise.
static void stageAutoPowerOffCover(bool requireTimerEnabled) {
  APP_STATE.autoPowerOffCoverBmpPath.clear();
  if (requireTimerEnabled && SETTINGS.getAutoPowerOffMs() == 0) return;
  const auto sleepMode = static_cast<CrossPointSettings::SLEEP_SCREEN_MODE>(SETTINGS.sleepScreen);
  const bool coverShown =
      sleepMode == CrossPointSettings::SLEEP_SCREEN_MODE::COVER ||
      (sleepMode == CrossPointSettings::SLEEP_SCREEN_MODE::COVER_CUSTOM && APP_STATE.lastSleepFromReader);
  if (!coverShown) return;
  if (APP_STATE.openEpubPath.empty()) return;
  std::string coverPath;
  if (SleepActivity::resolveCoverBmpPath(renderer, APP_STATE.openEpubPath, coverPath)) {
    APP_STATE.autoPowerOffCoverBmpPath = std::move(coverPath);
  }
}

// Set while a sleep is in progress once its WiFi join has failed.
static bool sleepJoinFailed = false;

// The saved networks to try at sleep, best first, at most two. One saved
// network is tried directly. With several, a scan finds which are in range:
// the last-used one comes first, then the strongest. The scan costs a few
// seconds but avoids waiting out the join deadline on a network that is not there.
static std::vector<WifiCredential> pickSleepNetworks() {
  std::vector<WifiCredential> picked;
  if (WIFI_STORE.getCredentialCount() <= 1) {
    if (auto only = WIFI_STORE.getCredentialAt(0)) picked.push_back(std::move(*only));
    return picked;
  }
  const std::string last = WIFI_STORE.getLastConnectedSsid();
  std::vector<std::pair<int32_t, WifiCredential>> inRange;
  const int16_t found = WiFi.scanNetworks();
  for (int16_t i = 0; i < found; i++) {
    auto cred = WIFI_STORE.findCredential(WiFi.SSID(i).c_str());
    if (!cred) continue;
    // A network can be listed once per access point; keep its strongest entry.
    const int32_t rssi = cred->ssid == last ? INT32_MAX : WiFi.RSSI(i);
    const auto same = std::find_if(inRange.begin(), inRange.end(),
                                   [&](const auto& entry) { return entry.second.ssid == cred->ssid; });
    if (same == inRange.end()) {
      inRange.emplace_back(rssi, std::move(*cred));
    } else if (rssi > same->first) {
      same->first = rssi;
    }
  }
  WiFi.scanDelete();
  for (size_t i = 0; i < inRange.size() && i < 2; i++) {
    const auto best = std::max_element(inRange.begin(), inRange.end(),
                                       [](const auto& a, const auto& b) { return a.first < b.first; });
    picked.push_back(std::move(best->second));
    best->first = INT32_MIN;  // taken
  }
  return picked;
}

// Joins a saved network for work done on the way into sleep.
// Bounded by a 10-second deadline per network, two networks at most, and
// skipped below 20% battery; every reason
// for not connecting is logged, because sleep itself never reports a failure.
static bool joinWifiForSleep(const bool showPopup) {
  if (WiFi.status() == WL_CONNECTED) return true;
  // Plugin delivery and book sync both call this; a failed join is not repeated in the same sleep.
  if (sleepJoinFailed) return false;
  sleepJoinFailed = true;
  // A failed reading is not a low battery: only a known low level skips the join.
  uint16_t battery = 0;
  if (!powerManager.readBatteryPercentage(battery)) {
    LOG_INF("SLP", "Battery level unreadable; joining WiFi anyway");
  } else if (battery < 20) {
    LOG_INF("SLP", "Sleep WiFi join skipped: battery %u%% is below 20%%", battery);
    return false;
  }
  // Sleep can be the first WiFi use since boot or deep-sleep wake.
  WIFI_STORE.loadFromFile();
  if (showPopup) GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  WiFi.mode(WIFI_STA);
  const std::vector<WifiCredential> networks = pickSleepNetworks();
  if (networks.empty()) {
    LOG_INF("SLP", "Sleep WiFi join skipped: no saved network in range");
    return false;
  }
  // A network can be in range and still refuse the join (changed password, weak
  // signal), so a second saved network gets one attempt.
  // Same preparation as the WiFi screen's connect: no SDK-stored network, a
  // clean station state after the scan, and the strongest access point of a
  // network that has several.
  WiFi.persistent(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  for (const WifiCredential& network : networks) {
    LOG_INF("SLP", "Joining %s", network.ssid.c_str());
    WiFi.disconnect(true, true);
    delay(100);
    WiFi.begin(network.ssid.c_str(), network.password.c_str());
    const unsigned long joinDeadline = millis() + 10000;
    while (WiFi.status() != WL_CONNECTED && millis() < joinDeadline) {
      delay(100);
    }
    if (WiFi.status() == WL_CONNECTED) break;
    LOG_INF("SLP", "Join of %s timed out (status %d)", network.ssid.c_str(), static_cast<int>(WiFi.status()));
  }
  if (WiFi.status() != WL_CONNECTED) return false;
  // Modem sleep can stall requests for seconds; the radio is torn down right after this work.
  WiFi.setSleep(false);
  trustedtime::startSync();  // snap the clock floor while the network is up
  sleepJoinFailed = false;
  return true;
}

constexpr pluginevents::DrainLimits SLEEP_DRAIN_LIMITS{4, 15000};

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now — over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it — the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is skipped on low battery. After joining, the drain runs within
// SLEEP_DRAIN_LIMITS; blocking SDK DNS/TCP connect can exceed its deadline.
// A failed join or delivery keeps the previous image, and queued events retry
// on the next drain (at-least-once). The caller's WiFi shutdown tears the
// radio down either way. Deferrable events already queued (reader.exit) ride
// along in the same drain.
static void deliverSleepPluginEvents(const bool allowNetwork) {
  // Activity-owned state must be queued before sleep.enter and before this
  // same-sleep drain. The hook is idempotent with ordinary activity teardown.
  activityManager.prepareForSleep();

  // Sleeping straight out of a book is the common flow, but the reader's own
  // reader.exit only fires later, inside goToSleep() — after this drain. Carry
  // the book and progress on sleep.enter itself so a sync handler bound to it
  // pushes current progress on THIS connection, not the next one.
  pluginevents::Var vars[3];
  size_t varCount = 0;
  char percent[8];
  char endPercent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
    vars[varCount++] = {"end_percent", endPercent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  if (!allowNetwork) {
    LOG_INF("SLP", "Sleep events not delivered: network not allowed");
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
    return;
  }
  // Any connect-flagged queued event justifies the join, not only
  // sleep.enter: reader.session is queued while reading and delivered on this
  // same sleep, and a progress-sync plugin usually subscribes to it alone.
  if (!pluginevents::wantsConnectAny()) {
    LOG_INF("SLP", "Sleep events not delivered: no queued event asks for a connection");
    return;
  }
  if (joinWifiForSleep(true)) pluginevents::drain(&renderer, 4, SLEEP_DRAIN_LIMITS);
}

// Sync On Sleep: syncs the book the reader was showing. Runs after the sleep
// screen is up, so the reader's memory is free and nothing is drawn afterwards.
static void syncBookOnSleep(const bool allowNetwork) {
  if (!syncEngine::sleepSyncPending()) return;
  if (!allowNetwork) {
    LOG_INF("SLP", "Sync on sleep skipped: network not allowed");
    return;
  }
#if FREEINK_DEVICE_PICCO
  // The USB charge strip redraws from the framebuffer, which the sync borrows.
  if (gpio.isUsbConnected()) {
    LOG_INF("SLP", "Sync on sleep skipped on USB power");
    return;
  }
#endif
  if (!joinWifiForSleep(false)) return;
  {
    RenderLock lock;
    GfxRenderer::FrameBufferLoan loan(renderer);
    if (!syncEngine::prepareSleepSync()) return;
  }
  // Other boards run the network without the render lock, as the manual sync does.
#if defined(CONFIG_IDF_TARGET_ESP32C3) && CONFIG_IDF_TARGET_ESP32C3
  RenderLock lock;
  GfxRenderer::FrameBufferLoan loan(renderer);
#endif
  syncEngine::syncOnSleep();
}

#if FREEINK_DEVICE_PICCO
// Charge strip along the bottom of the retained sleep screen.
static void drawSleepChargeStrip(const bool charging, const uint16_t percent) {
  RenderLock lock;
  const int h = renderer.getLineHeight(SMALL_FONT_ID) + 12;
  const int y = renderer.getScreenHeight() - h;
  renderer.fillRect(0, y, renderer.getScreenWidth(), h, false);
  char text[48];
  snprintf(text, sizeof(text), "%s  %u%%", charging ? tr(STR_CHARGING) : tr(STR_CHARGED), percent);
  renderer.drawCenteredText(SMALL_FONT_ID, y + 6, text);
  if (!renderer.displayRetainedGrayscaleOverlay(0, y, renderer.getScreenWidth(), h)) {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
}

// Shows the charge strip while the power HAL holds sleep on USB power, and
// removes it again if USB goes away. Returns true when the power button ended
// the hold.
static bool holdSleepWhileUsbPowered() {
  if (!gpio.isUsbConnected()) return false;
  // Keep the sleep frame so unplugging can remove the strip. 48 KB of PSRAM,
  // freed when the hold ends.
  const size_t frameSize = renderer.getBufferSize();
  auto* const sleepFrame = static_cast<uint8_t*>(heap_caps_malloc(frameSize, MALLOC_CAP_SPIRAM));
  if (sleepFrame) memcpy(sleepFrame, renderer.getFrameBuffer(), frameSize);
  const bool buttonPressed = powerManager.holdWhileUsbPowered(gpio, drawSleepChargeStrip);
  if (!buttonPressed) {
    RenderLock lock;
    if (sleepFrame) memcpy(renderer.getFrameBuffer(), sleepFrame, frameSize);
    const int h = renderer.getLineHeight(SMALL_FONT_ID) + 12;
    const int y = renderer.getScreenHeight() - h;
    if (!renderer.displayRetainedGrayscaleOverlay(0, y, renderer.getScreenWidth(), h, true) && sleepFrame) {
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    }
  }
  heap_caps_free(sleepFrame);
  return buttonPressed;
}
#endif

// Enter deep sleep mode
void enterDeepSleep(bool fromTimeout = false) {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();

  // Light off first: plugin delivery and Sync On Sleep below can hold the device
  // awake for a long time. SETTINGS.frontlightOn keeps the preference for wake.
  Frontlight.setOn(false);

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

  // Stop Bluetooth before plugin delivery can start WiFi; a timeout defers delivery.
  deepSleepInProgress = true;
  const bool bluetoothStopped = bleturner::beforeSleep(2000);
  if (!bluetoothStopped) LOG_ERR("SLP", "Bluetooth did not stop; deferring sleep-event delivery");
  sleepJoinFailed = false;
  deliverSleepPluginEvents(bluetoothStopped);

  const bool isQuickResumeSleep =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
  // it visible until the first useful reader or home paint replaces it.
  APP_STATE.showBootScreen = false;

  stageAutoPowerOffCover(true);

  APP_STATE.saveToFile();
  // Frontlight changes are persisted at lifecycle boundaries only (never while
  // the user drags a slider): this is the sleep boundary, before the panel is
  // driven down and the SD card is torn down.
  frontlight::persistIfDirty();

  activityManager.goToSleep(fromTimeout);

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  syncBookOnSleep(bluetoothStopped);

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#if FREEINK_DEVICE_PICCO
  const bool wakeOnHeldButton = holdSleepWhileUsbPowered();
#else
  const bool wakeOnHeldButton = false;
#endif

  halTiltSensor.deepSleep();
  display.deepSleep();
  // prepareForDeepSleep() drains the SD debug log sink and then unmounts the
  // card, so any line emitted after it is buffered with no writer: the
  // append path's lazy reopen fails on the unmounted card, the sink keeps
  // the bytes in RAM, and the power cut discards them — the log ends
  // mid-sequence. Emit the last sleep-boundary line before the teardown and
  // force a second non-debounced drain right after it (an empty buffer costs
  // zero SD work; this also retries the single-shot drain inside
  // prepareForDeepSleep if that one write hit a busy card).
  LOG_DBG("MAIN", "Entering deep sleep");
  logfile::flushAndCloseLogFile();
  Storage.prepareForDeepSleep();

  uint64_t autoPowerOffUs = 0;
  if (const uint32_t apOffMs = SETTINGS.getAutoPowerOffMs(); apOffMs > 0) {
    autoPowerOffUs = static_cast<uint64_t>(apOffMs) * 1000ULL;
    // Stage the stock-parity shutdown marker at sleep entry so it survives
    // even if the timer wake crashes before the setup()-side re-stage.
    // Non-timer wakes suppress it below before takeLastShutdownKind().
    powerManager.stageAutoPowerOff();
  }
  powerManager.startDeepSleep(gpio, autoPowerOffUs, wakeOnHeldButton);
}

// Manual power off: render the shutdown screen, then cut power. Unlike deep
// sleep there is no wake timer — the next power-button press is a normal cold
// boot (same next-boot state as the auto power off shutdown).
void enterPowerOff() {
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for shutdown preparation
  // Snapshot the from-reader context BEFORE teardown: shutdown() empties the
  // activity stack, so isReaderActivity() would always be false afterwards
  // and COVER_CUSTOM / resume context would be lost (Copilot+CodeRabbit,
  // PR #107). Also latch the shutdown FIRST so a WiFi activity's onExit()
  // cannot silentRestart() its way into a reboot instead of a power-off.
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();
  powerOffInProgress = true;
  // Run the outgoing activity's onExit() — enterPowerOff() is reachable from
  // ANY activity, and this is what commits the reader's session state
  // (progress flush, stats commit) exactly like goToSleep() does before
  // replaceActivity() (review B2 / user directive, PR #107). The reader's
  // own exit path flushes progress via the saver.
  activityManager.shutdown();
  // Belt-and-braces: any capture that raced the exit above still lands.
  progressManager.flushNow();
  // COVER_CUSTOM branch reads this; the timer-wake path reads the value
  // persisted at deep-sleep entry instead.
  stageAutoPowerOffCover(false);
  {
    RenderLock lock;
    SleepActivity::renderShutdownScreen(renderer);  // Clears APP_STATE.autoPowerOffCoverBmpPath after paint
  }
  // Persist the post-off state: splashless wake on the next power-button
  // press, and no stale staged cover path in the settings file.
  APP_STATE.showBootScreen = false;
  APP_STATE.saveToFile();
  // Power-off boundary for the same deferred frontlight persistence as sleep.
  frontlight::persistIfDirty();
  // A stale Quick Resume frame must not replace the shutdown screen on the
  // next boot.
  Storage.remove(SLEEP_FRAME_FILE);

  // Same teardown as enterDeepSleep(): the modem power domain must not be
  // held alive across the rail cut.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

  // Park the panel BEFORE the sink cuts its rail: the SSD1677 must receive its
  // deep-sleep command while the rail that powers it is still up (same ordering
  // rule as enterDeepSleep(); CodeRabbit finding).
  display.deepSleep();
  // Drain the SD debug log sink and release its append handle before the rail
  // cut (same non-debounced drain as deep sleep); an empty buffer costs zero
  // SD operations.
  logfile::flushAndCloseLogFile();
  LOG_INF("MAIN", "Powering off");
  // Stock-parity shutdown marker (ghidra_poweroff_report.md): record WHY we are
  // powering off in RTC slow RAM; the next boot reports + clears it.
  powerManager.stageUserPowerOff();
  powerManager.enterPowerOffSleep(gpio);  // [[noreturn]]
}

void setupDisplayAndFonts(bool seamless = false) {
#if !FREEINK_MCU_C3
  // C3 resolves its controller in HalGPIO::begin() before SPI claims the
  // display pins. X4 Pro skips that C3-only path, so probe here before
  // display.begin() selects and initializes its panel driver.
  static bool controllerResolved = false;
  if (!controllerResolved) {
    controllerResolved = true;
    if (freeink::applyXteinkDisplayController()) {
      LOG_DBG("MAIN", "Panel controller: UltraChip UC81xx variant detected");
    }
  }
#endif

  display.begin(seamless);
  {
    uint8_t levels[4];
    display.imageGrayLevels(levels);
    setPanelGrayLevels(levels);
  }
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(ATKINSON_HN_14_FONT_ID, atkinson_hn14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(ATKINSON_HN_12_FONT_ID, atkinson_hn12FontFamily);
  renderer.insertFont(ATKINSON_HN_16_FONT_ID, atkinson_hn16FontFamily);
  renderer.insertFont(ATKINSON_HN_18_FONT_ID, atkinson_hn18FontFamily);
  // NOTOSANS_* are macro aliases of the ATKINSON_HN_* IDs (implicit migration
  // for existing settings), so the registrations above already cover them.
#endif  // OMIT_FONTS
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);

  sdFontSystem.begin(renderer, smallFontFamily, ui10FontFamily, ui12FontFamily);

  // Native-TTF reader font discovery (design §14.1): gated so PSRAM-less
  // builds never scan or allocate for the native-TTF path. MUST run before
  // the UI-fallback sync — update()'s ensureLoaded() needs a scanned
  // manifest, otherwise it records a failed load and the fallback never
  // registers until the next settings/reader lifecycle event.
#if defined(CROSSPOINT_TTF_READER)
  freeink::book::fontLoader.begin();
  // Select the reader family BEFORE the first ensureLoaded(): the UI-fallback
  // sync below triggers the session's first load, and an unselected loader
  // loads families_[0] — so the boot stack probe measured (and cached its
  // verdict for) a family the reader never opens. Every book open then
  // re-probed into the fragmented post-open heap (MaxAlloc ~45-63 KB < the
  // 57 KB probe stack) and failed closed = unhinted text for the whole
  // session (design 2026-10-22-hint-probe-boot-family.md, soak F1). Mirrors
  // the reader's own selection in TtfBookRuntime::makeLayoutParams.
  freeink::book::fontLoader.selectFamily(
      SETTINGS.readerFontEngine == CrossPointSettings::READER_ENGINE_TTF ? SETTINGS.ttfFontFamilyName : "");
#endif

#if CROSSPOINT_TTF_UI_FALLBACK
  // TTF-backed CJK/script UI fallback (design §14.6): register the active
  // TTF family at the UI sizes when it covers scripts the built-ins lack.
  // Re-synced from the settings screens / reader entry like sdFontSystem.
  freeink::book::ttfUiFallback.update(renderer);
#endif

  LOG_DBG("MAIN", "Fonts setup");
}

// loopTask override: ALL rendering runs on the loop task since the Adobe CFF
// engine (faster; chosen over the old "freetype" CFF engine, SDK PR #29/#30)
// interprets charstrings with an unbounded, multi-KB caller stack. 40KB is
// the EPub-InkPlate-proven size for the Adobe engine on ESP32; 48KB adds
// margin for the reader's ChapterLayout rebuild + paint on top of it.
// Replaces the ActivityManagerRender task (16KB) — net task-stack budget
// unchanged, one fewer task, no cross-task FreeType calls. Rebuilds are
// UX-modal anyway ("Indexing" popup), so blocking the loop is accepted.
SET_LOOP_TASK_STACK_SIZE(49152)

void setup() {
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  const uint32_t profSetupEntryMs = millis();
#endif
  BoardConfig::holdPowerRails();

  // ADR 2026-11-07 §14: the SDK recovery hatch — hold the board combo
  // (Power + Next on the X4 Pro, Back + Up on ADC-ladder boards) at reset and
  // the bootloader is repointed at the stable slot before any subsystem can
  // interfere. Self-contained: constructs its own InputManager, no-ops unless
  // the combo is held, slot 0 holds a valid image, and we are not slot 0.
  // Simulator builds have no bootloader slot table to repoint (see include).
#if !defined(SIMULATOR)
  freeink::recovery::checkBootCombo();
#endif

#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Development builds preserve reliable early CDC logs; release builds let
  // enumeration proceed asynchronously so users do not pay this startup cost.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  LOG_INF("PROF", "phase=wake_to_setup dur=%lu", static_cast<unsigned long>(millis() - profSetupEntryMs));
#endif

  HalSystem::begin();
#if defined(BOARD_HAS_PSRAM)
  // The ESP32-S3 Arduino framework's early system-init (priority 99) calls
  // psramInit() during boot, but on some X4 Pro boards it fails silently
  // (esp_psram_init returns an error), leaving spiramDetected=false and
  // psramFound()=false. The result is heap_caps_malloc(MALLOC_CAP_SPIRAM)
  // returns nullptr, which silently disables the ZipFileCache and other
  // PSRAM-backed buffers -- turning a 380 KB DRAM ceiling into a death by
  // a thousand SD re-reads during section building.
  // Retry psramInit() here, after the SDMMC peripheral clocks are up but
  // before any PSRAM allocation is attempted.
  if (!psramFound()) {
    const bool ok = psramInit();
    if (ok) {
      // psramInit() only sets the spiramDetected flag; psramAddToHeap()
      // actually registers PSRAM with the heap allocator so heap_caps_malloc
      // with MALLOC_CAP_SPIRAM can use it.
      psramAddToHeap();
    }
    LOG_INF("SYS", "PSRAM init: %s (free=%u bytes)", ok ? "OK" : "FAILED", ESP.getFreePsram());
  }
#endif
  g_psram_free_at_boot = ESP.getFreePsram();
  logMemAt("boot");
  // checkPanic() clears the watchdog capture marker after a successful SD
  // dump, so retain the boot classification for the later activity route.
  bootRebootedFromPanic = HalSystem::isRebootFromPanic();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_MAX) ? silentRebootTarget : 0;
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  const bool suppressRestartPower = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_SUPPRESS_POWER) != 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootPayload = 0;

  gpio.begin();
  powerManager.begin();
  progressManager.begin();

  // Board TX-power ceiling. It can only be set once WiFi has started, so it is
  // applied on every STA/AP start rather than at each place that brings WiFi up.
  if (BoardConfig::ACTIVE.wifiMaxTxPower != 0) {
    const auto applyTxCap = [](arduino_event_id_t, arduino_event_info_t) {
      const esp_err_t err = esp_wifi_set_max_tx_power(static_cast<int8_t>(BoardConfig::ACTIVE.wifiMaxTxPower));
      if (err != ESP_OK) LOG_ERR("WIFI", "TX power cap failed: %d", err);
    };
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_STA_START);
    WiFi.onEvent(applyTxCap, ARDUINO_EVENT_WIFI_AP_START);
  }

  // Determine the wake cause BEFORE consuming the shutdown marker: if the
  // previous session staged an auto-off marker at sleep entry but the user
  // interrupted the dwell (button wake), suppress the marker so the boot log
  // and downstream routing don't treat a user-interrupted sleep as a clean
  // power-off.
  const auto wakeupReason = gpio.getWakeupReason();
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  LOG_INF("PROF", "phase=wake_reason dur=%lu reason=%d", static_cast<unsigned long>(millis() - profSetupEntryMs),
          static_cast<int>(wakeupReason));
#endif
  if (wakeupReason != HalGPIO::WakeupReason::Timer && SETTINGS.getAutoPowerOffMs() > 0) {
    // Non-timer wake with auto-off configured: the staged auto-off marker is a
    // false positive — suppress it before takeLastShutdownKind() reads it.
    powerManager.clearShutdownMarker();
  }

  // Stock-parity shutdown marker (ghidra_poweroff_report.md): if the previous
  // session ended in a power off (manual or auto), RTC slow RAM carries the
  // magic + reason byte. Read + clear exactly once per boot and log it.
  const auto lastShutdown = HalPowerManager::takeLastShutdownKind();
  if (lastShutdown != HalPowerManager::ShutdownKind::None) {
    LOG_INF("MAIN", "Previous session ended in a clean power off (%s)",
            lastShutdown == HalPowerManager::ShutdownKind::AutoOff ? "auto-power-off" : "user power-off");
  }
  // Sample the wake hold now — a click wake is released within milliseconds of
  // boot — but defer the sleep-or-boot decision until SETTINGS is loaded below:
  // click-to-wake is a setting, and an X4 battery power-off cuts all power, so
  // only SD state survives to the next boot.
  // Deep-sleep wakes skip verification: the EXT1/GPIO wake source armed at sleep
  // entry only fires on a real power-button press, but the press is already
  // released by the time verifyPowerButtonWakeup() samples (chip reset +
  // begin() work delay) — so a held-stability check would eat every short click
  // wake. Only the post-power-off (cold-boot) path actually has a held button to
  // verify, and that's the ghost-wake debounce the SETTINGS check covers.
  // Metalio boots after the button is released, so it also skips the check.
  // Upstream #4765 generalizes the fork's EEGO 400 ms hold through the shared
  // PowerButtonInput::LONG_PRESS_MS (also 400 ms); keep the fork's deep-sleep
  // and Metalio carve-outs on top of upstream's verification.
  constexpr unsigned long WAKE_HOLD_MS = PowerButtonInput::LONG_PRESS_MS;
  const bool wakeHoldVerified = wakeupReason != HalGPIO::WakeupReason::PowerButton || gpio.wokeFromDeepSleep() ||
                                BoardConfig::isMetalioEInk4() || gpio.verifyPowerButtonWakeup(WAKE_HOLD_MS);

  // X4 Pro and X4 Classic both map BTN_UP to GPIO0 — an ESP32-S3 boot strap — so
  // gate recovery on the non-strap Down key (GPIO7) to avoid a stuck-in-recovery loop.
  const auto recoveryButton = (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? MappedInputManager::Button::Down
                                                                                     : MappedInputManager::Button::Up;
  // The Picco has no second app slot to flash into (partitions_picco.csv).
  bootRecoveryFirmwareMode = wakeupReason == HalGPIO::WakeupReason::PowerButton && !BoardConfig::isPaperMono() &&
                             !BoardConfig::isPicco() && mappedInputManager.isPressed(recoveryButton);

  halTiltSensor.begin();
  halClock.begin();

#if FREEINK_DEVICE_X4 || FREEINK_DEVICE_X3
  LOG_INF("MAIN", "Hardware detect: %s", gpio.deviceIsX3() ? "X3" : "X4");
#else
  LOG_INF("MAIN", "Device: %s", BoardConfig::ACTIVE.name);
#endif

  // Surface RTC availability, the system epoch the zone resolver will use, and
  // the IANA id / cached offset driving the first render. The epoch here comes
  // straight from HalClock::begin()'s RTC seed, so it is wall-clock time on
  // boards with an RTC and a seconds-since-boot counter on boards without.
  {
    const time_t bootEpoch = time(nullptr);
    char rtcBuf[16] = "--:--";
    uint8_t rh = 0, rm = 0;
    if (halClock.getTime(rh, rm)) {
      snprintf(rtcBuf, sizeof(rtcBuf), "%02u:%02u", rh, rm);
    }
    LOG_INF("CLK", "boot: rtcAvailable=%d rtcLocal=%s sysEpoch=%lld tzId='%s' tzOffsetMin=%d hasBeenSynced=%u",
            halClock.isAvailable() ? 1 : 0, rtcBuf, static_cast<long long>(bootEpoch), SETTINGS.clockTimeZoneId,
            static_cast<int>(SETTINGS.clockTzOffsetMin), static_cast<unsigned>(SETTINGS.clockHasBeenSynced));
  }

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  HalSystem::checkPanic();

  APP_STATE.loadFromFile();
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const bool isPersistedSleepWake = isSleepWake && !APP_STATE.showBootScreen;

  if (bootRecoveryFirmwareMode) {
    LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)",
            (BoardConfig::isX4Pro() || BoardConfig::isX4Classic()) ? "DOWN" : "UP");
  }

  // Touch boards default the reader menu to the toolbar overlay instead of the
  // full-screen list. Seeded before the load: fromJson() falls back to the
  // in-memory value only when the file carries no readerMenuStyle key, so a
  // user's saved choice (either style) still wins.
  if (gpio.hasTouch()) {
    SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
  }
  SETTINGS.loadFromFile();
  // SD debug log (Settings → System, default OFF): apply the persisted state
  // once storage is up; the file opens lazily on the first flush.
  logfile::setLogFileEnabled(SETTINGS.sdDebugLog != 0);

  // Auto power off: the dwell timer woke us, so the sleep entry's staged marker
  // was consumed above as a genuine AutoOff shutdown. Re-stage it for the next
  // boot so the downstream timer-wake intercept (render shutdown screen + sink)
  // has the marker to report; the only re-stage that matters is on THIS wake
  // where the auto-off dwell actually elapsed.
  if (wakeupReason == HalGPIO::WakeupReason::Timer && SETTINGS.getAutoPowerOffMs() > 0) {
    powerManager.stageAutoPowerOff();
  }

  RECENT_BOOKS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  OPDS_TOKENS.loadFromFile();
  LCP_PASSPHRASES.loadFromFile();
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // RTC seeding is handled by halClock.begin() above (seedSystemClockFromRtc):
  // it publishes the battery-backed RTC into the system clock before any
  // reader of time(), and trustedtime::init() below vetoes a lagging RTC by
  // restoring the persisted floor. (Upstream #3879 seeds here via a
  // HalClock::localTime() call that this fork's HalClock does not carry.)
  // Restore the monotonic clock floor before anything reads time() (event
  // timestamps, loan-expiry checks).
  trustedtime::init();
  bleturner::begin(pageturner::host, SETTINGS.ble);

  // TTF Phase 0 wiring proof: the FreeInkBook engine is linked but unused.
  // The reference lives at file scope (bookStatusProbe above); the log line
  // is the visible smoke trace only where logging is compiled in.
  LOG_DBG("MAIN", "Book engine linked: bookStatusName(Ok)=%s, vendor=%s",
          freeink::book::bookStatusName(freeink::book::BookStatus::Ok), freeink::book::vendorVersions());
  // Unconditional live reference: LOG_DBG compiles out below LOG_LEVEL 2, so
  // this volatile read is what anchors the probe section against linker GC
  // ([[gnu::used]] does not protect a section from garbage collection).
  [[maybe_unused]] const volatile BookStatusProbe keepAlive = bookStatusProbe;

  // A power press that started this boot must never dispatch an in-app action
  // on its own release (docs/design/2026-11-03-wake-release-shutdown-swallow.md).
  // The classification covers deep-sleep wakes; on rail-button boards like the
  // X4 Pro the shutdown wake classifies as Other (commit e37164ca keeps it
  // unclassified — a post-flash POWERON would misclassify), so the held-at-
  // input-init sample arms instead: it is taken in gpio.begin() before the
  // poll task's first edge sample, so the wake press's release can never
  // dispatch before the swallow is armed.
  const bool wakePowerHeld = gpio.powerButtonHeldAtInputStart();
  if (WakeReleaseSwallow::shouldArm(wakeupReason == HalGPIO::WakeupReason::PowerButton, wakePowerHeld,
                                    isSilentReboot)) {
    wakePowerReleasePending = true;
    // Arm upstream #4407's state machine for the same contact: its begin()
    // runs at the end of setup(), and a suppressed hold makes both the wake
    // press's release and a hold-through-boot non-dispatchable there too
    // (the two swallows guard the same gesture at different boot stages).
    wakeSwallowSuppress = true;
    LOG_DBG("MAIN", "Wake-release swallow armed: reason=%d powerHeldAtInputStart=%d", static_cast<int>(wakeupReason),
            wakePowerHeld ? 1 : 0);
  }

  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
      // With Short Power Button Press = Sleep, a single click wakes on any
      // device; otherwise the button must remain held for a long press.
      // Picco: plugging in USB pulses the wake line; power on, as stock does.
      // The wake-release swallow is armed above, so this case only owns the
      // ghost-wake re-sleep.
      if (!wakeHoldVerified && SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP &&
          !(FREEINK_DEVICE_PICCO && gpio.isUsbConnected())) {
        LOG_DBG("MAIN", "Power-button wake not held for %lu ms, sleeping", WAKE_HOLD_MS);
        Storage.prepareForDeepSleep();
        powerManager.startDeepSleep(gpio);
      }
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // Most devices return to sleep after a USB-powered cold boot.
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_PAPERMONO || FREEINK_DEVICE_EEGO_A4 || \
    FREEINK_DEVICE_METALIO_EINK4 || FREEINK_DEVICE_PICCO || FREEINK_DEVICE_WS397
      // X4 Pro must stay awake so USB Serial/JTAG remains available after leaving
      // USB Drive and reconnecting the cable. Paper Mono has no armable GPIO wake
      // (its button is behind the PMIC). Metalio also needs native USB available
      // after a USB-powered boot, as does the Picco. EEGO A4's post-flash reset reads as
      // POWERON (native-USB), so a flash would otherwise be misclassified as a
      // USB-power cold boot and sleep. The Waveshare 3.97 reads the same way (its
      // USB detect is a PMIC register, and charge termination reads as "no USB").
      // Sleeping any of these here would strand the device in a USB-replug boot
      // loop (or sleep right after a flash).
      break;
#else
      Storage.prepareForDeepSleep();
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // Restore the light only after accepting the wake, so rejected wakes stay dark.
  // Brightness and warmth are always restored. A normal wake starts with the
  // light off unless Restore Light on Wake is enabled; silent maintenance
  // reboots replay the live state captured at restart, so they neither go dark
  // nor light up against the user's wake preference. A slide switch bound to
  // the light decides it from its position instead.
  const bool restoreLightOn = isSilentReboot ? silentRebootLightOn
                              : slideSwitchOwnsLight()
                                  ? gpio.isToggleSwitchOn()
                                  : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn);
  // No light to toggle: drop the action so single clicks do not wait for a double click.
  if (!Frontlight.present() && SETTINGS.doublePwrBtn == CrossPointSettings::PWR_FRONTLIGHT) {
    SETTINGS.doublePwrBtn = CrossPointSettings::IGNORE;
  }

  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);

  // Apply a switch moved during sleep before the first paint, so the wake
  // screen does not draw in the old night mode and then repaint.
  handleSlideSwitch();

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const BootResume resume = isSilentReboot         ? BootResume::Silent
                            : isPersistedSleepWake ? BootResume::SplashlessWake
                                                   : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  bool cleanInitialHome = false;

#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  LOG_INF("PROF", "phase=boot_pre_display dur=%lu", static_cast<unsigned long>(millis() - profSetupEntryMs));
  const uint32_t profDisplayStartMs = millis();
  LOG_INF("PROF", "phase=boot_display start");
#endif
  setupDisplayAndFonts(resume != BootResume::Splash);
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  LOG_INF("PROF", "phase=boot_display dur=%lu splashless=%d", static_cast<unsigned long>(millis() - profDisplayStartMs),
          resume != BootResume::Splash ? 1 : 0);
#endif

  // Auto power off: the dwell timer elapsed while in deep sleep. Render the
  // shutdown screen and cut power; the next power-button press is a normal
  // cold boot. Checked before any other wake routing; classification goes
  // through the HAL API (WakeupReason::Timer), not raw IDF sleep calls.
  if (gpio.getWakeupReason() == HalGPIO::WakeupReason::Timer && SETTINGS.getAutoPowerOffMs() > 0) {
    SleepActivity::renderShutdownScreen(renderer);
    // A stale Quick Resume frame must not replace the shutdown screen on the
    // next boot.
    Storage.remove(SLEEP_FRAME_FILE);
    // Park the panel before the sink cuts its rail (same ordering rule as
    // enterDeepSleep(); CodeRabbit finding).
    display.deepSleep();
    // The stock-parity marker was already staged earlier in setup()
    // (stageAutoPowerOff), so only the sink remains.
    powerManager.enterPowerOffSleep(gpio);
  }

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::SplashlessWake:
      // One-shot flag: re-arm the splash for the next ordinary boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a splashless-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
        if (gpio.deviceIsX3()) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline for the first reader paint without refreshing the panel.
          renderer.cleanupGrayscaleWithFrameBuffer();
          allowFastInitialReaderRefresh = true;
        }
      } else {
        // With the fading fix the X3 wake refresh is not promoted to HALF, and
        // controller RAM is white; clean the retained sleep image on the first Home paint.
        cleanInitialHome = true;
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
#if FREEINK_DEVICE_EEGO_A4
      // The A4 splash logo otherwise shows through the first Home selection.
      cleanInitialHome = BoardConfig::isEegoA4();
#endif
      break;
  }

  // Output polarity is resolved per render by ActivityManager (night mode
  // inverts only the reading surfaces), so nothing to restore here.

  // WS397 maps Back and Power to the same pin: a held power key is not a
  // request to skip the reader on that board (upstream #3386).
  const bool isSharedBackPower = (BoardConfig::ACTIVE.input.back == BoardConfig::ACTIVE.input.power &&
                                  BoardConfig::ACTIVE.input.back != BoardConfig::PIN_UNASSIGNED);
  if (bootRecoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (bootRebootedFromPanic) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_JOIN_NETWORK) {
    // Rebooted on the way *into* File Transfer > Join Network for a fresh heap;
    // resume that flow directly instead of landing on home.
    activityManager.goToFileTransfer(NetworkMode::JOIN_NETWORK);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_HOTSPOT) {
    // Same for the AP/QR path: Create Hotspot resumes automatically (no WiFi
    // re-selection) straight out of the reboot.
    activityManager.goToFileTransfer(NetworkMode::CREATE_HOTSPOT);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_SETTINGS) {
    // Back out of the WiFi rows and the user is where they left off, not on Home.
    activityManager.goToSettings(SettingsSection::Network);
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_BLE_SETTINGS) {
    // Rebooted after a BLE start refused for memory at the pairing screen; the saved opt-in
    // retries the start in onEnter() on the pristine heap.
    activityManager.goToBleSettings();
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             (!isSharedBackPower && mappedInputManager.isPressed(MappedInputManager::Button::Back)) ||
             APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    activityManager.goHome(HomeMenuItem::NONE, cleanInitialHome);
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.openBookProgressPercent = -1;
    APP_STATE.openBookTimeLeftSeconds = 0;
    APP_STATE.openBookPagesLeft = -1;
    APP_STATE.openBookCacheLegacy = false;
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
    const uint32_t profReaderOpenStartMs = millis();
    LOG_INF("PROF", "phase=reader_open start fast=%d", allowFastInitialReaderRefresh ? 1 : 0);
#endif
    activityManager.goToReader(path, allowFastInitialReaderRefresh);
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
    LOG_INF("PROF", "phase=reader_open dur=%lu", static_cast<unsigned long>(millis() - profReaderOpenStartMs));
#endif
  }

  if (resume == BootResume::Silent) {
    // Wait for the first paint before dispatching input. A boot-time
    // confirm edge could otherwise open the most recent book before Home is visible.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
    // Async input: the absorb pair above is a no-op off the poll task
    // (InputManager update() returns early for non-poll tasks), so edges
    // captured during boot/restart would sit in the SDK queue and dispatch
    // against the freshly painted activity — e.g. a Confirm held across a
    // silent restart re-opening the most-recent book. Discard everything
    // queued so far; a button still held keeps its level state, and its
    // later release edge is queued and delivered as on sync.
    gpio.discardQueuedButtonEdges();
  }

  mappedInputManager.beginPowerInput(
      (wakeSwallowSuppress && !wakePowerReleasePending) || !isSilentReboot || suppressRestartPower,
      mappedInputManager.isPowerHeld());
  wakeSwallowSuppress = false;
  allowSleepAt = millis() + (isSilentReboot ? 0 : 2000);
}

// Design §6: keep OTA-image verification pending past initArduino() so the
// confirm can happen after a full boot instead. The non-weak definition
// overrides the Arduino core's weak default (which confirms immediately).
// The hook lives in a C translation unit (esp32-hal-misc.c), so the override
// must use C linkage or the weak symbol would simply win.
extern "C" bool verifyRollbackLater() { return true; }

// Flash-scannable marker (design §5): the dev install path scans the target
// slot for this string before the dance reboots into it, since
// esp_app_desc_t.version is an opaque constant from the prebuilt Arduino core
// (see OtaSlots.h). The resume log below references the array so the linker
// cannot collect it — the string must stay in the image the scan reads back.
// A constexpr array cannot be spread into a C array initializer, so the
// literal is repeated here and pinned to the header constant at compile time.
constexpr const char kDevOtaResumeHookMarker[] __attribute__((used)) = "XERIF-DEVOTA-RESUME-HOOK-V1";

// Flash-scannable marker (design §16): proves the slot image's boot hook
// understands the §16 pending kinds (SdDev / StableStaged / StablePicked),
// not only the §5 DevChannel dance. Referenced in the resume log below so
// the linker keeps it.
constexpr const char kDevOtaSwapKindsMarker[] __attribute__((used)) = "XERIF-DEVOTA-SWAP-KINDS-V1";

constexpr bool devOtaMarkerMatchesHeader() {
  const char* embedded = kDevOtaResumeHookMarker;
  const char* header = ota_slots::kResumeHookMarker;
  for (size_t i = 0; i < sizeof(ota_slots::kResumeHookMarker); ++i) {
    if (embedded[i] != header[i]) return false;
  }
  return true;
}
static_assert(devOtaMarkerMatchesHeader(), "embedded resume marker must match ota_slots::kResumeHookMarker");

constexpr bool devOtaKindsMarkerMatchesHeader() {
  const char* embedded = kDevOtaSwapKindsMarker;
  const char* header = ota_slots::kSwapKindsMarker;
  for (size_t i = 0; i < sizeof(ota_slots::kSwapKindsMarker); ++i) {
    if (embedded[i] != header[i]) return false;
  }
  return true;
}
static_assert(devOtaKindsMarkerMatchesHeader(), "embedded swap kinds marker must match ota_slots::kSwapKindsMarker");

// The resume cannot proceed (record incomplete — no usable binding): owner
// steer 2026-11-09 — never drop the user on Home without saying why. The
// FAILED screen on the Dev picker names the refusal; the record stays
// disarmed (the hook cleared the unusable one before dispatching here).
static void showResumeRefusal(GfxRenderer& renderer, MappedInputManager& mappedInputManager);

// Runs once at the top of the first loop() pass (see bootFinalized there).
// Silent boots have already painted their first frame synchronously in
// setup(); splash boots paint during this first pass. Confirming here
// reflects "the firmware came all the way up"; a crash before this point
// (including a setup() panic) rolls back to the other slot.
static void bootFinalize() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  esp_ota_img_states_t otaState;
  if (esp_ota_get_state_partition(running, &otaState) == ESP_OK && otaState == ESP_OTA_IMG_PENDING_VERIFY) {
    LOG_INF("MAIN", "OTA slot booted; marking valid");
    esp_ota_mark_app_valid_cancel_rollback();
  }

  // Pending install (design §5/§16). The dance is the ONE pending-install
  // mechanism: the running slot stages the asset on SD, records a pending
  // install, restarts into the OTHER slot (the swap worker), and THIS boot
  // hook completes the write of the TARGET slot. The pending kind fixes both
  // the completion slot (the slot OPPOSITE the target — the slot the dance
  // rebooted into) and the completion activity. A boot into the target slot
  // itself means the flag is stale (the dance completed, or was armed by a
  // build that never rebooted); clear it so a boot never re-enters the
  // installer uninvited.
  char pendingPayload[dev_ota::kPendingPayloadCap];
  if (dev_ota::pendingInstallGet(pendingPayload, sizeof(pendingPayload))) {
    dev_ota::PendingKind kind = dev_ota::PendingKind::DevChannel;
    if (!dev_ota::pendingInstallGetKind(kind)) {
      // The kind fixes the target slot and the completion activity; a resume
      // without it cannot know either. Clearing disarms the unusable record
      // (a failed DevChannel dispatch would re-fetch the manifest and install
      // without consent; a failed SD dispatch would guess the slot).
      // Owner steer 2026-11-09: never drop the user on Home without saying
      // why — the FAILED screen on the Dev picker names the refusal.
      LOG_ERR("MAIN", "pending install kind unreadable; clearing, showing the refusal");
      dev_ota::pendingInstallClear();
      showResumeRefusal(renderer, mappedInputManager);
    } else {
      // The record's completion slot is FIXED by the kind (the dance rebooted
      // into the worker; the completion pass may only run there).
      const bool targetIsStable =
          kind == dev_ota::PendingKind::StableStaged || kind == dev_ota::PendingKind::StablePicked;
      const esp_partition_t* slot = ota_slots::runningSlot();
      const esp_partition_t* completionSlot = targetIsStable ? ota_slots::devSlot() : ota_slots::stableSlot();
      const dev_ota::ResumeRoute route = dev_ota::resumeRoute(kind, ota_slots::sameSlot(slot, completionSlot));
      if (route == dev_ota::ResumeRoute::Stale) {
        LOG_INF("MAIN", "stale pending install; clearing");
        // A StableStaged dance whose otadata switch never landed leaves its
        // fixed staging file on the swap space. Remove it by the known path —
        // user-picked files (StablePicked/SdDev) keep their own path and are
        // never touched here. (DevChannel records in the target slot are NOT
        // stale: they re-enter the flow below — an interrupted arm must not
        // strand its consent.)
        if (kind == dev_ota::PendingKind::StableStaged) {
          Storage.remove(dev_ota::kStableStagingPath);
        }
        dev_ota::pendingInstallClear();
      } else if (slot != nullptr) {
        if (bootRecoveryFirmwareMode || bootRebootedFromPanic) {
          // Recovery picker and crash-report routes outrank the resume; the
          // flag stays armed so the next clean boot can still finish the
          // install, and a crash during a retry shows the report instead of
          // re-entering the installer on every boot.
          LOG_INF("MAIN", "pending install deferred (recovery=%d panic=%d)", bootRecoveryFirmwareMode ? 1 : 0,
                  bootRebootedFromPanic ? 1 : 0);
        } else {
          LOG_INF("MAIN", "resuming pending install (kind=%d, route=%d, %s, hook %.27s, kinds %.26s)",
                  static_cast<int>(kind), static_cast<int>(route), pendingPayload, kDevOtaResumeHookMarker,
                  kDevOtaSwapKindsMarker);
          if (kind == dev_ota::PendingKind::DevChannel) {
            // Both routes land here: CompleteFromWorker runs the §5 completion
            // pass (write the dev slot from the manifest, digest-bound),
            // ReEnterFromTarget re-runs the dance arm (its otadata switch now
            // lands — owner report 2026-11-09: the arm skipped it, so the
            // reboot came back on the dev slot and the boot hook discarded
            // the record as stale, dropping the user on Home). The consent
            // gates run either way; every gate that fails disarms the record.
            auto devOtaActivity = makeUniqueNoThrow<DevOtaActivity>(renderer, mappedInputManager, /*autoResume=*/true);
            if (devOtaActivity) {
              activityManager.replaceActivity(std::move(devOtaActivity));
            } else {
              // Transient allocation failure (fragmented heap): the flag stays
              // armed so a later boot can still finish the install — by design,
              // not a retry loop (no flash is attempted on this path).
              LOG_ERR("MAIN", "pending install resume: allocation failed");
            }
          } else {
            // SdDev / StableStaged / StablePicked: the §16 SD-file completion
            // pass writes the TARGET slot (the non-running slot) from the
            // staged or user-picked SD file. The dispatched kind fixes the
            // target — the activity must not re-derive it from a second NVS
            // read whose failure would fall back to DevChannel and skip the
            // consent digest checks.
            auto sdFirmwareUpdateActivity =
                makeUniqueNoThrow<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/false,
                                                            /*autoResume=*/true, kind);
            if (sdFirmwareUpdateActivity) {
              activityManager.replaceActivity(std::move(sdFirmwareUpdateActivity));
            } else {
              LOG_ERR("MAIN", "pending install resume: allocation failed");
            }
          }
        }
      }
    }
  }
}

// The resume cannot proceed (record incomplete — no usable binding): owner
// steer 2026-11-09 — never drop the user on Home without saying why. The
// FAILED screen on the Dev picker names the refusal; the record was
// disarmed (the hook cleared the unusable one before dispatching here).
static void showResumeRefusal(GfxRenderer& renderer, MappedInputManager& mappedInputManager) {
  auto refused = makeUniqueNoThrow<DevOtaActivity>(renderer, mappedInputManager, /*autoResume=*/false);
  if (refused) {
    refused->showResumeRefusal();
    activityManager.replaceActivity(std::move(refused));
  }
}

// True when the board can wake the parked GT911 through something other than
// the touch panel itself: any configured physical button GPIO or ADC ladder
// (edges + held-contact paths stay live while the controller sleeps). The
// IMU does NOT qualify: HalTiltSensor::update() early-returns outside the
// reader, so tilt activity cannot reset the idle timer (let alone wake)
// while the device idles on Home. Boards with no button/ladder pins —
// touch-only profiles like M5PaperS3 — must never park or their only input
// dies until a power cycle (kody/coderabbit PR #171).
static bool hasTouchIndependentWakeSource() {
  const BoardConfig::InputPins& in = BoardConfig::ACTIVE.input;
  return in.up >= 0 || in.down >= 0 || in.power >= 0 || in.back >= 0 || in.confirm >= 0 || in.left >= 0 ||
         in.right >= 0 || in.adcLadderPin >= 0;
}

#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
static bool parseSerialNumber(const char* start, const char* end, long& value) {
  char* next;
  errno = 0;
  value = strtol(start, &next, 10);
  return next != start && next == end && errno != ERANGE && value >= 0;
}
#endif

void loop() {
  // One-shot boot finalization (design §5/§6), before the first loop pass can
  // take any early return: (1) confirm the running OTA slot now that setup()
  // finished — the Arduino core's initArduino() would have confirmed earlier
  // (before fonts loaded or anything painted), so verification is deferred
  // here instead; (2) resume a pending dev install recorded by the dance.
  static bool bootFinalized = false;
  if (!bootFinalized) {
    bootFinalized = true;
    bootFinalize();
  }

  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  mappedInputManager.update();

  // Bluetooth page turner, before the USB drive's early return: a card handed to USB stops the radio
  // before anything else.
  bleturner::Scene scene{};
  // Home counts only for builds whose radio may start there (the S3 profile, RadioPolicy.h).
  // The pairing screen is named for the runtime: a refused start there arms the pairing
  // restart, which tick() answers with silentRestartToBleSettings().
  const bool homeShown = activityManager.isForegroundHomeShown();
  const bool remoteContext = activityManager.isRemoteReaderContext();
  const bool pairingShown = activityManager.isForegroundBleSettings();
  scene.where = remoteContext  ? bleturner::Where::Reader
                : homeShown    ? bleturner::Where::Home
                : pairingShown ? bleturner::Where::PairingScreen
                               : bleturner::Where::Elsewhere;
  scene.visit = activityManager.visit();
  scene.pageShown = homeShown || remoteContext;
  scene.storageBusy = activityManager.requiresExclusiveStorageLoop();
  scene.wifiOn = WiFi.getMode() != WIFI_MODE_NULL;
  bool remoteActed = bleturner::tick(scene);

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host. Do not run screenshots,
    // sleep, shortcuts, or normal navigation while its filesystem is detached.
    activityManager.loop();
    if (gpio.wasAnyPressed() || gpio.wasAnyReleased() || gpio.wasTouchActivity() || remoteActed) {
      lastInputTime = millis();
    }
    idleDisplayWhileAwake();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself times
      // out the raw-storage handoff rather than entering deep sleep detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  // After the exclusive-storage return: it saves settings to the SD card.
  // Debounce check for the SD debug log sink (zero SD work when empty; the
  // exclusive-storage branch above stays SD-free while USB owns the card).
  logfile::tickLogFile();
  handleSlideSwitch();
  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());

  // Under the render lock, so a step never overlaps the themes' gauge reads.
  static bool gaugeCapacityPending = true;
  if (gaugeCapacityPending) {
    RenderLock lock(RenderLock::Mode::Try);
    if (lock.ownsLock()) gaugeCapacityPending = BatteryMonitor::loadDesignCapacity();
  }

  renderer.setFadingFix(SETTINGS.fadingFix && CrossPointSettings::fadingFixSupported());

#if defined(CROSSPOINT_FONT_BACKEND_FT) && CROSSPOINT_FONT_BACKEND_FT && defined(CROSSPOINT_MEM_SENTINEL) && \
    CROSSPOINT_MEM_SENTINEL
  // Memory sentinel (FT bring-up, PR #146): the on-device crash (IDLE0 stack
  // canary + corrupted TWDT entry, LoadProhibited at 0x10c/0x1c9) is a silent
  // DRAM corruption whose faulting frames point at IDLE0, not the culprit.
  // Census task stacks (a near-overflow task names itself) and walk the heap
  // block headers so the corrupting allocation is caught while still alive.
  static uint32_t lastMemSentinel = 0;
  if (millis() - lastMemSentinel >= 2000) {
    lastMemSentinel = millis();
    const UBaseType_t taskCount = uxTaskGetNumberOfTasks();
    auto snapshot = makeUniqueNoThrow<TaskStatus_t[]>(taskCount);
    if (snapshot) {
      const UBaseType_t got = uxTaskGetSystemState(snapshot.get(), taskCount, nullptr);
      for (UBaseType_t i = 0; i < got; ++i) {
        const UBaseType_t hwm = snapshot[i].usStackHighWaterMark;
        const char* name = snapshot[i].pcTaskName;
        // IDLE tasks sit near their small stack by design: a constant low HWM
        // is the steady-state baseline, not a leak — the DBG series below
        // tracks it, and a real smash trips the IDLE0 canary instead.
        if (hwm < 256 && (name == nullptr || strncmp(name, "IDLE", 4) != 0)) {
          LOG_ERR("SENT", "Task %s stack HWM=%u (overflow suspect)", name, static_cast<unsigned>(hwm));
        }
        // Victim-stack time series: IDLE0 (core 0) and the render task have
        // both carried wild-write scars during quick-font repros. Log their
        // HWM every tick so the write can be dated against the log phases.
        // FreeRTOS truncates names to configMAX_TASK_NAME_LEN (16), so match
        // the shared prefix instead of the full "ActivityManagerRender".
        if (name != nullptr && (strcmp(name, "IDLE0") == 0 || strncmp(name, "ActivityManager", 15) == 0)) {
          LOG_DBG("SENT", "%s stack HWM=%u", name, static_cast<unsigned>(hwm));
        }
      }
    }
    // print_errors=true: the whole point is naming the smashed block. The
    // full-heap walk is expensive — keep it on a slower cadence than the
    // cheap per-task census so renders aren't starved.
    static uint32_t lastHeapWalk = 0;
    if (millis() - lastHeapWalk >= 10000) {
      lastHeapWalk = millis();
      // print_errors=true: the whole point is naming the smashed block.
      if (!heap_caps_check_integrity_all(true)) {
        LOG_ERR("SENT", "Heap integrity check FAILED (see dump above)");
      }
    }
  }
#endif

  if (Serial && millis() - lastMemPrint >= 10000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_INF("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_INF("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        logSerial.write(buf, bufferSize);
        logSerial.printf("SCREENSHOT_END\n");
#ifdef CROSSPOINT_SERIAL_TEST_HOOKS
      } else if (cmd.startsWith("KEY ")) {
        // CMD:KEY CONFIRM|BACK|HOME|NEXT|PREV: one click, as from a page turner.
        String key = cmd.substring(4);
        key.trim();
        key.toUpperCase();
        const RemoteButton button = key == "CONFIRM" ? RemoteButton::Confirm
                                    : key == "BACK"  ? RemoteButton::Back
                                    : key == "HOME"  ? RemoteButton::Home
                                    : key == "NEXT"  ? RemoteButton::Next
                                    : key == "PREV"  ? RemoteButton::Previous
                                                     : RemoteButton::None;
        const bool accepted = mappedInputManager.injectRemoteClick(button);
        remoteActed |= accepted;
        logSerial.print(accepted ? "KEY_OK\n" : "KEY_ERR\n");
      } else if (cmd == "LIGHT" || cmd.startsWith("LIGHT ")) {
        // CMD:LIGHT percent: frontlight brightness, 0 = off. Not saved.
        long percent;
        if (Frontlight.present() && parseSerialNumber(cmd.c_str() + 5, cmd.c_str() + cmd.length(), percent) &&
            percent <= 100) {
          if (percent > 0) Frontlight.setBrightness(static_cast<uint8_t>(percent));
          Frontlight.setOn(percent > 0);
          logSerial.print("LIGHT_OK\n");
        } else {
          logSerial.print("LIGHT_ERR\n");
        }
      } else if (cmd == "TAP" || cmd.startsWith("TAP ")) {
        // CMD:TAP fx fy [ms]: touch at a fraction (0..1) of the screen as it is shown, from the
        // top left, held ms milliseconds (default: lifted on the next loop pass).
        float fx = -1.0f;
        float fy = -1.0f;
        long holdMs = 0;
        int afterX = 0, afterY = 0;
        const char* args = cmd.c_str() + 3;
        const char* end = cmd.c_str() + cmd.length();
        if (sscanf(args, "%f%n %f%n", &fx, &afterX, &fy, &afterY) == 2 &&
            isspace(static_cast<unsigned char>(args[afterX])) && fx >= 0 && fx <= 1 && fy >= 0 && fy <= 1 &&
            (args + afterY == end ||
             (isspace(static_cast<unsigned char>(args[afterY])) && parseSerialNumber(args + afterY, end, holdMs)))) {
          // Inverse of GfxRenderer::tapToLogical's orientation mapping.
          float nx = fx;
          float ny = fy;
          switch (renderer.getOrientation()) {
            case GfxRenderer::Portrait:
              nx = fy;
              ny = 1.0f - fx;
              break;
            case GfxRenderer::PortraitInverted:
              nx = 1.0f - fy;
              ny = fx;
              break;
            case GfxRenderer::LandscapeClockwise:
              nx = 1.0f - fx;
              ny = 1.0f - fy;
              break;
            default:
              break;
          }
          logSerial.print(gpio.injectTap(nx, ny, holdMs) ? "TAP_OK\n" : "TAP_ERR\n");
        } else {
          logSerial.print("TAP_ERR\n");
        }
      } else if (cmd.startsWith("WIFI:")) {
        const String rest = cmd.substring(5);
        const int sep = rest.indexOf(':');
        if (sep < 0) {
          LOG_ERR("DEBUGHOOK", "Usage: CMD:WIFI:<ssid>:<password>");
        } else {
          const String ssid = rest.substring(0, sep);
          const String password = rest.substring(sep + 1);
          LOG_INF("DEBUGHOOK", "Connecting to WiFi SSID '%s'", ssid.c_str());
          powerManager.setPowerSaving(false);  // avoid WiFi init during clock-scaled low-power mode
          WiFi.mode(WIFI_STA);
          WiFi.begin(ssid.c_str(), password.c_str());
          debugWifiConnecting = true;
          debugWifiStartedAt = millis();
        }
#endif
      }
    }
  }

  // Debug hook: poll WiFi connection state and start the web server once
  // joined, then pump handleClient() every loop tick.
  if (debugWifiConnecting) {
    if (WiFi.status() == WL_CONNECTED) {
      debugWifiConnecting = false;
      LOG_INF("DEBUGHOOK", "WiFi connected, IP=%s", WiFi.localIP().toString().c_str());
      debugWebServer.reset(new CrossPointWebServer());
      debugWebServer->begin(renderer);
      LOG_INF("DEBUGHOOK", "Web server running: %d", debugWebServer->isRunning());
    } else if (millis() - debugWifiStartedAt > kWifiDebugConnectTimeoutMs) {
      // Invalid credentials must not hold the device awake indefinitely.
      debugWifiConnecting = false;
      WiFi.mode(WIFI_OFF);
      LOG_ERR("DEBUGHOOK", "WiFi connect timed out after %lu ms", kWifiDebugConnectTimeoutMs);
    } else {
      static unsigned long lastWifiLog = 0;
      if (millis() - lastWifiLog > 2000) {
        lastWifiLog = millis();
        LOG_DBG("DEBUGHOOK", "WiFi status: %d", WiFi.status());
      }
    }
  }
  if (debugWebServer && debugWebServer->isRunning()) {
    // Mirror CrossPointWebServerActivity::loop()'s watchdog-safe burst
    // handling so this debug hook doesn't trip the watchdog on its own.
    resetTaskWatchdogIfSubscribed();
    for (int i = 0; i < 500 && debugWebServer->isRunning(); i++) {
      debugWebServer->handleClient();
      if ((i & 0x1F) == 0x1F) resetTaskWatchdogIfSubscribed();
      if ((i & 0x3F) == 0x3F) yield();
    }
  }

  // Check for any user activity (button press or release) or active background work
  static unsigned long lastActivityTime = millis();
  // Shared by BOTH wake paths below (the mapped edge here, the held contact
  // just after it) so one contact cannot bypass the rate limit.
  static unsigned long lastTouchWakeAttempt = 0;
  // Contact seen by the idle trunk's 50 ms slice on the PREVIOUS iteration.
  // Consumed here, one iteration later, so the wake can never block ahead of
  // the update() that samples the button edge.
  static bool sliceSawContact = false;
  // Snapshot masks (soak-fix7): gpio.wasAny* reports only edges NOT yet
  // consumed by the manager's snapshot — after update() that's always
  // nothing, and the inactivity timer would never reset on buttons.
  const bool anyMappedEdge = mappedInputManager.wasAnyPressed() || mappedInputManager.wasAnyReleased();
  // The serial CMD:KEY hook injects into MappedInputManager after its edge
  // snapshot, so ask the manager directly: neither the snapshot nor the HAL
  // can still see that click (upstream #4678).
  const bool userInput = anyMappedEdge || gpio.wasTouchActivity() || halTiltSensor.hadActivity() || remoteActed ||
                         mappedInputManager.hasRemoteClick();
  if (userInput) lastInputTime = millis();
  idleDisplayWhileAwake();
  const bool debugWebServerRunning = debugWebServer && debugWebServer->isRunning();
  // Inactivity clock = user input only. preventAutoSleep() is a CPU-governor
  // liveness hint, NOT activity — a latched worker/session must never pin the
  // auto-sleep timeout at "now" (the 2026-12-14 x4pro auto-sleep latch).
  if (inactivity::shouldResetInactivity(userInput, debugWifiConnecting, debugWebServerRunning)) {
    lastActivityTime = millis();  // Reset inactivity timer
  }
  if (userInput || activityManager.preventAutoSleep() || debugWifiConnecting || debugWebServerRunning) {
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
    // GT911 idle sleep (design 2026-09-24-gt911-idle-sleep.md §3 Tier B): the
    // controller is parked after GT911_IDLE_SLEEP_MS of silence; any activity
    // wakes it. Blocks until the controller ACKs again (≤ ~230 ms once).
    // isTouchAsleep() is the SDK's authoritative state — it also covers a
    // failed earlier wake attempt, which retries on the next activity edge
    // instead of leaving the chip parked forever. No-op on boards without a
    // GT911 (SDK returns immediately).
    // A FAILED wake keeps retrying here whenever preventAutoSleep() keeps this
    // branch hot (kody PR #171: rate-limit, 1 s) — each attempt blocks ~200 ms
    // on the poll-task handshake, so per-iteration retries collapse the loop.
    if (gpio.isTouchAsleep() && millis() - lastTouchWakeAttempt >= HalPowerManager::GT911_WAKE_RETRY_MS) {
      lastTouchWakeAttempt = millis();
      gpio.setTouchSleep(false);
    }
  }

  // A contact that broke the idle slice but produced no mapped edge — a button
  // already held when the park fired, or a stuck one — never enters the branch
  // above, so a parked controller would stay parked and every screen touch
  // would stay dead until release-and-press (kody PR #171 rounds 4-5).
  //
  // Deliberately AFTER update() and NOT in the idle trunk: waking from the
  // trunk blocks ~260 ms of handshake BEFORE update() samples the edge, which
  // drops any tap shorter than that — the round-1 regression. By now a fresh
  // press is already committed and owns its own wake above; only a contact
  // that produced nothing reaches this.
  //
  // lastActivityTime is intentionally NOT reset: a permanently stuck contact
  // would otherwise postpone the auto-sleep timeout forever. The inactivity
  // timer belongs to the mapped-edge path only (kody PR #171 round 5). The
  // contact therefore cannot re-park the controller either — the park side
  // refuses to run under a live contact.
  const bool heldContactPending = sliceSawContact;
  sliceSawContact = false;
  if (heldContactPending && !anyMappedEdge && gpio.isTouchAsleep() &&
      millis() - lastTouchWakeAttempt >= HalPowerManager::GT911_WAKE_RETRY_MS) {
    lastTouchWakeAttempt = millis();
    gpio.setTouchSleep(false);
  }

  // GT911 gesture-park touch wake (design 2026-11-16-gt911-gesture-touch-wake.md
  // §2.2): while the controller is parked in Gesture mode, a screen touch
  // pulses INT and the ISR latches a wake edge. The trunk drains the latch and
  // runs the UNCHANGED wake handshake (exitGt911Sleep semantics via
  // setTouchSleep(false)), sharing the two wake paths above's 1 s rate limit.
  // The rate-limit gate runs BEFORE the latch is cleared: an edge arriving
  // inside the retry window (the previous handshake failed) stays latched and
  // drains the moment the window opens — clearing first would discard that
  // quick retry touch until the user gestures yet again. pollGt911() never
  // drains the latch (it early-returns while parked), so a wake attempt
  // happens once per drained latch, and the SDK's fallback latches "gesture
  // unsupported" after 3 consecutive failures and re-parks in Sleep mode, so
  // a stuck INT line cannot turn this into a wake-thrash loop. Like the
  // mapped-edge branch: a touch is user activity, so the inactivity clock and
  // the CPU clock both restore.
  if (gpio.isTouchAsleep() && gpio.wasTouchWakeEdgePending() &&
      millis() - lastTouchWakeAttempt >= HalPowerManager::GT911_WAKE_RETRY_MS) {
    gpio.clearTouchWakeEdge();
    lastTouchWakeAttempt = millis();
    lastActivityTime = millis();
    powerManager.setPowerSaving(false);
    gpio.setTouchSleep(false);
  }

  // Let wake continue as soon as its hold has been verified. The release can
  // arrive after setup, so consume that one input frame rather than making it
  // a page turn, refresh, or other short power-button action.
  // Wake release swallow and the screenshot combo read LEVELS through the
  // manager (logical buttons map 1:1 for Power/Down); no raw BTN reads here.
  if (WakeReleaseSwallow::shouldConsume(wakePowerReleasePending,
                                        mappedInputManager.isPressed(MappedInputManager::Button::Power))) {
    wakePowerReleasePending = false;
    // The wake release armed the frontlight double-click window in this
    // tick's update() — its deferred expiry would republish the swallowed
    // release as a short-power action post-wake. The branch's contract is
    // "consume the wake input frame, dispatch nothing" (qodo T2).
    mappedInputManager.cancelPowerClickWindow();
    return;
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (mappedInputManager.isPressed(MappedInputManager::Button::Power) &&
      mappedInputManager.isPressed(MappedInputManager::Button::Down)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      mappedInputManager.consumePowerGesture();
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    if (mappedInputManager.isPressed(MappedInputManager::Button::Power)) return;
    if (mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    // The combo's tail Power release was swallowed by the click window
    // (manager armed + stripped it this tick): wasReleased(Power) above is
    // false, so this branch ends the combo. Cancel the window so the armed
    // release cannot resolve as a short-power click at expiry (audit F2).
    mappedInputManager.cancelPowerClickWindow();
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  if (mappedInputManager.wasPowerReleaseConsumed()) {
    // Upstream #4407: a release the wake/restart state machine already judged
    // is consumed — sleep only if that hold itself crossed the sleep
    // threshold, otherwise nothing else this tick may see the release again.
    mappedInputManager.resetPowerButtonInput();
    if (!mappedInputManager.powerSleepRequested()) return;
  }

  if (loopStartTime < allowSleepAt && BoardConfig::isPaperMono()) {
    // The PMIC wake click can arrive after setup. Drop it before it can outlast the sleep guard.
    mappedInputManager.resetPowerButtonInput();
  } else if (mappedInputManager.powerSleepClick()) {
    // Upstream's classified SLEEP verdict (X4 Pro click classifier).
    enterDeepSleep();
    return;
  }
  // Consume the second power-button release so it does not also run a
  // configured short-power action after toggling the frontlight. The window
  // itself (arming, expiry → powerConfirmClickFrame) lives in the manager;
  // the double-click ACTION comes from upstream's doublePwrBtn selector.
  if (handleX4ProFrontlightDoubleClick()) {
    return;
  }

  const bool powerDoubleClickEnabled =
      CrossPointSettings::hasPowerDoubleClick() && SETTINGS.doublePwrBtn != CrossPointSettings::IGNORE;

#if defined(CROSSPOINT_NO_AUTO_SLEEP) && CROSSPOINT_NO_AUTO_SLEEP
  // CROSSPOINT_NO_AUTO_SLEEP=1 keeps the device awake on a test bench; the power key still sleeps it.
  const unsigned long sleepTimeoutMs = 0;
#else
  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
#endif
  const unsigned long idleMs = millis() - lastActivityTime;
  if (sleepTimeoutMs > 0 && idleMs >= sleepTimeoutMs) {
    // The clock measures user inactivity; the sleep ACTION also yields to the
    // current activity's guard (live remote session, storage write in flight,
    // SD-reading worker join). A blocked action DEFERS the sleep without
    // resetting the deadline (docs/design/2026-12-14-auto-sleep-timeout-latch.md
    // §4.A).
    const bool autoSleepAllowed = activityManager.autoSleepAllowed();
    if (inactivity::shouldTriggerAutoSleep(idleMs, sleepTimeoutMs, autoSleepAllowed)) {
      LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
      enterDeepSleep(true);
      // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
      return;
    }
  }

  // With a double-click action and SLEEP, a press still within the click window is a
  // double-click candidate — let it be released and evaluated by the click
  // tracking below instead of powering off on button-down. Upstream #4407's
  // formula, kept verbatim: the double-click ENABLED context (board +
  // classifier setting) gates the window, and the hold duration decides
  // whether this press is still a click candidate. The harness extracts this
  // region into dispatchSleep(..., powerDoubleClickEnabled, ...) and supplies
  // the context as a parameter; on-device it is board-derived here.
  const bool awaitingClickWindow = powerDoubleClickEnabled &&
                                   SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                   gpio.getPowerButtonHeldTime() <= PowerButtonClickInput::MAX_CLICK_HOLD_MS;

  // Fork semantics kept: the hold path powers off ONLY while the button is
  // still pressed (a released long hold falls through to the sleep-on-release
  // branch below, whose binding decides). Upstream #4407's version dropped the
  // isPressed gate, which turned every released long hold into a power-off —
  // wrong on the fork, where long-hold = power off, short click = sleep.
  if (!awaitingClickWindow && millis() >= allowSleepAt &&
      mappedInputManager.isPressed(MappedInputManager::Button::Power) && mappedInputManager.powerSleepRequested()) {
    // If the screenshot combination is potentially being pressed, don't power off
    if (mappedInputManager.isPressed(MappedInputManager::Button::Down)) {
      return;
    }
    LOG_INF("MAIN", "Power button held %lums, powering off", gpio.getPowerButtonHeldTime());
    enterPowerOff();
    // This should never be hit as `enterPowerOff` never returns
    return;
  }

  // Short power click with the Sleep binding: sleep on release. This is the
  // only sleep trigger on Paper Mono (its PMIC reports the button as a
  // one-tick click, so the hold path above cannot fire); on the other boards
  // it complements the hold path, which is now exclusively the power off
  // gesture. allowSleepAt also covers the release of the press that woke the
  // device when wakePowerReleasePending missed it. Gated on the double-click
  // window like the hold path (upstream #4407): a press still inside the
  // window is a double-click candidate, so its release must wait for the
  // classifier instead of sleeping immediately.
  if (!awaitingClickWindow && SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
      millis() >= allowSleepAt && mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    LOG_INF("MAIN", "Sleep triggered by power-button click");
    enterDeepSleep();
    return;
  }

  // A completed long hold stays consumed even when sleep is temporarily blocked.
  if (mappedInputManager.wasPowerReleaseConsumed()) return;

#if FREEINK_DEVICE_PAPERMONO
  // Paper Mono reports the PMIC power button as a one-tick click, so the held
  // path above cannot fire. With the Ignore binding, keep sleeping on the
  // click: the GPIO boards' Ignore short-click no-op has no Paper Mono
  // equivalent because a click is the only power-button event it can report.
  if ((SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::IGNORE) &&
      loopStartTime >= allowSleepAt && mappedInputManager.wasPowerSingleClick()) {
    enterDeepSleep();
    return;
  }
#endif

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  // ToggleFrontlight is dispatched by dispatchGlobalHomeButtonAction() below —
  // upstream #3516's inline call here was dropped in merge 1de718e14; keeping
  // both toggled the light twice per gesture (net zero, visible flash).
  // Refresh is dispatched there too: the classifier boards route a FORCE_REFRESH
  // power click through homeAction (MappedInputManager.cpp), so the old inline
  // Refresh disjunct ran the same refresh twice per frame (double flash). This
  // block remains only for boards without the classifier, whose power click
  // never reaches homeAction.
  if (mappedInputManager.homeButtonAction() != HomeButtonAction::Refresh &&
      SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
      mappedInputManager.wasPowerSingleClick()) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  // Not while reading: there a repaint is a full page re-render (visible
  // flash, the AA pass re-running, and a frontlight dip under the refresh
  // load); the reader's status bar picks the charging state up on the next
  // page turn instead.
  if (gpio.wasUsbStateChanged() && !activityManager.isReaderActivity()) {
    activityManager.requestUpdate();
  }

  if (dispatchGlobalHomeButtonAction()) {
    return;
  }

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  const unsigned long activityDuration = millis() - activityStartTime;
  // Time blocked in the activity (e.g. a synchronous download) is not idle
  // time, so it is not counted toward auto-sleep.
  lastActivityTime += activityDuration;

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Let rendering advance without treating lock contention as idle.
      delay(10);
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
  } else {
    if (millis() - lastActivityTime >= HalPowerManager::IDLE_POWER_SAVING_MS && !pageturner::holdsCpu.load()) {
      // If we've been inactive for a while, increase the delay to save power
      powerManager.setPowerSaving(true);  // Lower CPU frequency after extended inactivity
      // Idle POF (EPD_IDLE_POF_MS, same lastActivityTime clock as the rest
      // of the trunk): after 30 s without input the EPD booster is powered
      // off while the panel retains its image (e-ink is bistable at zero
      // power) — nothing ever passes turnOffScreen=true today, so the
      // booster otherwise idles on through every pause. Waking costs only
      // the PON (~40 ms, owner trace "8279x4_PON (40 ms)") that precedes
      // every paint anyway, so no user-visible latency is added; the next
      // refresh's powerOnIfNeeded re-powers on both the sync and async
      // paths (single _isScreenOn guard, Uc8279X4Driver.cpp:400).
      // No latch: while the panel is off, powerOffScreen() is a cheap no-op
      // (the _isScreenOn guard short-circuits before any bus traffic), so
      // repeating it per idle iteration is harmless AND self-healing — any
      // paint (sync or async) re-powers the panel, and the next iteration
      // POFs again (kody: a refreshBusy()-observed re-arm misses sync
      // paints, which FreeInkDisplay::refreshBusy() never reports).
      // INFO 'power off (POF, idle hold)' logs only on an actual POF, so
      // the transition stays one line per idle window. refreshBusy()
      // first: never POF mid-refresh; between the check and the call no
      // refresh can start — every paint runs on this loop task (the FIBP
      // worker builds layouts, it never paints). Not USB-gated: USB power
      // is the owner's bench condition (see the park's
      // XERIF_BENCH_TOUCH_PARK escape for the GT911 equivalent).
      if (!display.refreshBusy() && millis() - lastActivityTime >= HalPowerManager::EPD_IDLE_POF_MS) {
        display.powerOffScreen();
      }
      // GT911 idle sleep rides this same idle trunk (DRY: one idle clock, no
      // third timer). Design §3 Tier B entry window ≈3–5 min; skip while USB
      // is attached (serial-monitor sessions must not fight sleep in the log),
      // when the user disabled the feature (SETTINGS.touchIdleSleep), and on
      // boards with no touch-independent wake source — parking those would
      // leave their only input unreachable until a power cycle.
      // BENCH ESCAPE (XERIF_BENCH_TOUCH_PARK): the USB gate makes the park
      // unobservable over serial — the owner's only verification path is the
      // serial monitor on USB power. Define the flag in a gitignored
      // platformio.local.ini to bypass JUST the USB gate on bench builds:
      //   [env:x4pro]
      //   build_flags = -DXERIF_BENCH_TOUCH_PARK=1
      // then `pio run -e x4pro -t upload`. Battery behaviour is unchanged.
#ifndef XERIF_BENCH_TOUCH_PARK
#define XERIF_BENCH_TOUCH_PARK 0
#endif
      const bool usbGate = !gpio.isUsbConnected() || XERIF_BENCH_TOUCH_PARK;
      // Gesture wake (SETTINGS.touchIdleSleepGesture) implies parking even
      // when touchIdleSleep is off — no dead combination: with the setting on
      // the controller parks in Gesture mode (touch-triggered wake), otherwise
      // in Sleep mode. The hasTouchIndependentWakeSource() gate stays: if the
      // module lacks the diode-to-INT circuit the SDK falls back to Sleep-mode
      // parking, where touch is dead again — a board with no buttons must not
      // park at all. Parked state comes straight from the SDK (isTouchAsleep),
      // so a failed entry is retried after the backoff window instead of
      // latched awake until the next activity edge.
      static unsigned long lastParkAttempt = 0;
      const bool gesturePark = SETTINGS.touchIdleSleepGesture != 0;
      // Park and wake must agree on a hint-only keep-awake state: while an
      // activity holds preventAutoSleep() the wake branch at the top of the
      // loop wakes a parked controller on that same hint without user input,
      // so parking it would park/wake-thrash every retry interval. Never park
      // under a live contact either: the held-contact wake above does not
      // reset the inactivity timer. Mirrors the SDK's own refusal to park with
      // a live contact (InputManager::enterGt911Sleep,
      // touchPressed/touchHomeKeyDown).
      const inactivity::TouchParkConditions parkConditions{
          .parkingEnabled = SETTINGS.touchIdleSleep || gesturePark,
          .wakeSourcePresent = hasTouchIndependentWakeSource(),
          .alreadyAsleep = gpio.isTouchAsleep(),
          .usbGate = usbGate,
          .buttonHeld = gpio.anyPhysicalButtonHeld(),
          .keepAwakeHint = activityManager.preventAutoSleep(),
          .idleThresholdMet = millis() - lastActivityTime >= HalPowerManager::GT911_IDLE_SLEEP_MS,
          .retryWindowOpen = millis() - lastParkAttempt >= HalPowerManager::GT911_PARK_RETRY_MS,
      };
      if (inactivity::shouldParkTouch(parkConditions)) {
        lastParkAttempt = millis();
        if (gesturePark) {
          gpio.setTouchSleepGesture();
        } else {
          gpio.setTouchSleep(true);
        }
      }
      // Sleep in short slices and wake the poll as soon as a button contact closes.
      // or a touch controller report (upstream #4773); consumeTouchEdge() is a
      // no-op on Xerif builds, where the SDK gesture-park ISR owns the INT pin.
      // InputManager commits a press only when two consecutive polls agree, so a
      // press shorter than one 50 ms sleep could land in a single sample and be lost.
      const unsigned long idleStart = millis();
      while (millis() - idleStart < 50) {
        delay(10);
        if (gpio.anyPhysicalButtonHeld() || gpio.consumeTouchEdge()) {
          // Button contact during the slice: record it and break out so the
          // trigger press is committed by the normal update() path at the TOP
          // of the next iteration (kody PR #171 round 2), not blocked behind
          // the ~200 ms wake handshake. The wake is the post-update check
          // there; nothing blocks in the trunk itself.
          // is the fresh hardware read (ADC ladder + power pin) so sync builds
          // (no poll task) still see a live sample every slice, but it does not
          // see digital-only nav-key banks that some variants expose via the
          // debounce latch — anyPhysicalButtonHeld() ORs both.
          sliceSawContact = true;
          break;
          // consumeTouchEdge() is upstream #4773's latch probe (false on Xerif builds).
        }
      }
    } else {
      // Short delay to prevent tight loop while still being responsive
      delay(10);
    }
  }
}
