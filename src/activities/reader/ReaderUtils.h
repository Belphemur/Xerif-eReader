#pragma once

#include <BoardConfig.h>
#include <CrossPointSettings.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalTiltSensor.h>
#include <Logging.h>

#include <cctype>
#include <string_view>

#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "TurnNetting.h"
#include "activities/ActivityManager.h"

namespace ReaderUtils {

constexpr unsigned long GO_HOME_MS = 1000;
constexpr unsigned long GO_BACK_OR_HOME_MS = GO_HOME_MS;
constexpr unsigned long SKIP_HOLD_MS = 700;
constexpr unsigned long BOOKMARK_HOLD_MS = 400;
constexpr unsigned long BOOKMARK_MESSAGE_DURATION_MS = 2500;

inline bool isRtlBookLanguage(std::string_view tag) {
  if (tag.size() < 2 || (tag.size() > 2 && tag[2] != '-' && tag[2] != '_')) return false;
  const auto first = std::tolower(static_cast<unsigned char>(tag[0]));
  const auto second = std::tolower(static_cast<unsigned char>(tag[1]));
  return (first == 'h' && second == 'e') || (first == 'i' && second == 'w') || (first == 'a' && second == 'r') ||
         (first == 'f' && second == 'a');
}

inline void applyOrientation(GfxRenderer& renderer, const uint8_t orientation) {
  switch (orientation) {
    case CrossPointSettings::ORIENTATION::PORTRAIT:
      renderer.setOrientation(GfxRenderer::Orientation::Portrait);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeClockwise);
      break;
    case CrossPointSettings::ORIENTATION::INVERTED:
      renderer.setOrientation(GfxRenderer::Orientation::PortraitInverted);
      break;
    case CrossPointSettings::ORIENTATION::LANDSCAPE_CCW:
      renderer.setOrientation(GfxRenderer::Orientation::LandscapeCounterClockwise);
      break;
    default:
      break;
  }
}

// Front (Left/Right) page-turn buttons follow the nav-swap setting; dictionary
// pages and the reader share this mapping (upstream #4512).
struct FrontPageTurnButtons {
  MappedInputManager::Button previous;
  MappedInputManager::Button next;
};

inline FrontPageTurnButtons getFrontPageTurnButtons(const MappedInputManager& input) {
  const bool swapped = input.isNavDirectionSwapped();
  return {swapped ? MappedInputManager::Button::Right : MappedInputManager::Button::Left,
          swapped ? MappedInputManager::Button::Left : MappedInputManager::Button::Right};
}

// Action of the tapped grid cell, or None when nothing was tapped. Touch off
// disables every tap, so the menu then needs Confirm or a power-button
// shortcut; the control center can turn touch back on. RTL books mirror the
// grid.
inline tap_zones::Action tappedZoneAction([[maybe_unused]] const GfxRenderer& renderer,
                                          [[maybe_unused]] const MappedInputManager& input,
                                          [[maybe_unused]] const bool rtlBook) {
#if FREEINK_CAP_TOUCH
  if (!SETTINGS.touchReaderControls || !input.hasTouch()) return tap_zones::Action::None;
  int x = 0;
  int y = 0;
  if (!input.wasScreenTapped(x, y)) return tap_zones::Action::None;
  const int cell = tap_zones::hit(x, y, renderer.getScreenWidth(), renderer.getScreenHeight(), rtlBook);
  return static_cast<tap_zones::Action>(SETTINGS.tapZones[cell]);
#else
  return tap_zones::Action::None;
#endif
}
struct TouchPageTurn {
  bool prev;
  bool next;
  unsigned long heldMs;
};

struct PageTurnResult {
  bool prev;
  bool next;
  bool fromTilt;
  // Net pages to move this frame (queued-input aggregation §3.4): positive =
  // forward, 0 = netted out. Single-shot sources (touch zones, tilt, power
  // turn, home-key NextPage) contribute ±1 each.
  int steps;
};

