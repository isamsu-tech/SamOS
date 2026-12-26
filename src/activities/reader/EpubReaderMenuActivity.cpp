#include "EpubReaderMenuActivity.h"

#include <GfxRenderer.h>
#include <HalFrontlight.h>
#include <I18n.h>

#include <array>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "ReaderUtils.h"
#include "components/UITheme.h"
#ifdef SAMOS_PRODUCT
#include "ZhConvert.h"
#include "components/UIScale.h"
#include "sam/SamData.h"
#include "sam/SamUiFont.h"
#endif
#include "components/themes/lyra/LyraTheme.h"

namespace fui = freeink::ui;

EpubReaderMenuActivity::EpubReaderMenuActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                               const std::string& title, const int currentPage, const int totalPages,
                                               const int bookProgressPercent, const uint8_t currentOrientation,
                                               const bool hasFootnotes, const bool hasBookmarks)
    : UiListActivity("EpubReaderMenu", renderer, mappedInput, false, true),
      title(title),
      pendingOrientation(currentOrientation),
      currentPage(currentPage),
      totalPages(totalPages),
      bookProgressPercent(bookProgressPercent) {
  buildMenuItems(menuItems, hasFootnotes, hasBookmarks);
  buildMenuRowItems();
}

// Populates menuRowItems's labels/actionValue from menuItems. Called once
// here since menuItems (and thus which rows exist) never changes after
// construction; buildScreen() only touches the two rows with a live value.
void EpubReaderMenuActivity::buildMenuRowItems() {
  for (size_t i = 0; i < menuItems.size() && i < MAX_MENU_ITEMS; i++) {
    fui::ListItem item;
    item.label = I18N.get(menuItems[i].labelId);
    item.actionValue = static_cast<int16_t>(i);
    menuRowItems[i] = item;
  }
}

