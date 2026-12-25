#include "ReaderActivity.h"

#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <KOReaderCredentialStore.h>
#include <KOReaderDocumentId.h>
#include <Memory.h>

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "EpubReaderActivity.h"
#include "FrontlightControl.h"
#include "PageTurnBatch.h"
#include "ReaderUtils.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "TtfUiFallback.h"
#include "XtcReaderActivity.h"
#include "activities/RenderLock.h"
#include "sync/ReadingSessionLog.h"
#include "util/PluginEvents.h"

ReaderActivity::ReaderActivity(const char* name, GfxRenderer& renderer, MappedInputManager& mappedInput,
                               std::string bookPath, const bool allowFastInitialRefresh)
    : Activity(name, renderer, mappedInput), bookPath(std::move(bookPath)) {
  if (allowFastInitialRefresh) {
    const int refreshFrequency = SETTINGS.getRefreshFrequency();
    pagesUntilFullRefresh = refreshFrequency > 1 ? refreshFrequency : 2;
  }
}

std::unique_ptr<ReaderActivity> ReaderActivity::create(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                       std::string path, const bool allowFastInitialRefresh) {
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  const uint32_t profCtorStartMs = millis();
  LOG_INF("PROF", "phase=reader_ctor start");
#endif
  // ActivityManager requires heap ownership; each branch allocates exactly one screen-lifetime object.
  std::unique_ptr<ReaderActivity> activity;
  if (FsHelpers::hasXtcExtension(path)) {
    activity = makeUniqueNoThrow<XtcReaderActivity>(renderer, mappedInput, std::move(path), allowFastInitialRefresh);
  } else {
    activity = makeUniqueNoThrow<EpubReaderActivity>(renderer, mappedInput, std::move(path), allowFastInitialRefresh);
  }

  if (!activity) {
    LOG_ERR("READER", "OOM: reader activity");
  }
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  LOG_INF("PROF", "phase=reader_ctor dur=%lu", static_cast<unsigned long>(millis() - profCtorStartMs));
#endif
  return activity;
}

void ReaderActivity::applyInitialOrientation() { ReaderUtils::applyOrientation(renderer, SETTINGS.orientation); }

bool ReaderActivity::pageTurnBy(const int steps) {
  return pageturn::turnBy(steps, [this](const bool forward) {
    if (!pageTurn(forward)) return pageturn::Step::Blocked;
    return isAtEndOfBook() ? pageturn::Step::Boundary : pageturn::Step::Turned;
  });
}

void ReaderActivity::disableFastInitialRefresh() { pagesUntilFullRefresh = 0; }

void ReaderActivity::notePageTurn(const bool forward, const bool succeeded) {
  RenderLock lock(*this);
  readerSession.noteTurn(forward, succeeded);
}

void ReaderActivity::onEnter() {
  Activity::onEnter();

  if (!Storage.exists(bookPath.c_str())) {
    LOG_ERR("READER", "File does not exist: %s", bookPath.c_str());
    finish();
    return;
  }

  // Clear remembered book after opening it
  if (!APP_STATE.openEpubPath.empty()) {
    APP_STATE.openEpubPath.clear();
    // Cached progress belongs to the cleared book; drop it so the cover
    // screens recompute for the book being opened.
    APP_STATE.openBookProgressPercent = -1;
    APP_STATE.openBookTimeLeftSeconds = 0;
    APP_STATE.openBookPagesLeft = -1;
    // A session under this firmware manages the cache triple itself; the
    // pre-upgrade stats-record fallback no longer applies.
    APP_STATE.openBookCacheLegacy = false;
    APP_STATE.saveToFile();
  }

#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  const uint32_t profFontEnsureStartMs = millis();
  LOG_INF("PROF", "phase=font_ensure start");
#endif
  {
    RenderLock lock;
    sdFontSystem.ensureLoaded(renderer);
#if CROSSPOINT_TTF_UI_FALLBACK
    freeink::book::ttfUiFallback.update(renderer);
#endif
  }
#if defined(BOOK_PROFILE) && defined(ENABLE_SERIAL_LOG)
  LOG_INF("PROF", "phase=font_ensure dur=%lu", static_cast<unsigned long>(millis() - profFontEnsureStartMs));
#endif
  applyInitialOrientation();

  if (!loadBook()) {
    if (!handleLoadFailure()) finish();
    return;
  }

  requestUpdate();
}

