#include "BookStatsActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

#include <utility>

#include "BookStatsView.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

BookStatsActivity::BookStatsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string title,
                                     std::string author, const BookReadingStats& initialStats,
                                     std::string initialBookCachePath, const GlobalReadingStats& initialGlobalStats,
                                     const InitialPage initialPage, const CompletionHandoff& completionHandoff)
    : Activity("BookStats", renderer, mappedInput),
      bookTitle(std::move(title)),
      bookAuthor(std::move(author)),
      bookCachePath(std::move(initialBookCachePath)),
      stats(initialStats),
      globalStats(initialGlobalStats),
      handoff(completionHandoff),
      page(initialPage == InitialPage::Achievement ? Page::Achievement : Page::Summary) {}

void BookStatsActivity::onEnter() {
  Activity::onEnter();
  // The card grid is laid out for portrait; it does not fit landscape heights.
  previousOrientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  // Truncate the book title once for the activity's lifetime. render() can
  // run repeatedly (one call per display refresh) and truncating a long
  // title on every frame would allocate a std::string + heap copy on each
  // call. bookTitle and screenWidth are both fixed from this point on, so
  // a single onEnter() computation is sufficient.
  if (!bookTitle.empty()) {
    truncatedTitle =
        renderer.truncatedText(UI_12_FONT_ID, bookTitle.c_str(), renderer.getScreenWidth() - 20, EpdFontFamily::BOLD);
    const int titleWidth = renderer.getTextWidth(UI_12_FONT_ID, truncatedTitle.c_str(), EpdFontFamily::BOLD);
    titleX = (renderer.getScreenWidth() - titleWidth) / 2;
  } else {
    titleX = -1;  // sentinel: render() falls back to tr(STR_READING_STATS) which is centered by the renderer
  }
  if (page == Page::Achievement && handoff.hasTarget() && mappedInput.hasTouch()) {
    achievementUi = makeUniqueNoThrow<UiAppHost>(renderer);
    if (!achievementUi) {
      LOG_ERR("BOOKSTATS", "OOM: achievement Continue control");
    } else {
      achievementUi->resetUi();
      achievementUi->app.on(kContinueAction, &BookStatsActivity::onContinueEvent, this);
      achievementUi->app.setScreen(&BookStatsActivity::achievementScreen, this);
    }
  }
  // First paint is ours to request (see GlobalStatsActivity::onEnter).
  requestUpdate();
}

void BookStatsActivity::onExit() {
  saveStats();
  achievementUi.reset();
  renderer.setOrientation(previousOrientation);
  Activity::onExit();
}

void BookStatsActivity::cycleEditField() { selectedEditField = (selectedEditField + 1) % 6; }

ReadingStatsDate BookStatsActivity::defaultDateForField(const bool finishedField) const {
  if (finishedField && stats.finishedDate.isValid()) {
    return stats.finishedDate;
  }
  if (!finishedField && stats.startDate.isValid()) {
    return stats.startDate;
  }
  if (finishedField && stats.startDate.isValid()) {
    return stats.startDate;
  }
  if (!finishedField && stats.finishedDate.isValid()) {
    return stats.finishedDate;
  }

  ReadingStatsDateTime now;
  if (getCurrentLocalReadingStatsDateTime(now)) {
    return now.date;
  }
  return ReadingStatsDate{2000, 1, 1};
}

void BookStatsActivity::applyCompletedState(const bool completed) {
  if (stats.isCompleted == completed) {
    return;
  }

  stats.isCompleted = completed;
  stats.completionAchievementPending = completed;
  stats.completionPromptDismissedAtHundred = false;
  // A completed book is done: pin the percent so the home screen and any
  // reader's onExit() skip (which trusts a completed record) never report a
  // stale partial value — matches the readers' setBookCompleted behavior.
  // Un-completing cannot restore the measured value (the pin overwrote the
  // only copy): report UNKNOWN instead of retaining 100 on an incomplete book.
  if (completed) {
    stats.lastBookProgressPercent = 100;
  } else {
    stats.lastBookProgressPercent = UNKNOWN_BOOK_PROGRESS_PERCENT;
  }
  // ADR-7: both finish-reading latches clear on every completion-state change
  // (same rule as the readers' setBookCompleted) — a book un-finished from the
  // stats screen must become finish-prompt-eligible in both bands again.
  stats.finishPromptDismissedFive = false;
  stats.finishPromptDismissedLate = false;
  if (completed) {
    globalStats.completedBooks++;
    if (!stats.finishedDateManual && !stats.finishedDate.isValid()) {
      ReadingStatsDateTime now;
      if (getCurrentLocalReadingStatsDateTime(now)) {
        stats.finishedDate = now.date;
      }
    }
  } else if (globalStats.completedBooks > 0) {
    globalStats.completedBooks--;
  }
}

