#include "EpubReaderChapterSelectionActivity.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <I18n.h>

#include <string>

#include "ChapterJumpBar.h"
#ifdef SAMOS_PRODUCT
#include "CrossPointSettings.h"
#include "sam/SamData.h"
#include "sam/SamUiFont.h"
#endif
#include "MappedInputManager.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/UIThemeTokens.h"

namespace fui = freeink::ui;

EpubReaderChapterSelectionActivity::EpubReaderChapterSelectionActivity(GfxRenderer& renderer,
                                                                       MappedInputManager& mappedInput,
                                                                       const std::shared_ptr<Epub>& epub,
                                                                       const int currentSpineIndex,
                                                                       const int currentTocIndex)
    : UiListActivity("EpubReaderChapterSelection", renderer, mappedInput, false, true),
      epub(epub),
      currentSpineIndex(currentSpineIndex),
      currentTocIndex(currentTocIndex) {}

void EpubReaderChapterSelectionActivity::onEnter() {
  UiListActivity::onEnter();
  // ±100 jump bar buttons (value -1/+1); the row action is the only other
  // handler on this screen, well inside the app's six-handler budget.
  app.on(
      ACTION_USER,
      [](const fui::ActionEvent& event, void* user) {
        static_cast<EpubReaderChapterSelectionActivity*>(user)->jumpChapters(event.value);
      },
      this);

  // The reader underneath pins its page-render glyph arenas while this
  // overlay is up. clearCache() is heap-adaptive: below the retention floor
  // it frees them (the next page render's PrewarmScope rebuilds them at
  // normal page-turn cost), giving this list room to keep every row's
  // fallback glyphs resident — otherwise each repaint re-reads the visible
  // rows' glyphs from SD.
  if (auto* fcm = renderer.getFontCacheManager()) {
    fcm->clearCache();
  }

  if (!epub) {
    return;
  }

  // Start with the current chapter at the top of the viewport; the first
  // screen build pulls the viewport to it (ListNav follow-on-build) and
  // materializes the row window there (refreshTocWindow in buildScreen).
  int tocIndex = currentTocIndex >= 0 && currentTocIndex < listCount()
                     ? currentTocIndex
                     : epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex == -1) {
    tocIndex = 0;
  }
  nav.selected = tocIndex;
}

// Materialize the ListItem/label window starting at `start` (clamped). TOC
// entries are SD LUT reads (getTocItem), so this runs only when the viewport
// leaves the current window. Finishes with a batch prewarm of the window's
// CJK fallback glyphs -- one bounded SD pass per list page; repaints inside
// the window stay RAM-only.
void EpubReaderChapterSelectionActivity::refreshTocWindow(const int start) {
  const int total = listCount();
  int clamped = start;
  if (clamped > total - TOC_WINDOW) clamped = total - TOC_WINDOW;
  if (clamped < 0) clamped = 0;
  if (clamped == windowStart) return;

  windowCount = total - clamped < TOC_WINDOW ? total - clamped : TOC_WINDOW;
  for (int i = 0; i < windowCount; i++) {
    const auto tocItem = epub->getTocItem(clamped + i);
    std::string indent(tocItem.level > 0 ? (tocItem.level - 1) * 2 : 0, ' ');
#ifdef SAMOS_PRODUCT
    // v3.3: chapter names follow the reader Simplified/Traditional
    // display switch, like the body text and the bottom bar.
    windowLabels[i] = indent + sam::convertForDisplay(tocItem.title, SETTINGS.samZhConvertMode);
#else
    windowLabels[i] = indent + tocItem.title;
#endif
    fui::ListItem item;
    item.label = windowLabels[i].c_str();
    item.actionValue = static_cast<int16_t>(clamped + i);
    windowItems[i] = item;
  }
  windowStart = clamped;

  struct PrewarmCtx {
    const std::string* labels;
    int count;
  } prewarmCtx{windowLabels, windowCount};
  renderer.prewarmFallbackText(
#ifdef SAMOS_PRODUCT
      // Rows draw in the menu font (builtin faces, v3.52); no SD glyph
      // prewarm is needed for them.
      sam::SAM_MENU_FONT_ID,
#else
      uiScaleSpec(true).bodyFontId,
#endif
      [](const void* ctx, uint32_t i) -> const char* {
        const auto* c = static_cast<const PrewarmCtx*>(ctx);
        return i < static_cast<uint32_t>(c->count) ? c->labels[i].c_str() : nullptr;
      },
      &prewarmCtx, static_cast<uint32_t>(windowCount));
}