void ReaderActivity::rememberBookOnceRendered() {
  if (bookRemembered || !pageRendered.load(std::memory_order_acquire)) return;
  bookRemembered = true;
  APP_STATE.openEpubPath = bookPath;
  APP_STATE.saveToFile();
  RECENT_BOOKS.addBook(bookPath, getBookTitle(), getBookAuthor(), getBookThumbBmpPath());
  const pluginevents::Var openVars[] = {{"book", bookPath.c_str()}};
  pluginevents::emit(pluginevents::Event::ReaderOpen, openVars, 1);
}

void ReaderActivity::onGoHomeRequested() { onGoHome(); }

void ReaderActivity::deliverCompletionHandoff(const CompletionHandoff& handoff) {
  switch (handoff.target) {
    case CompletionHandoff::Target::OpenBook:
      onSelectBook(handoff.bookPath);
      return;
    case CompletionHandoff::Target::Home:
    case CompletionHandoff::Target::None:
      onGoHome();
      return;
  }
}

void ReaderActivity::onExit() {
  Activity::onExit();

  // The first page can finish rendering after the last reader loop.
  rememberBookOnceRendered();

  // Keep rebuildable font buffers from pinning the heap between reading sessions.
  if (auto* fontCache = renderer.getFontCacheManager()) {
    fontCache->releaseSdFontCaches();
  }

  LOG_INF("MEM", "reader exit: free=%u max_block=%u", (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMaxAllocHeap());

  // Flush BEFORE the ReaderExit event: the session's final progress must be
  // durable before a subscriber can act on the exit notification.
  flushReaderSession();

  // Cache the session's final reading progress for the cover sleep/shutdown
  // screens: SleepActivity reads this instead of reloading book metadata from
  // SD during those transitions. Seeding before saveToFile() below also
  // persists it for the timer-wake shutdown path.
  if (bookRemembered) {
    const ScreenshotInfo info = getScreenshotInfo();
    // Without a laid-out page the percent was never computed; keep the cache
    // unset so the sleep screens recompute from SD instead of showing a
    // fabricated 0%.
    if (info.progressKnown) {
      APP_STATE.openBookProgressPercent = static_cast<int8_t>(std::clamp(info.progressPercent, 0, 100));
    }
  }

  if (pluginevents::anySubscriber(pluginevents::Event::ReaderExit)) {
    const ScreenshotInfo info = getScreenshotInfo();
    char percent[8];
    char endPercent[8];
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    const pluginevents::Var vars[] = {{"book", bookPath.c_str()}, {"percent", percent}, {"end_percent", endPercent}};
    pluginevents::emit(pluginevents::Event::ReaderExit, vars, 3);
  }

  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  APP_STATE.readerActivityLoadCount = 0;
  APP_STATE.saveToFile();

  // Persist frontlight changes made while reading (side-edge drag, the More
  // panel's light row). Deferred to this boundary — never at modification time
  // — so a drag costs no SD writes; covers leaving the book for every reader
  // type. Sleep/power-off are covered by main.cpp's own flush.
  frontlight::persistIfDirty();

  endOfBookOptions.reset();
  endOfBookOptionsReady.store(false, std::memory_order_release);
}

void ReaderActivity::prepareForSleep() { flushReaderSession(); }

void ReaderActivity::flushReaderSession() {
  if (!readerSession.isEmitWorthy()) {
    readerSession.reset();
    return;
  }

  // The history uses the id progress sync uses, so the server files a session under the same book.
  // Plugins always receive the binary id; hash the file only when one of the two needs it.
  const bool subscribed = pluginevents::anySubscriber(pluginevents::Event::ReaderSession);
  const bool binaryMatch = KOREADER_STORE.getMatchMethod() == DocumentMatchMethod::BINARY;
  const std::string document = (subscribed || binaryMatch) ? KOReaderDocumentId::calculate(bookPath) : std::string();
  readingSessionLog::append(binaryMatch ? document : KOReaderDocumentId::calculateFromFilename(bookPath), bookPath,
                            getBookTitle(), readerSession.startTime(), readerSession.startFromChip(),
                            readerSession.durationSeconds(), readerSession.startProgressBp(),
                            readerSession.endProgressBp());

  const bool validDocument =
      document.size() == 32 && std::all_of(document.begin(), document.end(), [](const unsigned char c) {
        return std::isdigit(c) || (c >= 'a' && c <= 'f');
      });
  if (subscribed && validDocument) {
    char startTime[24];
    char endTime[24];
    char duration[16];
    char startProgress[8];
    char endProgress[8];
    snprintf(startTime, sizeof(startTime), "%lld", static_cast<long long>(readerSession.startTime()));
    snprintf(endTime, sizeof(endTime), "%lld", static_cast<long long>(readerSession.endTime()));
    snprintf(duration, sizeof(duration), "%lu", static_cast<unsigned long>(readerSession.durationSeconds()));
    snprintf(startProgress, sizeof(startProgress), "%u", readerSession.startProgressBp());
    snprintf(endProgress, sizeof(endProgress), "%u", readerSession.endProgressBp());
    const pluginevents::Var vars[] = {{"book", bookPath.c_str()},       {"document", document.c_str()},
                                      {"start_time", startTime},        {"end_time", endTime},
                                      {"duration_seconds", duration},   {"start_progress_bp", startProgress},
                                      {"end_progress_bp", endProgress}, {"progress_scale", "10000"}};
    pluginevents::emit(pluginevents::Event::ReaderSession, vars, 8);
  }
  readerSession.reset();
}

bool ReaderActivity::handleBackNavigation() {
  return ReaderUtils::handleBackNavigation(
      mappedInput, activityManager, bookPath.c_str(),
      {this, [](void* ctx) { static_cast<ReaderActivity*>(ctx)->onGoHomeRequested(); }});
}

bool ReaderActivity::handleEndOfBookReached() {
  if (!isAtEndOfBook()) {
    readerEndEmitted = false;
    return false;
  }
  if (readerEndEmitted) return false;
  readerEndEmitted = true;

  bool replacementArmed = false;
  if (pluginevents::anySubscriber(pluginevents::Event::ReaderEnd)) {
    const ScreenshotInfo info = getScreenshotInfo();
    char percent[8];
    char endPercent[8];
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    snprintf(endPercent, sizeof(endPercent), "%d", info.endProgressPercent);
    const pluginevents::Var vars[] = {{"book", bookPath.c_str()}, {"percent", percent}, {"end_percent", endPercent}};
    replacementArmed = pluginevents::emit(pluginevents::Event::ReaderEnd, vars, 3);
  }

  // Full takeover: only when a "replaces: end of book" handler actually armed
  // (passed metadata filtering), not merely because one is subscribed. If
  // filtering left no replacement, fall through so the firmware menu still draws.
  if (replacementArmed) {
    onEndOfBookReplaced();    // the book is finished; commit finished-book handling (subclass)
    onReturnFromEndOfBook();  // no redraw: the app covers the screen, and the reader repaints when it closes
    return true;
  }
  return false;
}

#if FREEINK_CAP_TOUCH
bool ReaderActivity::handleTapZone(const bool rtlBook) {
  const auto action = ReaderUtils::tappedZoneAction(renderer, mappedInput, rtlBook);
  if (action == tap_zones::Action::None || action == tap_zones::Action::Prev || action == tap_zones::Action::Next ||
      action == tap_zones::Action::Menu) {
    return false;
  }
  return onTapZoneAction(action);
}

bool ReaderActivity::onTapZoneAction(const tap_zones::Action action) {
  switch (action) {
    case tap_zones::Action::Back:
      haptic_feedback::touchAction();
      if (SETTINGS.backShortToFileBrowser) {
        activityManager.goToFileBrowser(bookPath);
      } else {
        onGoHome();
      }
      return true;
    case tap_zones::Action::FullRefresh:
      haptic_feedback::touchAction();
      handleForcedRefresh();
      return true;
    default:
      return false;
  }
}
#endif

void ReaderActivity::clearEndOfBookOptionsIfNeeded() {
  if (isAtEndOfBook() || !endOfBookOptionsReady.load(std::memory_order_acquire)) return;

  RenderLock lock(*this);
  endOfBookOptionsReady.store(false, std::memory_order_release);
  endOfBookOptions.reset();
}

bool ReaderActivity::endOfBookMenuActive() const {
  return isAtEndOfBook() && endOfBookOptionsReady.load(std::memory_order_acquire) && endOfBookOptions->menuActive();
}

bool ReaderActivity::handleEndOfBookMenu(const bool suppressConfirmRelease) {
  if (suppressConfirmRelease || !endOfBookMenuActive()) {
    return false;
  }

  std::string openPath;
  switch (endOfBookOptions->handleMenuInput(mappedInput, &openPath)) {
    case EndOfBookOptions::Action::OpenBook:
      // ADR-10: completion first; the achievement screen owns the picked book.
      onCompletionExitRequested(CompletionHandoff::openBook(openPath));
      return true;
    case EndOfBookOptions::Action::GoHome:
      onCompletionExitRequested(CompletionHandoff::home());
      return true;
    case EndOfBookOptions::Action::LastPage:
      onReturnFromEndOfBook();
      requestUpdate();
      return true;
    case EndOfBookOptions::Action::Redraw:
      requestUpdate();
      return true;
    case EndOfBookOptions::Action::None:
      return false;
  }

  return false;
}

bool ReaderActivity::handleEndOfBookPageTurn(const bool prevTriggered, const bool nextTriggered) {
  if (!isAtEndOfBook()) return false;

  if (endOfBookOptionsReady.load(std::memory_order_acquire) && endOfBookOptions->menuActive()) {
    return true;
  }
  if (nextTriggered) {
    onGoHomeRequested();
  } else if (prevTriggered) {
    onReturnFromEndOfBook();
    requestUpdate();
  }
  return true;
}

void ReaderActivity::loop() {
  rememberBookOnceRendered();
  clearEndOfBookOptionsIfNeeded();
  if (handleEndOfBookReached()) return;
  if (handleEndOfBookMenu()) return;
  if (handleFormatInput()) return;
  if (handleBackNavigation()) return;
#if FREEINK_CAP_TOUCH
  if (!isAtEndOfBook() && handleTapZone()) return;
#endif

  const auto touch = ReaderUtils::detectTouchPageTurn(renderer, mappedInput);
  const auto turn = ReaderUtils::detectPageTurnSteps(mappedInput, touch);
  if (!turn.prev && !turn.next) return;
  if (handleEndOfBookPageTurn(turn.prev, turn.next)) return;

  const unsigned long heldMs = (touch.prev || touch.next) ? touch.heldMs : mappedInput.getHeldTime();
  const bool skip = !turn.fromTilt && SETTINGS.longPressButtonBehavior == SETTINGS.CHAPTER_SKIP &&
                    heldMs >= ReaderUtils::SKIP_HOLD_MS;

  const bool changed = skip ? skipPages(turnnet::chapterSkipAmount(turn.next, 10)) : pageTurnBy(turn.steps);
  // A skip is navigation, not reading: it never counts toward session dwell.
  notePageTurn(!skip && !turn.prev, changed);
  if (changed && (touch.prev || touch.next)) haptic_feedback::touchAction(skip);
  requestUpdate();
}

void ReaderActivity::render(RenderLock&&) {
  if (isAtEndOfBook()) {
    if (!endOfBookOptions) {
      endOfBookOptions = makeUniqueNoThrow<EndOfBookOptions>(renderer);
      if (!endOfBookOptions) LOG_ERR("READER", "OOM: EndOfBookOptions");
    }
    renderer.clearScreen();
    if (endOfBookOptions) {
      endOfBookOptions->loadOnce(bookPath);
      // Release-publish AFTER loadOnce() so the main task's acquire load can't
      // observe an object whose names/selector are still being populated.
      endOfBookOptionsReady.store(true, std::memory_order_release);
      endOfBookOptions->render(renderer, mappedInput);
    }
    renderer.displayBuffer();
    onEndOfBookRendered();
    markPageRendered();
    bool fromChip = false;
    const int64_t epoch = readingSessionLog::clockNow(&fromChip);
    readerSession.onRenderComplete(millis(), epoch, fromChip, getProgressBasisPoints());
    return;
  }

  renderBook();
  bool fromChip = false;
  const int64_t epoch = readingSessionLog::clockNow(&fromChip);
  readerSession.onRenderComplete(millis(), epoch, fromChip, getProgressBasisPoints());
}

bool ReaderActivity::handleForcedRefresh() {
  {
    RenderLock lock(*this);
    pagesUntilFullRefresh = 1;
    forcedRefreshPending = true;
  }
  requestUpdate();
  return true;
}