void EpubReaderMenuActivity::buildMenuItems(std::vector<MenuItem>& items, bool hasFootnotes, bool hasBookmarks) {
  items.clear();
  items.reserve(MAX_MENU_ITEMS);
#ifdef SAMOS_PRODUCT
  // v3.7 user-specified reader menu (音樂 added v3.12 between 自動翻頁
  // and 書籤; 觸控區 / 自訂狀態列 added v3.49 before 刪除圖書緩存):
  // exactly these 16 rows, in this order. Screenshot / QR
  // page / go-home were removed from the menu (the actions themselves
  // stay for other entry points); footnotes and
  // frontlight no longer take a row either. Bookmarks always shows, even
  // with none saved yet, so the list never changes shape.
  (void)hasFootnotes;
  (void)hasBookmarks;
  items.push_back({MenuAction::SELECT_CHAPTER, StrId::STR_SELECT_CHAPTER});
  items.push_back({MenuAction::GO_TO_PERCENT, StrId::STR_GO_TO_PERCENT});
  items.push_back({MenuAction::TEXT_SETTINGS, StrId::STR_TEXT_SETTINGS});
  items.push_back({MenuAction::WEBDAV_SYNC, StrId::STR_SAM_WEBDAV_SYNC_MENU});
  items.push_back({MenuAction::NIGHT_MODE, StrId::STR_NIGHT_MODE});
  items.push_back({MenuAction::ZH_CONVERT, StrId::STR_SAM_ZH_CONVERT});
  items.push_back({MenuAction::VERTICAL_TEXT, StrId::STR_SAM_READING_DIRECTION});
  items.push_back({MenuAction::ROTATE_SCREEN, StrId::STR_SAM_DISPLAY_DIRECTION});
  items.push_back({MenuAction::AUTO_PAGE_TURN, StrId::STR_AUTO_TURN_PAGES_PER_MIN});
  items.push_back({MenuAction::MUSIC, StrId::STR_SAM_MUSIC});
  items.push_back({MenuAction::BOOKMARKS, StrId::STR_BOOKMARKS});
  items.push_back({MenuAction::TOGGLE_BOOKMARK, StrId::STR_TOGGLE_BOOKMARK});
  items.push_back({MenuAction::DICTIONARY, StrId::STR_LOOKUP});
  items.push_back({MenuAction::TOUCH_ZONES, StrId::STR_SAM_TOUCH_ZONES});
  items.push_back({MenuAction::CUSTOMISE_STATUS_BAR, StrId::STR_CUSTOMISE_STATUS_BAR});
  items.push_back({MenuAction::DELETE_CACHE, StrId::STR_DELETE_CACHE});
#else
  items.push_back({MenuAction::SELECT_CHAPTER, StrId::STR_SELECT_CHAPTER});
  if (hasFootnotes) {
    items.push_back({MenuAction::FOOTNOTES, StrId::STR_FOOTNOTES});
  }
  if (hasBookmarks) {
    items.push_back({MenuAction::BOOKMARKS, StrId::STR_BOOKMARKS});
  }
  items.push_back({MenuAction::TOGGLE_BOOKMARK, StrId::STR_TOGGLE_BOOKMARK});
  items.push_back({MenuAction::NIGHT_MODE, StrId::STR_NIGHT_MODE});
  if (Frontlight.present()) {
    items.push_back({MenuAction::FRONTLIGHT, StrId::STR_FRONTLIGHT});
  }
  items.push_back({MenuAction::DICTIONARY, StrId::STR_LOOKUP});
  items.push_back({MenuAction::ROTATE_SCREEN, StrId::STR_ORIENTATION});
  items.push_back({MenuAction::AUTO_PAGE_TURN, StrId::STR_AUTO_TURN_PAGES_PER_MIN});
  items.push_back({MenuAction::GO_TO_PERCENT, StrId::STR_GO_TO_PERCENT});
  items.push_back({MenuAction::SCREENSHOT, StrId::STR_SCREENSHOT_BUTTON});
  items.push_back({MenuAction::DISPLAY_QR, StrId::STR_DISPLAY_QR});
  items.push_back({MenuAction::GO_HOME, StrId::STR_GO_HOME_BUTTON});
  items.push_back({MenuAction::SYNC, StrId::STR_SYNC_PROGRESS});
  items.push_back({MenuAction::DELETE_CACHE, StrId::STR_DELETE_CACHE});
  items.push_back({MenuAction::TEXT_SETTINGS, StrId::STR_TEXT_SETTINGS});
#endif
}

void EpubReaderMenuActivity::closeCancelled() {
  ActivityResult result;
  result.isCancelled = true;
  result.data =
      MenuResult{-1, pendingOrientation,
                 static_cast<uint8_t>(
                     selectedPageTurnOption == 0 ? 0 : std::array<uint8_t, 5>{0, 1, 3, 6, 12}[selectedPageTurnOption])};
  setResult(std::move(result));
  finish();
}

bool EpubReaderMenuActivity::handleHomeGesture() {
  closeCancelled();
  return true;
}