void BookStatsActivity::normalizeEditedDates(const bool editedFinishedField) {
  if (!stats.startDate.isValid() || !stats.finishedDate.isValid()) {
    return;
  }
  if (compareReadingStatsDate(stats.finishedDate, stats.startDate) >= 0) {
    return;
  }

  if (editedFinishedField) {
    stats.startDate = stats.finishedDate;
  } else {
    stats.finishedDate = stats.startDate;
  }
}

void BookStatsActivity::clearEditedDate(const bool finishedField) {
  ReadingStatsDate& date = finishedField ? stats.finishedDate : stats.startDate;
  date.clear();

  if (finishedField) {
    stats.finishedDateManual = false;
    applyCompletedState(false);
  } else {
    stats.startDateManual = false;
  }

  didChangeStats = true;
  requestUpdate();
}

bool BookStatsActivity::shouldClearDateOnAdjust(const ReadingStatsDate& date, const bool finishedField,
                                                const int fieldIndex, const int delta) const {
  if (!date.isValid()) {
    return false;
  }

  switch (fieldIndex) {
    case 0:
      return (date.month == 1 && delta < 0) || (date.month == 12 && delta > 0);
    case 1: {
      const uint8_t monthDays = daysInMonth(date.year, date.month);
      return (date.day == 1 && delta < 0) || (date.day == monthDays && delta > 0);
    }
    case 2:
      return (date.year == 2000 && delta < 0) || (date.year == 2099 && delta > 0);
    default:
      return false;
  }
}

void BookStatsActivity::adjustSelectedDateField(const int delta) {
  const bool finishedField = selectedEditField >= 3;
  ReadingStatsDate& date = finishedField ? stats.finishedDate : stats.startDate;
  const int fieldIndex = selectedEditField % 3;

  if (shouldClearDateOnAdjust(date, finishedField, fieldIndex, delta)) {
    clearEditedDate(finishedField);
    return;
  }

  if (!date.isValid()) {
    date = defaultDateForField(finishedField);
  }

  switch (fieldIndex) {
    case 0: {
      int month = static_cast<int>(date.month) + delta;
      while (month < 1) {
        month += 12;
      }
      while (month > 12) {
        month -= 12;
      }
      date.month = static_cast<uint8_t>(month);
      break;
    }
    case 1: {
      const int monthDays = daysInMonth(date.year, date.month);
      int day = static_cast<int>(date.day) + delta;
      while (day < 1) {
        day += monthDays;
      }
      while (day > monthDays) {
        day -= monthDays;
      }
      date.day = static_cast<uint8_t>(day);
      break;
    }
    case 2: {
      int year = static_cast<int>(date.year) + delta;
      if (year < 2000) {
        year = 2099;
      } else if (year > 2099) {
        year = 2000;
      }
      date.year = static_cast<uint16_t>(year);
      break;
    }
    default:
      break;
  }

  const uint8_t monthDays = daysInMonth(date.year, date.month);
  if (date.day > monthDays) {
    date.day = monthDays;
  }

  if (finishedField) {
    stats.finishedDateManual = true;
    applyCompletedState(true);
  } else {
    stats.startDateManual = true;
  }
  normalizeEditedDates(finishedField);

  didChangeStats = true;
  requestUpdate();
}

void BookStatsActivity::saveStats() {
  if (!didChangeStats || !hasEditableBook()) {
    return;
  }

  // stats/globalStats can be inflated on-screen previews (the completion flow
  // passes a copy that already includes the in-flight session, which the
  // reader's onExit also records). Persist only the user-editable fields over
  // the on-disk records so those counters are never written twice.
  BookReadingStats diskStats = BookReadingStats::load(bookCachePath);
  diskStats.isCompleted = stats.isCompleted;
  diskStats.completionAchievementPending = stats.completionAchievementPending;
  diskStats.completionPromptDismissedAtHundred = stats.completionPromptDismissedAtHundred;
  // Persist the pinned 100% from applyCompletedState(true) so completed-from-
  // stats books display 100% everywhere, not a stale partial percent.
  diskStats.lastBookProgressPercent = stats.lastBookProgressPercent;
  // Persist the latches alongside the completion fields they are cleared with
  // in applyCompletedState(), so an edited book does not keep stale on-disk
  // latches from before the completion change.
  diskStats.finishPromptDismissedFive = stats.finishPromptDismissedFive;
  diskStats.finishPromptDismissedLate = stats.finishPromptDismissedLate;
  diskStats.startDate = stats.startDate;
  diskStats.finishedDate = stats.finishedDate;
  diskStats.startDateManual = stats.startDateManual;
  diskStats.finishedDateManual = stats.finishedDateManual;
  diskStats.save(bookCachePath);

  GlobalReadingStats diskGlobal = GlobalReadingStats::load();
  diskGlobal.completedBooks = globalStats.completedBooks;
  diskGlobal.save();
  didChangeStats = false;
}

