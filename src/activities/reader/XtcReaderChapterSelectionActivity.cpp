#include "XtcReaderChapterSelectionActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <algorithm>
#include <vector>

#include "ChapterJumpBar.h"
#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "components/UIScale.h"
#include "fontIds.h"
#ifdef SAMOS_PRODUCT
#include "sam/SamUiFont.h"
#endif

namespace fui = freeink::ui;

XtcReaderChapterSelectionActivity::XtcReaderChapterSelectionActivity(GfxRenderer& renderer,
                                                                     MappedInputManager& mappedInput,
                                                                     const std::shared_ptr<Xtc>& xtc,
                                                                     const uint32_t currentPage)
    : UiListActivity("XtcReaderChapterSelection", renderer, mappedInput), xtc(xtc), currentPage(currentPage) {}

int XtcReaderChapterSelectionActivity::findChapterIndexForPage(const uint32_t page) const {
  if (!xtc) {
    return 0;
  }

  const auto& chapters = xtc->getChapters();
  const auto chapter = std::find_if(chapters.begin(), chapters.end(), [page](const auto& candidate) {
    return page >= candidate.startPage && page <= candidate.endPage;
  });
  return chapter != chapters.end() ? static_cast<int>(chapter - chapters.begin()) : 0;
}

void XtcReaderChapterSelectionActivity::onEnter() {
  UiListActivity::onEnter();
  // ±100 jump bar buttons (value -1/+1); the row action is the only other
  // handler on this screen, well inside the app's six-handler budget.
  app.on(
      ACTION_USER,
      [](const fui::ActionEvent& event, void* user) {
        static_cast<XtcReaderChapterSelectionActivity*>(user)->jumpChapters(event.value);
      },
      this);

  if (!xtc) {
    return;
  }

  buildRowItems();

  // Open on the current chapter, which may sit past the first page; the first
  // screen build pulls the viewport to it (ListNav follow-on-build).
  nav.selected = findChapterIndexForPage(currentPage);
}

// Derives rowItems from the xtc's chapters. Called once from onEnter() since
// chapters are static for this screen's lifetime.
void XtcReaderChapterSelectionActivity::buildRowItems() {
  const auto& chapters = xtc->getChapters();
  rowItems.clear();
  rowItems.reserve(chapters.size());
  for (const auto& chapter : chapters) {
    fui::ListItem item;
    item.label = chapter.name.empty() ? tr(STR_UNNAMED) : chapter.name.c_str();
    item.actionValue = static_cast<int16_t>(rowItems.size());
    rowItems.push_back(item);
  }
}

void XtcReaderChapterSelectionActivity::activateIndex(const int index) {
  // The activated row leaves this screen (finish); a lingering flash would
  // gray an unrelated element on the next render.
  app.clearTapFlash();
  const auto& chapters = xtc->getChapters();
  if (!chapters.empty() && index >= 0 && index < static_cast<int>(chapters.size())) {
    nav.selected = index;
    setResult(PageResult{chapters[index].startPage});
    finish();
  }
}

// Jump the selection to the next/previous hundred-chapter boundary
// (ChapterJump.h), relative to the selection so repeated taps chain.
// A clamped no-move (already first/last) does nothing; that button
// renders disabled.
void XtcReaderChapterSelectionActivity::jumpChapters(const int direction) {
  const int total = listCount();
  if (!chapter_jump::visible(total)) {
    return;
  }
  const int current = nav.selected.load();
  const int target = chapter_jump::target(current, total, direction);
  if (target == current) {
    return;
  }
  pendingJumpAnchor.store(target);
  moveSelectionTo(target);
}

bool XtcReaderChapterSelectionActivity::handleButtons() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return true;
  }

  if (!xtc) {
    return true;  // no book: nothing else to route this pass
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }

  return false;
}

void XtcReaderChapterSelectionActivity::buildScreen(UiScreen& screen) {
#ifdef SAMOS_PRODUCT
  // v3.52: chapter rows at the reader-menu size, same binding as the
  // EPUB chapter list; restored at the end of buildScreen.
  uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, sam::SAM_MENU_FONT_ID);
#endif
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // Content: the safe area minus the header band drawChrome paints the title in.
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
      static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height)), static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (!xtc) {
#ifdef SAMOS_PRODUCT
    uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, uiScaleSpec(false).bodyFontId);
#endif
    return;
  }
  if (rowItems.empty()) {
    screen.centeredText(tr(STR_NO_CHAPTERS), screen.theme().bodyText);
#ifdef SAMOS_PRODUCT
    uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, uiScaleSpec(false).bodyFontId);
#endif
    return;
  }

  // ±100 jump bar along the bottom edge; reserves its band before the list
  // viewport is measured. Only for books longer than one jump step.
  const int total = listCount();
  if (chapter_jump::visible(total)) {
    const int current = nav.selected.load();
    chapter_jump::buildBar(screen, ACTION_USER, chapter_jump::target(current, total, -1) != current,
                           chapter_jump::target(current, total, +1) != current);
  }

  // rowItems is built once in onEnter() (see buildRowItems()) and reused
  // here on every repaint.
  fui::ListProps props;
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  // A jump pins its target to the viewport top (clamped near the end of
  // the list); ordinary navigation keeps minimal follow.
  const int jumpAnchor = pendingJumpAnchor.exchange(-1);
  if (jumpAnchor >= 0) {
    const int maxTop = total - nav.pageRowsFor(total);
    nav.top = jumpAnchor < maxTop ? jumpAnchor : (maxTop > 0 ? maxTop : 0);
  }
#ifdef SAMOS_PRODUCT
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 1;
#endif
  syncListViewport(screen, props);
  screen.list(props);
#ifdef SAMOS_PRODUCT
  uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, uiScaleSpec(false).bodyFontId);
#endif
}

void XtcReaderChapterSelectionActivity::drawChrome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  // Centered title in the header band the content margin reserves.
#ifdef SAMOS_PRODUCT
  // v3.52: header title at the same menu size as the chapter rows.
  const int titleFontId = sam::SAM_MENU_FONT_ID;
  const auto titleStyle = EpdFontFamily::REGULAR;
#else
  const int titleFontId = UI_12_FONT_ID;
  const auto titleStyle = EpdFontFamily::BOLD;
#endif
  const int titleWidth = renderer.getTextWidth(titleFontId, tr(STR_SELECT_CHAPTER), titleStyle);
  const int titleX = safe.x + (safe.width - titleWidth) / 2;
  const int titleY = safe.y + metrics.topPadding + (metrics.headerHeight - renderer.getLineHeight(titleFontId)) / 2;
  renderer.drawText(titleFontId, titleX, titleY, tr(STR_SELECT_CHAPTER), true, titleStyle);
}