void EpubReaderMenuActivity::activateIndex(const int index) {
  if (optionPopup.isActive()) return;
  // The activated row leaves this screen (popup or finish); a lingering flash
  // would gray an unrelated element on the next render.
  app.clearTapFlash();
  nav.selected = index;

  const auto selectedAction = menuItems[index].action;
  if (selectedAction == MenuAction::ROTATE_SCREEN) {
    optionPopup.show(StrId::STR_SAM_DISPLAY_DIRECTION, orientationLabels.data(), static_cast<int>(orientationLabels.size()),
                     pendingOrientation, [this](int idx) {
                       pendingOrientation = idx;
                       // Rotate the menu immediately. Only the renderer turns;
                       // SETTINGS.orientation stays unchanged so the reader's
                       // result handler still detects the change and reflows.
                       ReaderUtils::applyOrientation(renderer, pendingOrientation);
                       app.setDevice(uiTarget.deviceContext());  // hit rects follow the new frame
                       requestUpdate(true);
                     });
    requestUpdate();
    return;
  }

  if (selectedAction == MenuAction::AUTO_PAGE_TURN) {
    optionPopup.show(I18N.get(StrId::STR_AUTO_TURN_PAGES_PER_MIN), pageTurnLabels.data(),
                     static_cast<int>(pageTurnLabels.size()), selectedPageTurnOption, [this](int idx) {
                       selectedPageTurnOption = idx;
                       requestUpdate();
                     });
    requestUpdate();
    return;
  }

  if (selectedAction == MenuAction::NIGHT_MODE) {
    SETTINGS.screenInverted = SETTINGS.screenInverted == 0 ? 1 : 0;
    SETTINGS.saveToFile();
    requestUpdate();
    return;
  }

#ifdef SAMOS_PRODUCT
  if (selectedAction == MenuAction::ZH_CONVERT) {
    optionPopup.show(StrId::STR_SAM_ZH_CONVERT, zhConvertLabels.data(), static_cast<int>(zhConvertLabels.size()),
                     SETTINGS.samZhConvertMode, [this](int idx) {
                       SETTINGS.samZhConvertMode = static_cast<uint8_t>(idx);
                       SETTINGS.saveToFile();
                       if (idx != 0) sam::loadZhConvertTables();
                       zh_convert_set_mode(static_cast<zh_convert_mode_t>(idx));
                       requestUpdate();
                     });
    requestUpdate();
    return;
  }
#endif

#ifdef SAMOS_PRODUCT
  if (selectedAction == MenuAction::VERTICAL_TEXT) {
    optionPopup.show(StrId::STR_SAM_READING_DIRECTION, readingDirectionLabels.data(),
                     static_cast<int>(readingDirectionLabels.size()), SETTINGS.samReaderVertical ? 1 : 0,
                     [this](int idx) {
                       SETTINGS.samReaderVertical = idx ? 1 : 0;
                       SETTINGS.saveToFile();
                       requestUpdate();
                     });
    requestUpdate();
    return;
  }
#endif

  if (selectedAction == MenuAction::FRONTLIGHT) {
    const bool lightOn = !Frontlight.isOn();
    Frontlight.setOn(lightOn);
    SETTINGS.frontlightOn = lightOn ? 1 : 0;
    SETTINGS.saveToFile();
    requestUpdate();
    return;
  }

  setResult(MenuResult{static_cast<int>(selectedAction), pendingOrientation,
                       static_cast<uint8_t>(selectedPageTurnOption == 0
                                                ? 0
                                                : std::array<uint8_t, 5>{0, 1, 3, 6, 12}[selectedPageTurnOption])});
  finish();
}

bool EpubReaderMenuActivity::handleCustomInput() {
  return optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
}

bool EpubReaderMenuActivity::handleButtons() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    closeCancelled();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }

  return false;
}

void EpubReaderMenuActivity::buildScreen(UiScreen& screen) {
#ifdef SAMOS_PRODUCT
  // v3.51: menu text half a step above bodyText (SAM_MENU_FONT_ID,
  // bound by sam::applyUiFont() per 系統字型/字號: 12pt at 小, 14pt at
  // 中/正常/大, 16pt at 較大/特大). Rebind this screen's FONT_BODY slot
  // so bodyText (progress line, label, value) draws at the menu size;
  // restored at the end of buildScreen so the shared theme tokens --
  // refreshed from the body line height before every render -- never
  // derive from the menu size. Drawing is immediate-mode, so restoring
  // after screen.list() cannot affect this frame.
  uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, sam::SAM_MENU_FONT_ID);
