#pragma once

#include <I18n.h>

#include <algorithm>
#include <cstdint>

#include "ChapterJump.h"
#include "components/UiAppHost.h"
#include "components/controls/button.h"

// Bottom 上一百章 / 下一百章 button bar for the chapter-selection lists
// (target math in ChapterJump.h). Call from buildScreen() BEFORE
// syncListViewport()/list(): takeBottom() reserves the band so the list
// viewport is measured without it, the same way EpubReaderBookmarksActivity
// reserves its hint band. Both buttons ride one action id, value -1/+1;
// a direction with nowhere to jump (already at the first/last chapter)
// renders disabled and registers no hit rect.
namespace chapter_jump {

inline void buildBar(UiAppHost::UiScreen& screen, const freeink::ui::ActionId action, const bool canPrev,
                     const bool canNext) {
  namespace fui = freeink::ui;
  const auto& theme = screen.theme();
  // >= 12px between the buttons and above the band: adjacent touch targets
  // keep visible separation and their hit rects never overlap (minTouchSize
  // 0 keeps each hit rect exactly the drawn rect, LibraryListActivity-style).
  const int gap = std::max<int>(12, theme.spaceSm);
  const fui::Rect band = screen.takeBottom(theme.rowHeight, static_cast<int16_t>(gap));
  const int prevWidth = (band.width - gap) / 2;

  const auto button = [&](const fui::Rect rect, const char* label, const int16_t value, const bool enabled) {
    fui::ButtonProps props;
    props.label = label;
    props.action = action;
    props.value = value;
    props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
    props.enabled = enabled;
    props.text = theme.bodyText;
    props.styles = theme.button;
    props.minTouchSize = 0;
    fui::button(screen.frame(), rect, props);
  };
  button(fui::Rect{band.x, band.y, static_cast<int16_t>(prevWidth), band.height}, tr(STR_SAM_CHAPTER_PREV_100), -1,
         canPrev);
  button(fui::Rect{static_cast<int16_t>(band.x + prevWidth + gap), band.y,
                   static_cast<int16_t>(band.width - prevWidth - gap), band.height},
         tr(STR_SAM_CHAPTER_NEXT_100), +1, canNext);
}

}  // namespace chapter_jump
