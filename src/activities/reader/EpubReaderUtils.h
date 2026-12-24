#pragma once

#include <CrossPointSettings.h>
#include <Epub/Page.h>
#include <Epub/PageLink.h>
#include <GfxRenderer.h>
#include <Logging.h>

#include <algorithm>
#include <vector>

#include "../../ProgressManager.h"

namespace EpubReaderUtils {

// Draws a page as the reader shows it: its content, then the reading guidelines when they are on.
__attribute__((noinline)) inline void renderPage(GfxRenderer& renderer, const Page& page, const int fontId, const int x,
                                                 const int y) {
  page.render(renderer, fontId, x, y);
  if (!SETTINGS.readingGuidelinesEnabled) return;
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int bodyWidth = renderer.getScreenWidth() - left - right - 2 * SETTINGS.screenMargin;
  page.renderGuidelines(renderer, fontId, x, y, bodyWidth);
}

inline const PageLink* linkAtPoint(const std::vector<PageLink>& links, const int x, const int y, const int marginLeft,
                                   const int marginTop) {
  // Finger slop, plus a floor on the target width: a note marker is often a single superscript
  // digit only a few pixels wide. The box is never grown vertically beyond its own line, so
  // taps on the lines above and below still reach the page-turn zones.
  constexpr int TOUCH_SLOP = 6;
  constexpr int MIN_TOUCH_WIDTH = 28;
  const int pageX = x - marginLeft;
  const int pageY = y - marginTop;
  const auto it = std::find_if(links.begin(), links.end(), [pageX, pageY](const PageLink& link) {
    return link.contains(pageX, pageY, TOUCH_SLOP, MIN_TOUCH_WIDTH);
  });
  return it != links.end() ? &*it : nullptr;
}

}  // namespace EpubReaderUtils