#endif
  const auto& metrics = uiThemeMetrics(true);
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // Content: the safe area minus the header band GUI.drawHeader paints.
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
      static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height)), static_cast<int16_t>(safe.x)});

  // Progress summary where the old sub-header band sat.
  std::string progressLine;
  if (totalPages > 0) {
    progressLine = std::string(tr(STR_CHAPTER_PREFIX)) + std::to_string(currentPage) + "/" +
                   std::to_string(totalPages) + std::string(tr(STR_PAGES_SEPARATOR));
  }
  progressLine += std::string(tr(STR_BOOK_PREFIX)) + std::to_string(bookProgressPercent) + "%";
  const fui::Rect band = screen.takeTop(static_cast<int16_t>(metrics.tabBarHeight));
  const int16_t pad = screen.theme().headerSidePadding;
  screen.target().text(band.inset(fui::Insets{0, pad, 0, pad}), progressLine.c_str(), screen.theme().bodyText);
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  // menuRowItems's labels/actionValue were set once in the constructor (see
  // buildMenuRowItems()); only rows with live values need refreshing here.
  for (size_t i = 0; i < menuItems.size(); i++) {
    const auto action = menuItems[i].action;
    if (action == MenuAction::ROTATE_SCREEN) {
      menuRowItems[i].value = I18N.get(orientationLabels[pendingOrientation]);
    } else if (action == MenuAction::AUTO_PAGE_TURN) {
      menuRowItems[i].value = pageTurnLabels[selectedPageTurnOption];
    } else if (action == MenuAction::NIGHT_MODE) {
      GUI.setCheckboxRow(menuRowItems[i], SETTINGS.screenInverted);
    } else if (action == MenuAction::FRONTLIGHT) {
      GUI.setCheckboxRow(menuRowItems[i], Frontlight.isOn());
#ifdef SAMOS_PRODUCT
    } else if (action == MenuAction::ZH_CONVERT) {
      menuRowItems[i].value = I18N.get(zhConvertLabels[SETTINGS.samZhConvertMode % 3]);
    } else if (action == MenuAction::VERTICAL_TEXT) {
      menuRowItems[i].value = I18N.get(readingDirectionLabels[SETTINGS.samReaderVertical ? 1 : 0]);
#endif
    }
  }

  fui::ListProps props;
  props.items = menuRowItems;
  props.count = static_cast<uint16_t>(menuItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  // SamOS: keep the value clear of the scroll track and never cap its width;
  // regular weight only (bold CJK measures narrower than it draws and the
  // glyphs overlap -- see ReaderToolbarUi).
  props.valueInset = 28;
  props.valueMaxWidth = 0;
  props.textGap = 16;
  // v3.50: label + value at bodyText, one tier above the old smallText.
  // v3.51: bodyText here is the menu font (FONT_BODY slot rebound
  // above): 14pt at 中/正常/大 instead of the 12pt plateau, 16pt only
  // at 較大/特大 as before. Row height derives from the label font's
  // line height + touch padding (resolveListProps, Content policy on
  // this upstream-style screen), so rows grow with the glyphs and the
  // 16-row viewport scrolls instead of overlapping; maxLines=1 on both
  // sides keeps a wrapped second line out of the row.
  props.valueText = screen.theme().bodyText;
  props.valueText.bold = false;
  props.valueText.maxLines = 1;
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 1;
  syncListViewport(screen, props);
  screen.list(props);
#ifdef SAMOS_PRODUCT
  uiTarget.setFont(fui::GfxRendererTarget::FONT_BODY, uiScaleSpec(true).bodyFontId);
#endif
}

void EpubReaderMenuActivity::drawChrome() {
  const auto& metrics = uiThemeMetrics(true);
  const Rect screen = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  // Header via GUI.drawHeader (already FreeInkUI-themed) for the battery
  // indicator; the rest of the screen renders through the app. v3.52:
  // the book title at the top draws at the same menu size as the rows
  // below it (SAM_MENU_FONT_ID), not the smaller uiScale title size.
  const Rect header{screen.x, screen.y + metrics.topPadding, screen.width, metrics.headerHeight};
#ifdef SAMOS_PRODUCT
  GUI.drawHeaderWithStyle(renderer, header, title.c_str(), nullptr, true, true, true, sam::SAM_MENU_FONT_ID);
#else
  GUI.drawHeaderWithStyle(renderer, header, title.c_str(), nullptr, true, true);
#endif
}

void EpubReaderMenuActivity::render(RenderLock&&) {
  if (optionPopup.processRender(renderer, mappedInput)) return;

  renderer.clearScreen();
  drawChrome();

  renderUi();

  drawFooter();
  renderer.displayBuffer();
}
