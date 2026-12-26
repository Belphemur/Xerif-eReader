#pragma once
#include <Logging.h>

#include <cassert>
#include <memory>
#include <string>
#include <utility>

#include "ActivityManager.h"  // for using the ActivityManager singleton
#include "ActivityResult.h"
#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "RenderLock.h"
#include "util/ScreenshotInfo.h"

class Activity {
  friend class ActivityManager;

 protected:
  std::string name;
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;

  ActivityResultHandler resultHandler;
  ActivityResult result;

 public:
  explicit Activity(std::string name, GfxRenderer& renderer, MappedInputManager& mappedInput)
      : name(std::move(name)), renderer(renderer), mappedInput(mappedInput) {}
  virtual ~Activity() = default;
  virtual void onEnter();
  virtual void onExit();
  // Last chance to queue activity-owned state before sleep events are drained.
  virtual void prepareForSleep() {}
  virtual void loop() {}

  virtual void render(RenderLock&&) {}

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  virtual void requestUpdate(bool immediate = false);

  // Request an immediate render and block until it completes.
  virtual void requestUpdateAndWait();

  virtual bool skipLoopDelay() { return false; }
  virtual bool preventAutoSleep() { return false; }
  // Inactivity-triggered deep sleep ACTION gate (docs/design/
  // 2026-12-14-auto-sleep-timeout-latch.md §4.A): called once the configured
  // timeout has expired, before deep sleep commits. Returning false DEFERS
  // the sleep action to a later loop tick WITHOUT resetting the inactivity
  // clock. Defaults to the activity's preventAutoSleep() hint so a foreground
  // session that asked the device to stay awake (web server, sync, download,
  // firmware flash, keyboard) keeps that protection for the sleep action —
  // the hint is still never an inactivity-clock reset. An activity may also
  // use this call to cancel and join its own SD/worker work; the reader does
  // (its background indexing hint is not a sleep blocker).
  virtual bool autoSleepAllowed() { return !preventAutoSleep(); }
  // Exclusive storage activities suspend global controls and normal activity
  // transitions so no filesystem code races a raw SD-card owner.
  virtual bool requiresExclusiveStorageLoop() const { return false; }
  virtual bool isReaderActivity() const { return false; }
  virtual bool acceptsRemoteInput() const { return false; }
  // Returns true when the activity schedules its own forced refresh.
  virtual bool handleForcedRefresh() { return false; }
  virtual bool isHomeActivity() const { return false; }
  // Every screen's frames go out as a 16-level image on panels
  // that take one (see GfxRenderer::beginGrayFrame). Book pages and screens
  // that run their own grayscale passes over a full-screen image opt out.
  virtual bool wantsGrayFrame() const { return !isReaderActivity(); }
  virtual bool handleHomeGesture() { return false; }
  virtual ScreenshotInfo getScreenshotInfo() const { return {}; }
  // False when a side-edge frontlight drag would fight this screen's own edge
  // gestures (the control center's sliders, the reader's chrome/menus).
  virtual bool allowsFrontlightSwipe() const { return true; }
  // False when the top-edge gesture must not push the frontlight panel over this screen.
  virtual bool allowsFrontlightPanelGesture() const { return true; }

  // Start a new activity without destroying the current one
  // Note: requestUpdate() will be invoked automatically once resultHandler finishes
  void startActivityForResult(std::unique_ptr<Activity>&& activity, ActivityResultHandler handler);

  // Set the result to be passed back to the previous activity when this activity finishes
  void setResult(ActivityResult&& newResult);

  // Finish this activity and return to the previous one on the stack (if any)
  static void finish();

  // Convenience method to facilitate API transition to ActivityManager
  // TODO: remove this in near future
  static void onGoHome(HomeMenuItem item = HomeMenuItem::NONE);
  static void onSelectBook(const std::string& path);
};