void BookStatsActivity::deliverHandoff() {
  // Keep the handoff until replaceActivity() destroys this activity: an OOM in
  // goToReader() leaves us on this screen and the user can tap Continue again.
  switch (handoff.target) {
    case CompletionHandoff::Target::OpenBook:
      onSelectBook(handoff.bookPath);
      return;
    case CompletionHandoff::Target::Home:
      onGoHome();
      return;
    case CompletionHandoff::Target::None:
      // Not an EOB handoff: fall back to the historical achievement exit.
      {
        ActivityResult result;
        result.isCancelled = true;
        setResult(std::move(result));
      }
      finish();
      return;
  }
}

void BookStatsActivity::onContinueEvent(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<BookStatsActivity*>(user);
  if (!self->achievementUi) return;
  self->achievementUi->app.clearTapFlash();  // the tap leaves this screen
  self->continueRequested = true;
}

void BookStatsActivity::achievementScreen(UiAppHost::UiScreen& screen, void* user) {
  static_cast<BookStatsActivity*>(user)->buildAchievementScreen(screen);
}

void BookStatsActivity::buildAchievementScreen(UiAppHost::UiScreen& screen) {
  const auto button = BookStatsView::achievementContinueButtonRect(renderer, /*showButtonHints=*/true);
  fui::ButtonProps props;
  props.label = I18N.get(StrId::STR_CONTINUE);
  props.action = kContinueAction;
  props.inputMask = fui::InputTouch;
  props.text = screen.theme().bodyText;
  fui::button(screen.frame(),
              fui::Rect{static_cast<int16_t>(button.x), static_cast<int16_t>(button.y),
                        static_cast<int16_t>(button.width), static_cast<int16_t>(button.height)},
              props);
}

void BookStatsActivity::loop() {
  if (page == Page::EditDates) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      saveStats();
      page = Page::Summary;
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      cycleEditField();
      requestUpdate();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
        mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      adjustSelectedDateField(-1);
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
        mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      adjustSelectedDateField(1);
      return;
    }
    return;
  }

  if (page == Page::Achievement) {
    if (achievementUi) {
      const auto route = achievementUi->routeTouch(mappedInput);
      if (route.routed && achievementUi->app.invalidated()) requestUpdate();
      if (continueRequested) {
        continueRequested = false;
        deliverHandoff();
        return;
      }
    }
    // ADR-11: any physical key exits with the same handoff. Stats-menu
    // instances keep their existing key set: Up/Left are handoff exits only.
    const bool handoffExit = handoff.hasTarget();
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Down) ||
        mappedInput.wasReleased(MappedInputManager::Button::Right) ||
        (handoffExit && (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                         mappedInput.wasReleased(MappedInputManager::Button::Left)))) {
      if (handoff.hasTarget()) {
        deliverHandoff();
      } else {
        ActivityResult result;
        result.isCancelled = true;
        setResult(std::move(result));
        finish();
      }
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return;
  }

  // More (Right/Down) opens the date editor; Confirm keeps the reader-facing
  // Clear-pace contract so the existing result handler stays authoritative.
  if (mappedInput.wasReleased(MappedInputManager::Button::Right) ||
      mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    if (hasEditableBook()) {
      page = Page::EditDates;
      requestUpdate();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    setResult(ActivityResult{ClearPaceResult{}});
    finish();
  }
}

void BookStatsActivity::render(RenderLock&&) {
  if (page == Page::EditDates) {
    BookStatsView::renderEditBookDatesPage(renderer, &mappedInput, bookTitle, stats, selectedEditField,
                                           /*showButtonHints=*/true);
    renderer.displayBuffer();
    return;
  }
  if (page == Page::Achievement) {
    BookStatsView::renderReadingAchievementPage(renderer, &mappedInput, bookTitle, bookAuthor, stats, globalStats,
                                                /*showButtonHints=*/true,
                                                /*hasHandoff=*/handoff.hasTarget());
    if (achievementUi) achievementUi->renderUi();
    renderer.displayBuffer();
    return;
  }

  const float progressPercent = stats.lastBookProgressPercent == UNKNOWN_BOOK_PROGRESS_PERCENT
                                    ? -1.0f
                                    : static_cast<float>(stats.lastBookProgressPercent);
  BookStatsView::renderPerBookStatsPage(renderer, &mappedInput, bookTitle, stats, progressPercent,
                                        /*hasEstimatedTimeLeft=*/false, stats.estimatedTimeLeftSeconds,
                                        /*showButtonHints=*/true);

  const char* title = bookTitle.empty() ? tr(STR_READING_STATS) : truncatedTitle.c_str();
  if (titleX >= 0 && !bookTitle.empty()) {
    renderer.drawText(UI_12_FONT_ID, titleX, 15, title, true, EpdFontFamily::BOLD);
  } else if (bookTitle.empty()) {
    renderer.drawCenteredText(UI_12_FONT_ID, 15, title, true, EpdFontFamily::BOLD);
  }

  const auto labels =
      mappedInput.mapLabels(tr(STR_BACK), tr(STR_CLEAR_BOOK_PACE), "", hasEditableBook() ? tr(STR_MORE) : "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