void EpubReaderChapterSelectionActivity::activateIndex(const int index) {
  if (index < 0 || index >= listCount()) {
    return;
  }
  // The activated row leaves this screen (finish); a lingering flash would gray
  // an unrelated element on the next render.
  app.clearTapFlash();
  nav.selected = index;
  const auto tocItem = epub->getTocItem(index);
  if (tocItem.spineIndex == -1) {
    // Unresolvable entry: stay in the chapter list (the reader panel
    // shows a message for the same case) instead of cancelling back to
    // the menu as if the reader had pressed Back.
    return;
  } else {
    setResult(ChapterResult{tocItem.spineIndex, tocItem.anchor});
    finish();
  }
}

// Jump the selection to the next/previous hundred-chapter boundary
// (ChapterJump.h). Relative to the selection — the highlighted chapter the
// list opened on, and where the previous jump landed, so repeated taps
// chain 250 -> 300 -> 400. A clamped no-move (already first/last) does
// nothing; that button renders disabled.
void EpubReaderChapterSelectionActivity::jumpChapters(const int direction) {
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

bool EpubReaderChapterSelectionActivity::handleButtons() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return true;
  }

  if (!epub) {
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }

  return false;
}

void EpubReaderChapterSelectionActivity::buildScreen(UiScreen& screen) {
#ifdef SAMOS_PRODUCT
  // v3.52: chapter rows (and the ±100 jump buttons, also bodyText) at
  // the reader-menu size -- half a step above the old bodyText, same
  // SAM_MENU_FONT_ID binding as the reader menu. Restored at the end
  // of buildScreen so shared theme tokens never derive from it (same
  // pattern as EpubReaderMenuActivity).
  uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, sam::SAM_MENU_FONT_ID);
#endif
  const auto& metrics = uiThemeMetrics(true);
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // Content: the safe area minus the header band drawChrome paints the title in.
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
      static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height)), static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (!epub) {
#ifdef SAMOS_PRODUCT
    uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, uiScaleSpec(true).bodyFontId);
#endif
    return;
  }
  if (listCount() == 0) {
    screen.centeredText(tr(STR_NO_CHAPTERS), screen.theme().bodyText);
#ifdef SAMOS_PRODUCT
    uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, uiScaleSpec(true).bodyFontId);
#endif
    return;
  }

  // ±100 jump bar along the bottom edge; reserves its band before the list
  // viewport is measured. Only for TOCs longer than one jump step.
  const int total = listCount();
  if (chapter_jump::visible(total)) {
    const int current = nav.selected.load();
    chapter_jump::buildBar(screen, ACTION_USER, chapter_jump::target(current, total, -1) != current,
                           chapter_jump::target(current, total, +1) != current);
  }

  fui::ListProps props;
  props.count = static_cast<uint16_t>(total);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  // A jump pins its target to the viewport top (syncListViewport clamps it
  // near the end of the list); ordinary navigation keeps minimal follow.
  const int jumpAnchor = pendingJumpAnchor.exchange(-1);
  if (jumpAnchor >= 0) {
    const int maxTop = total - nav.pageRowsFor(total);
    nav.top = jumpAnchor < maxTop ? jumpAnchor : (maxTop > 0 ? maxTop : 0);
  }
  syncListViewport(screen, props);
  // Materialize the row window for the final viewport (syncListViewport just
  // applied follow/clamping to nav.top) and hand list() the window with its
  // absolute base index.
  refreshTocWindow(nav.top);
  props.items = windowItems;
  props.itemsWindowFirst = static_cast<uint16_t>(windowStart);
#ifdef SAMOS_PRODUCT
  // One line per chapter at the menu size; row height derives from the
  // label font's line height, so rows grow with the glyphs and the
  // viewport scrolls instead of overlapping.
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 1;
#endif
  screen.list(props);
#ifdef SAMOS_PRODUCT
  uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, uiScaleSpec(true).bodyFontId);
#endif
}

void EpubReaderChapterSelectionActivity::drawChrome() {
  const auto& metrics = uiThemeMetrics(true);
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // v3.52: header title at the same menu size as the chapter rows.
#ifdef SAMOS_PRODUCT
  GUI.drawHeaderWithStyle(renderer, Rect{safe.x, safe.y + metrics.topPadding, safe.width, metrics.headerHeight},
                          tr(STR_SELECT_CHAPTER), nullptr, true, true, true, sam::SAM_MENU_FONT_ID);
#else
  GUI.drawHeaderWithStyle(renderer, Rect{safe.x, safe.y + metrics.topPadding, safe.width, metrics.headerHeight},
                          tr(STR_SELECT_CHAPTER), nullptr, true, true);
#endif
}