// detectPageTurn plus magnitude: the drained per-button edge counts of the
// direction trigger sets are netted into ONE jump (issue #259 — N rapid
// presses land as a single N-page jump in one refresh). The boolean fields
// keep their exact previous meaning; long-press handling (chapter skip /
// orientation change) still keys off them, never off the magnitude.
// `touch` folds the touch page-turn zones into the same frame's net.
inline PageTurnResult detectPageTurnSteps(const MappedInputManager& input,
                                          const TouchPageTurn& touch = {false, false, 0}) {
  const bool usePress = SETTINGS.longPressButtonBehavior == SETTINGS.OFF;
  const bool tiltNext = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedForward();
  const bool tiltPrev = SETTINGS.tiltPageTurn && halTiltSensor.wasTiltedBack();
  const auto frontButtons = getFrontPageTurnButtons(input);
  // Fire the long-press latches first (release mode): wasLongPressed arms the
  // release suppression its own edge class relies on, exactly as the boolean
  // read below does. The drained counts then reflect the same edge class the
  // boolean check tests — a long-press hold's own release is suppressed, so a
  // hold still nets ±1 through its boolean path, never double through counts.
  const auto pageButtonTriggered = [&](const MappedInputManager::Button button) {
    if (usePress) return input.wasPressed(button);
    return input.wasLongPressed(button, SKIP_HOLD_MS) || input.wasReleased(button);
  };
  const auto pageButtonCount = [&](const MappedInputManager::Button button) {
    return usePress ? input.wasPressedCount(button) : input.wasReleasedCount(button);
  };
  turnnet::TriggerCounts counts;
  counts.nextCount = static_cast<uint8_t>(pageButtonCount(MappedInputManager::Button::PageForward)) +
                     pageButtonCount(frontButtons.next);
  counts.prevCount = static_cast<uint8_t>(pageButtonCount(MappedInputManager::Button::PageBack)) +
                     pageButtonCount(frontButtons.previous);
  counts.touchNext = touch.next;
  counts.touchPrev = touch.prev;
  counts.tiltNext = tiltNext;
  counts.tiltPrev = tiltPrev;
  counts.powerTurn = SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PAGE_TURN && input.wasPowerSingleClick();
  counts.homeNextPage = input.homeButtonAction() == HomeButtonAction::NextPage;
  const bool prev = tiltPrev || pageButtonTriggered(MappedInputManager::Button::PageBack) ||
                    pageButtonTriggered(frontButtons.previous) || touch.prev;
  const bool next = counts.homeNextPage || tiltNext || pageButtonTriggered(MappedInputManager::Button::PageForward) ||
                    counts.powerTurn || pageButtonTriggered(frontButtons.next) || touch.next;
  return {prev, next, tiltPrev || tiltNext, turnnet::net(counts)};
}

inline TouchPageTurn detectTouchPageTurn(const GfxRenderer& renderer, const MappedInputManager& input,
                                         const bool rtlBook = false) {
  TouchPageTurn result{false, false, 0};
  if (!SETTINGS.touchReaderControls || !input.hasTouch()) {
    return result;
  }

  // A slow swipe never becomes a long-press chapter skip.
  const auto dir = input.wasSwipe();
  if (dir != MappedInputManager::SwipeDir::None) {
    result.next = dir == (rtlBook ? MappedInputManager::SwipeDir::Right : MappedInputManager::SwipeDir::Left) &&
                  SETTINGS.nextPageSwipe;
    result.prev = dir == (rtlBook ? MappedInputManager::SwipeDir::Left : MappedInputManager::SwipeDir::Right) &&
                  SETTINGS.prevPageSwipe;
    return result;
  }

  const auto action = tappedZoneAction(renderer, input, rtlBook);
  result.next = action == tap_zones::Action::Next;
  result.prev = action == tap_zones::Action::Prev;
  if (result.next || result.prev) result.heldMs = gpio.lastTouchHeldMs();
  return result;
}

// Tap on a tap-zone cell set to Reader Menu (the center cell by default), the
// tap path into the reader menu on every touch board.
inline bool isTouchMenuTap(const GfxRenderer& renderer, const MappedInputManager& input, const bool rtlBook = false) {
  return tappedZoneAction(renderer, input, rtlBook) == tap_zones::Action::Menu;
}

// Reader menu opens on the menu edge-swipe or a Reader Menu cell tap. Home-key
// actions are configured separately from screen gestures.
// ActivityManager takes the top-edge swipe for the control center first.
// Swipe Up still opens the menu with touch off; the tap does not.
inline bool isTouchMenuGesture(const GfxRenderer& renderer, const MappedInputManager& input,
                               const bool rtlBook = false) {
  if (!input.hasTouch()) return false;
  if (input.wasMenuGesture()) return true;
  // Bottom-edge up-swipe variant: only selectable on home-key boards, where
  // Home is the capacitive key and the bottom edge is otherwise unused.
  if (SETTINGS.menuSwipeUp && input.wasReaderMenuSwipeUp()) return true;
  return isTouchMenuTap(renderer, input, rtlBook);
}

// One helper, blocking or deferred: the async form starts the refresh and
// returns so the caller can overlap CPU work with the panel's refresh time.
// Async callers must not touch the framebuffer until
// renderer.waitRefreshComplete() and must rebuild the differential baseline
// before the next page turn (the tiled grayscale cleanup does).
inline void displayWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh, bool async = false) {
  const auto mode = (pagesUntilFullRefresh <= 1) ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
  if (async) {
    renderer.displayBufferAsync(mode);
  } else {
    renderer.displayBuffer(mode);
  }
  if (pagesUntilFullRefresh <= 1) {
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    pagesUntilFullRefresh--;
  }
}

// Display the B/W base of a page whose grayscale pass follows. Panels that
// combine the base (Paper Mono) defer the activation so base + gray planes go
// out as one waveform — displaying the base separately makes the gray pass
// re-drive the whole text body (a visible flash). Other panels display
// normally. Same refresh-cadence bookkeeping as displayWithRefreshCycle.
inline void displayBaseWithRefreshCycle(const GfxRenderer& renderer, int& pagesUntilFullRefresh) {
  if (renderer.grayscaleCapabilities().base != HalDisplay::GrayscaleBase::Combined) {
    displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
    return;
  }
  const auto mode = (pagesUntilFullRefresh <= 1) ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
  renderer.displayGrayscaleBase(mode);
  if (pagesUntilFullRefresh <= 1) {
    pagesUntilFullRefresh = SETTINGS.getRefreshFrequency();
  } else {
    pagesUntilFullRefresh--;
  }
}

// Book page presentation: lets the panel use its reading waveform.
struct ReaderRefreshScope {
  ReaderRefreshScope() { display.setReaderRefresh(true); }
  ~ReaderRefreshScope() { display.setReaderRefresh(false); }
  ReaderRefreshScope(const ReaderRefreshScope&) = delete;
  ReaderRefreshScope& operator=(const ReaderRefreshScope&) = delete;
};

struct BackNavCallback {
  void* ctx;
  void (*fn)(void*);
};

// Returns true if the back button was consumed (caller should return).
// Long press (>= GO_BACK_OR_HOME_MS):
// - default: go to file browser
// - with backShortToFileBrowser: go home
// Short press (< GO_BACK_OR_HOME_MS):
// - default: go home
// - with backShortToFileBrowser: go to file browser.
inline bool handleBackNavigation(const MappedInputManager& mappedInput, ActivityManager& activityManager,
                                 const char* filePath, BackNavCallback goHome) {
  if (mappedInput.homeButtonAction() == HomeButtonAction::FileBrowser) {
    activityManager.goToFileBrowser(filePath);
    return true;
  }

  // The reading surface deliberately has no left-edge swipe-to-exit path: in
  // swipe page-turn mode a right swipe must page back instead. Home remains
  // available through the board's dedicated Home gesture/key. Back swipes stay
  // available in menus and other activities; only this reader-surface handler
  // ignores them. Physical Back buttons are unaffected: isPressed() is
  // button-only, and this guard skips just the gesture's own release frame.
  if (mappedInput.wasBackGesture()) {
    return false;
  }

  const bool isBackSharedWithPower = (BoardConfig::ACTIVE.input.back == BoardConfig::ACTIVE.input.power &&
                                      BoardConfig::ACTIVE.input.back != BoardConfig::PIN_UNASSIGNED);
  const bool backTriggered =
      (!isBackSharedWithPower && mappedInput.wasLongPressed(MappedInputManager::Button::Back, GO_BACK_OR_HOME_MS)) ||
      (mappedInput.wasReleased(MappedInputManager::Button::Back) &&
       (!isBackSharedWithPower || mappedInput.getHeldTime() < GO_BACK_OR_HOME_MS));
  if (!backTriggered) return false;

  const bool longPress = mappedInput.getHeldTime() >= GO_BACK_OR_HOME_MS;
  if (longPress != SETTINGS.backShortToFileBrowser) {
    activityManager.goToFileBrowser(filePath);
  } else {
    goHome.fn(goHome.ctx);
  }
  return true;
}

}  // namespace ReaderUtils
