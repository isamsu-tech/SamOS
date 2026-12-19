#include "AppsMenuActivity.h"

#include <I18n.h>

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <string>

#include "CrossPointSettings.h"
#include "InxItemLayout.h"
#include "OpdsServerStore.h"
#ifdef SAMOS_PRODUCT
#include <cstdio>

#include "RecentBooksStore.h"
#include "activities/apps/todo/TodoActivity.h"
#include "activities/apps/xiaozhi/XiaozhiActivity.h"
#endif
#include "components/SubpageLayout.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "components/icons/inx_apps.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "components/SamAaIcons.h"
#include "components/icons/samAppIcons.h"
#endif
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {

using appVisibility::appBit;
using appVisibility::AppId;

struct AppEntry {
  AppId id;
  StrId titleId;
  UIIcon icon;
  void (ActivityManager::*open)();  // nullptr: handled specially in openSelected()
};

#ifdef SAMOS_PRODUCT
// SamOS apps page: catalog order is fixed; hidden apps (Settings >
// 顯示應用程式) drop out and the rest reflow in order. Rounded cards (v2.5; diagonal
// rows in v1.9-v2.4), two per row, same type per row.
constexpr AppEntry kAppEntries[] = {
    // Rows, same type per row: reading / audio / study /
    // leisure+time / tools / transfer+AI.
    {AppId::Reading, StrId::STR_SAM_READING, UIIcon::Book, nullptr},
    {AppId::ReadingStats, StrId::STR_READING_STATS, UIIcon::ReadingStats, &ActivityManager::goToSamReadingStats},
    {AppId::Music, StrId::STR_SAM_MUSIC, UIIcon::Apps, nullptr},  // openSelected: no auto-play from Apps
    {AppId::Recorder, StrId::STR_SAM_RECORDER, UIIcon::Apps, nullptr},  // openSelected: no auto-record from Apps
    {AppId::Dictionary, StrId::STR_SAM_DICTIONARY, UIIcon::Book, &ActivityManager::goToDictionary},
    {AppId::Todo, StrId::STR_SAM_TODO, UIIcon::Apps, nullptr},
    {AppId::Sudoku, StrId::STR_SUDOKU_TITLE, UIIcon::Sudoku, &ActivityManager::goToSudoku},
    {AppId::Pomodoro, StrId::STR_SAM_POMODORO, UIIcon::Apps, &ActivityManager::goToPomodoro},
    {AppId::Calculator, StrId::STR_CALCULATOR_TITLE, UIIcon::Calculator, &ActivityManager::goToCalculator},
    {AppId::Wallpaper, StrId::STR_SAM_WALLPAPER, UIIcon::Standby, &ActivityManager::goToStandbySettings},
    {AppId::FileTransfer, StrId::STR_FILE_TRANSFER, UIIcon::Transfer, &ActivityManager::goToFileTransfer},
    {AppId::Xiaozhi, StrId::STR_SAM_XZ_TITLE, UIIcon::Apps, nullptr},
};
#else
constexpr AppEntry kAppEntries[] = {
    {AppId::FileTransfer, StrId::STR_FILE_TRANSFER, UIIcon::Transfer, &ActivityManager::goToFileTransfer},
    {AppId::OpdsBrowser, StrId::STR_OPDS_BROWSER, UIIcon::Opds, &ActivityManager::goToBrowser},
#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
    {AppId::WeRead, StrId::STR_WEREAD_TITLE, UIIcon::WeRead, &ActivityManager::goToWeRead},
#endif
#ifndef SAMOS_LEGACY_PRODUCT
    {AppId::AirPage, StrId::STR_AIRPAGE_TITLE, UIIcon::AirPage, &ActivityManager::goToAirPage},
#endif
#ifdef SAMOS_LEGACY_PRODUCT
    {AppId::ReadingStats, StrId::STR_READING_STATS, UIIcon::ReadingStats, &ActivityManager::goToSamReadingStats},
#else
    {AppId::ReadingStats, StrId::STR_READING_STATS, UIIcon::ReadingStats, &ActivityManager::goToReadingStatsMenu},
#endif
#if !defined(SAMOS_LEGACY_PRODUCT) || defined(SAMOS_PRODUCT)
    {AppId::Sudoku, StrId::STR_SUDOKU_TITLE, UIIcon::Sudoku, &ActivityManager::goToSudoku},
#endif
#ifndef SAMOS_PRODUCT
    {AppId::Gomoku, StrId::STR_GOMOKU_TITLE, UIIcon::Gomoku, &ActivityManager::goToGomoku},
#endif
#ifndef SAMOS_LEGACY_PRODUCT
    {AppId::Sokoban, StrId::STR_SOKOBAN_TITLE, UIIcon::Sokoban, &ActivityManager::goToSokoban},
#ifdef ENABLE_CHINESE_VERSION
    {AppId::ChineseChess, StrId::STR_CHINESE_CHESS_TITLE, UIIcon::ChineseChess, &ActivityManager::goToChineseChess},
#endif
    {AppId::Minesweeper, StrId::STR_MINESWEEPER_TITLE, UIIcon::Minesweeper, &ActivityManager::goToMinesweeper},
    {AppId::Game2048, StrId::STR_2048_TITLE, UIIcon::Game2048, &ActivityManager::goToGame2048},
    {AppId::UglyAvatar, StrId::STR_UGLY_AVATAR, UIIcon::Avatar, &ActivityManager::goToUglyAvatar},
    {AppId::Buddy, StrId::STR_BUDDY_TITLE, UIIcon::Buddy, &ActivityManager::goToBuddy},
    {AppId::PixelSwitch, StrId::STR_PIXEL_SWITCH_TITLE, UIIcon::PixelSwitch, &ActivityManager::goToPixelSwitch},
#endif
#ifndef SAMOS_PRODUCT
    {AppId::Calculator, StrId::STR_CALCULATOR_TITLE, UIIcon::Calculator, &ActivityManager::goToCalculator},
#endif
#ifndef SAMOS_LEGACY_PRODUCT
    {AppId::Woodfish, StrId::STR_WOODFISH_TITLE, UIIcon::Woodfish, &ActivityManager::goToWoodfish},
#endif
#ifdef SAMOS_LEGACY_PRODUCT
    // The one entry for Standby & power off (not repeated in Settings).
    {AppId::Standby, StrId::STR_SAM_POWER_PAGE_TITLE, UIIcon::Standby, &ActivityManager::goToStandbySettings},
#else
    {AppId::Standby, StrId::STR_STANDBY_TITLE, UIIcon::Standby, &ActivityManager::goToStandby},
#endif
};
#endif

constexpr int kAppCount = static_cast<int>(sizeof(kAppEntries) / sizeof(kAppEntries[0]));

constexpr int visibleAppCount(const uint32_t hiddenMask) {
  int count = 0;
  for (const auto& app : kAppEntries) {
    if ((hiddenMask & appBit(app.id)) == 0) {
      // cppcheck-suppress useStlAlgorithm
      ++count;
    }
  }
  return count;
}

constexpr int appIndexForVisibleIndex(const uint32_t hiddenMask, const int visibleIndex) {
  int visible = 0;
  for (int appIndex = 0; appIndex < kAppCount; ++appIndex) {
    if ((hiddenMask & appBit(kAppEntries[appIndex].id)) != 0) continue;
    if (visible++ == visibleIndex) return appIndex;
  }
  return -1;
}

constexpr uint32_t effectiveHiddenMask(const uint32_t hiddenMask, const bool hasOpdsServers) {
  uint32_t effective = hiddenMask;
  if (!hasOpdsServers) effective |= appBit(AppId::OpdsBrowser);
  return effective;
}

constexpr bool appIdsAreUnique() {
  for (int i = 0; i < kAppCount; ++i) {
    for (int j = i + 1; j < kAppCount; ++j) {
      if (kAppEntries[i].id == kAppEntries[j].id) return false;
    }
  }
  return true;
}

static_assert(kAppCount <= 32, "the app catalog must fit hiddenAppsMask");
static_assert(static_cast<uint8_t>(AppId::Count) <= 32, "hiddenAppsMask supports at most 32 stable app IDs");
static_assert(appIdsAreUnique(), "stable app IDs must not be reused");
static_assert(visibleAppCount(0) == kAppCount, "a zero mask must show every compiled app");
static_assert(visibleAppCount(UINT32_MAX) == 0, "a full mask must hide every compiled app");
static_assert(visibleAppCount(appBit(kAppEntries[0].id)) == kAppCount - 1, "the mask must hide a compiled app");
#ifndef SAMOS_PRODUCT
static_assert(visibleAppCount(effectiveHiddenMask(0, false)) == kAppCount - 1,
              "OPDS must be hidden when no server is configured");
#endif
static_assert(visibleAppCount(effectiveHiddenMask(0, true)) == kAppCount,
              "all apps must be available regardless of language");
static_assert(appIndexForVisibleIndex(appBit(kAppEntries[1].id), 1) == 2,
              "visible indices must skip a hidden middle app");

}  // namespace

#ifdef SAMOS_LEGACY_PRODUCT
namespace {
// The product grid draws its own 56 px line icons (same system as the tab bar)
// at native size; the stock 32 px pixel icons are only doubled, which looks coarse.
const uint8_t* samAppIcon(const UIIcon icon) {
  switch (icon) {
    case UIIcon::Transfer:
      return sam_app_transfer_56;
    case UIIcon::Opds:
      return sam_app_opds_56;
    case UIIcon::WeRead:
      return sam_app_weread_56;
    case UIIcon::ReadingStats:
      return sam_app_stats_56;
    case UIIcon::Gomoku:
      return sam_app_gomoku_56;
    case UIIcon::Calculator:
      return sam_app_calculator_56;
    case UIIcon::Standby:
      return sam_app_standby_56;
    default:
      return nullptr;
  }
}

// Every app sits on a rounded-square tile (the Settings cards' corner language) so the
// grid reads as apps rather than loose glyphs; the selected one is filled with the icon
// knocked out, like the selected tab.
constexpr int kAppTileSize = 112;
constexpr int kAppTileRadius = 28;
constexpr int kAppTileStroke = 3;
constexpr int kAppPillWidth = kAppTileSize;  // the tile's footprint in the cell layout
constexpr int kAppPillHeight = kAppTileSize;

void drawSamLegacyAppIcon(const GfxRenderer& renderer, const uint8_t* icon, const int x, const int y, const bool selected) {
  const int tileX = x + (kSamAppIconSize - kAppTileSize) / 2;
  const int tileY = y + (kSamAppIconSize - kAppTileSize) / 2;
  if (selected) {
    renderer.fillRoundedRect(tileX, tileY, kAppTileSize, kAppTileSize, kAppTileRadius, Color::Black);
  } else {
    renderer.drawRoundedRect(tileX, tileY, kAppTileSize, kAppTileSize, kAppTileStroke, kAppTileRadius, true);
  }
  if (SamAaIcons::draw(renderer, icon, kSamAppIconSize, kSamAppIconSize, x, y, !selected)) return;
  constexpr int rowBytes = (kSamAppIconSize + 7) / 8;
  for (int row = 0; row < kSamAppIconSize; ++row) {
    for (int column = 0; column < kSamAppIconSize; ++column) {
      if ((icon[row * rowBytes + column / 8] & (0x80U >> (column % 8))) == 0)
        renderer.drawPixel(x + column, y + row, !selected);
    }
  }
}
}  // namespace
#endif

int AppsMenuActivity::getAppCount() { return kAppCount; }

StrId AppsMenuActivity::getAppTitleId(const int appIndex) {
  return appIndex >= 0 && appIndex < kAppCount ? kAppEntries[appIndex].titleId : StrId::STR_NONE_OPT;
}

bool AppsMenuActivity::isAppVisible(const int appIndex) {
  if (appIndex < 0 || appIndex >= kAppCount) return false;
  return (SETTINGS.hiddenAppsMask & appBit(kAppEntries[appIndex].id)) == 0;
}

bool AppsMenuActivity::setAppVisible(const int appIndex, const bool visible) {
  if (appIndex < 0 || appIndex >= kAppCount) return false;

  const uint32_t bit = appBit(kAppEntries[appIndex].id);
  const uint32_t updatedMask = visible ? SETTINGS.hiddenAppsMask & ~bit : SETTINGS.hiddenAppsMask | bit;
  if (updatedMask == SETTINGS.hiddenAppsMask) return false;

  SETTINGS.hiddenAppsMask = updatedMask;
  return true;
}

int AppsMenuActivity::getVisibleAppCount() {
  // SamOS has no OPDS entry, so the OPDS bit in the effective mask is a no-op
  // there; one mask path serves every product.
  return visibleAppCount(effectiveHiddenMask(SETTINGS.hiddenAppsMask, OPDS_STORE.hasServers()));
}

void AppsMenuActivity::selectMainTabContentEdge(const MainTabContentEdge edge) {
  nav.selected = MainTabs::contentEdgeIndex(edge, getVisibleAppCount());
  nav.follow(getVisibleAppCount());
}

int AppsMenuActivity::getAppIndexForVisibleIndex(const int visibleIndex) {
  return appIndexForVisibleIndex(effectiveHiddenMask(SETTINGS.hiddenAppsMask, OPDS_STORE.hasServers()), visibleIndex);
}

void AppsMenuActivity::onEnter() {
  UiListActivity::onEnter();
  rebuildRowItems();
#ifdef SAMOS_PRODUCT
  nav.selected = std::clamp(static_cast<int>(nav.selected), 0, std::max(0, getVisibleAppCount() - 1));
  samFullRender = true;
  samRenderedSelected = -1;
  samNotice[0] = '\0';
  samNoticeShown = false;
#endif
}

void AppsMenuActivity::rebuildRowItems() {
  rowItems.clear();
  rowItems.reserve(static_cast<size_t>(getVisibleAppCount()));
  for (int visibleIndex = 0; visibleIndex < getVisibleAppCount(); ++visibleIndex) {
    const int appIndex = getAppIndexForVisibleIndex(visibleIndex);
    if (appIndex < 0) continue;
    fui::ListItem item;
    item.label = I18N.get(kAppEntries[appIndex].titleId);
    item.icon = listIconFor(kAppEntries[appIndex].icon, 32);
    item.actionValue = static_cast<int16_t>(visibleIndex);
    rowItems.push_back(item);
  }
}

bool AppsMenuActivity::usesIconLayout() const {
#ifdef SAMOS_PRODUCT
  return true;
#else
  return UITheme::getInstance().hasMainTabs() &&
         InxGridGeometry::layoutFrom(SETTINGS.inxAppsLayout) == InxItemLayout::Icons;
#endif
}

Rect AppsMenuActivity::appContentRect() const {
  const int spacing = UITheme::getInstance().getMetrics().verticalSpacing;
  Rect content = pageContentRect();
  content.y += spacing;
  content.height -= spacing * 2;
  return content;
}

int AppsMenuActivity::iconIndexFromPoint(const int x, const int y) const {
  const Rect content = appContentRect();
  return InxGridGeometry::indexFromPoint(x - content.x, y - content.y, content.width, content.height,
                                         InxGridGeometry::pageStart(nav.selected, getVisibleAppCount()),
                                         getVisibleAppCount());
}

void AppsMenuActivity::openSelected() {
  const int appIndex = getAppIndexForVisibleIndex(nav.selected);
  if (appIndex < 0) return;
#ifdef SAMOS_PRODUCT
  switch (kAppEntries[appIndex].id) {
    case AppId::Reading: {
      const auto& books = RECENT_BOOKS.getBooks();
      if (!books.empty() && !RecentBooksStore::isMissing(books[0]))
        activityManager.goToReader(books[0].path);
      else
        activityManager.goToLibrary();
      return;
    }
    case AppId::Xiaozhi:
      activityManager.replaceActivityWith<XiaozhiActivity>();
      return;
    case AppId::Music:
      activityManager.goToMusic(false);
      return;
    case AppId::Recorder:
      activityManager.goToRecorder(false);
      return;
    case AppId::Todo:
      activityManager.replaceActivityWith<TodoActivity>();
      return;
    default:
      break;
  }
#endif
  if (kAppEntries[appIndex].open) (activityManager.*kAppEntries[appIndex].open)();
}

void AppsMenuActivity::activateIndex(const int index) {
  app.clearTapFlash();
  nav.selected = index;
  openSelected();
}

bool AppsMenuActivity::handleCustomInput() {
#ifdef SAMOS_PRODUCT
  if (samNoticeShown && static_cast<long>(millis() - samNoticeUntil) >= 0) {
    samNoticeShown = false;
    requestUpdate();
  }
  const int visibleCount = getVisibleAppCount();
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    for (int i = 0; i < visibleCount; ++i) {
      const Rect cell = samCellRect(i);
      if (tapX >= cell.x && tapX < cell.x + cell.width && tapY >= cell.y && tapY < cell.y + cell.height) {
        nav.selected = i;
        openSelected();
        return true;
      }
    }
    return false;  // dock taps are handled by ActivityManager before loop()
  }
  if (visibleCount == 0) return false;  // empty state: Back/tab keys stay with the base handlers
  const int selected = std::clamp(static_cast<int>(nav.selected), 0, visibleCount - 1);
  const auto wrap = [visibleCount](const int index) {
    return ((index % visibleCount) + visibleCount) % visibleCount;
  };
  int next = -1;
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) next = wrap(selected - 1);
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) next = wrap(selected + 1);
  if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
      mappedInput.wasReleased(MappedInputManager::Button::NavPrevious))
    next = wrap(selected - 2);
  if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
      mappedInput.wasReleased(MappedInputManager::Button::NavNext))
    next = wrap(selected + 2);
  if (next >= 0) {
    moveSelectionTo(next);
    return true;
  }
  return false;
#endif
  if (!usesIconLayout()) return false;

  int x = 0;
  int y = 0;
  if (mappedInput.wasScreenTouchDown(x, y)) {
    const int touched = iconIndexFromPoint(x, y);
    if (touched >= 0 && touched != nav.selected) {
      nav.selected = touched;
      requestUpdate();
    }
    return true;
  }
  if (mappedInput.wasScreenTapped(x, y)) {
    const int touched = iconIndexFromPoint(x, y);
    if (touched >= 0) {
      nav.selected = touched;
      openSelected();
    }
    return true;
  }
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    nav.selected = ButtonNavigator::nextPageIndex(nav.selected, visibleCount, InxGridGeometry::itemsPerPage);
    requestUpdate();
    return true;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    nav.selected = ButtonNavigator::previousPageIndex(nav.selected, visibleCount, InxGridGeometry::itemsPerPage);
    requestUpdate();
    return true;
  }
  return false;
}

void AppsMenuActivity::drawIconGrid(const Rect& rect, const int visibleCount, const bool showSelection) const {
  const int start = InxGridGeometry::pageStart(nav.selected, visibleCount);
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);

  for (int slot = 0; slot < InxGridGeometry::itemsPerPage && start + slot < visibleCount; ++slot) {
    const int visibleIndex = start + slot;
    const int appIndex = getAppIndexForVisibleIndex(visibleIndex);
    if (appIndex < 0) continue;
    const auto bounds = InxGridGeometry::cellBounds(slot, rect.width, rect.height);
    const Rect cell{rect.x + bounds.x, rect.y + bounds.y, bounds.width, bounds.height};
    const bool isSelected = showSelection && visibleIndex == nav.selected;
    const std::string label =
        renderer.truncatedText(UI_10_FONT_ID, I18N.get(kAppEntries[appIndex].titleId), std::max(1, cell.width - 8));
    const int labelX = cell.x + (cell.width - renderer.getTextWidth(UI_10_FONT_ID, label.c_str())) / 2;
#ifdef SAMOS_LEGACY_PRODUCT
    if (const uint8_t* icon = samAppIcon(kAppEntries[appIndex].icon)) {
      // Lay out the capsule's height so a selected tile never crowds its label.
      constexpr int labelGap = 12;
      const int blockTop = cell.y + std::max(8, (cell.height - kAppPillHeight - labelGap - lineHeight) / 2);
      const int iconX = cell.x + (cell.width - kSamAppIconSize) / 2;
      const int iconY = blockTop + (kAppPillHeight - kSamAppIconSize) / 2;
      drawSamLegacyAppIcon(renderer, icon, iconX, iconY, isSelected);
      renderer.drawText(UI_10_FONT_ID, labelX, blockTop + kAppPillHeight + labelGap, label.c_str(), true);
      continue;
    }
#endif
    const int iconScale = cell.height >= InxAppIcons::size * 2 + lineHeight + 18 ? 2 : 1;
    const int iconSize = InxAppIcons::size * iconScale;
    if (isSelected) renderer.fillRect(cell.x, cell.y, cell.width, cell.height, true);

    const int iconX = cell.x + (cell.width - iconSize) / 2;
    const int iconY = cell.y + std::max(5, (cell.height - iconSize - lineHeight - 8) / 2);
    InxAppIcons::draw(renderer, kAppEntries[appIndex].icon, iconX, iconY, iconScale, isSelected);
    renderer.drawText(UI_10_FONT_ID, labelX, iconY + iconSize + 8, label.c_str(), !isSelected);
  }

  GUI.drawSideScrollBar(renderer, rect, visibleCount, start, InxGridGeometry::itemsPerPage);
}

void AppsMenuActivity::buildScreen(UiScreen& screen) {
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  const Rect content = appContentRect();
  const int visibleCount = getVisibleAppCount();
  const bool showSelection = showMainTabContentSelection();

  if (visibleCount == 0) {
    UITheme::drawCenteredWrappedText(renderer, content, UI_12_FONT_ID, tr(STR_NO_APPS_ENABLED), 2);
  } else if (usesIconLayout()) {
    drawIconGrid(content, visibleCount, showSelection);
  } else {
    screen.setContentMarginFromScreen(
        fui::Insets{static_cast<int16_t>(content.y), static_cast<int16_t>(sw - content.x - content.width),
                    static_cast<int16_t>(sh - content.y - content.height), static_cast<int16_t>(content.x)});
    fui::ListProps props;
    props.items = rowItems.data();
    props.count = static_cast<uint16_t>(rowItems.size());
    props.action = ACTION_ROW;
    props.inputMask = fui::InputTouch;
    syncListViewport(screen, props);
    screen.list(props);
  }
}

void AppsMenuActivity::drawChrome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  drawPageHeader(Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.headerHeight}, tr(STR_APPS_TITLE));
}

void AppsMenuActivity::drawFooter() {
  const int visibleCount = getVisibleAppCount();
  const auto labels = mainTabButtonLabels(tr(STR_BACK), tr(STR_SELECT), visibleCount > 1);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void AppsMenuActivity::onBackButton() { activityManager.goHome(); }

#ifdef SAMOS_PRODUCT
// ---- SamOS app grid (3 per row) ----------------------------------------------
// Same refresh policy as SamOS home: one FAST (differential) refresh per
// change; focus moves redraw only the old/new cells, the notice its own band.
namespace {
constexpr int kSamPad = 20;
constexpr int kSamGap = 8;
constexpr int kSamTitleH = 56;  // title band (v2.1: slimmer so cells are taller)
constexpr int kSamNoticeGap = 10;
constexpr int kSamNoticeH = 32;
// With apps hidden the remaining rows must not stretch into slabs: cap the
// card height (the full 6-row grid is ~95 px, 5 rows ~116 px, so neither
// changes; 4 or fewer rows stop growing at the cap, top-aligned).
constexpr int kSamMaxCellH = 120;

// SamOS app icons: no stock bitmap set covers all eleven apps (music / recorder /
// dictionary / pomodoro have none, and the rest mix 32/48/56 px styles), so every
// icon is drawn with the same primitives in one 64x64 box at a 4 px stroke —
// uniform size and weight, crisp 1-bit ink on e-ink, zero extra flash assets.
// Coordinates below are relative to the box's top-left corner.
constexpr int kSamIconSize = 64;
constexpr int kSamIconStroke = 4;

// Thick line with round-ish caps. GfxRenderer::drawLine's width only offsets +y
// (a vertical line stays 1 px wide), so stamp a square brush along the segment.
void samLine(const GfxRenderer& renderer, const int x1, const int y1, const int x2, const int y2,
             const int width = kSamIconStroke, const bool ink = true) {
  const int steps = std::max(std::abs(x2 - x1), std::abs(y2 - y1)) / 2 + 1;
  for (int i = 0; i <= steps; ++i) {
    const int x = x1 + (x2 - x1) * i / steps;
    const int y = y1 + (y2 - y1) * i / steps;
    renderer.fillRect(x - width / 2, y - width / 2, width, width, ink);
  }
}

void samDisc(const GfxRenderer& renderer, const int cx, const int cy, const int r, const bool ink = true) {
  for (int py = -r; py <= r; ++py)
    for (int px = -r; px <= r; ++px)
      if (px * px + py * py <= r * r) renderer.drawPixel(cx + px, cy + py, ink);
}

void samRing(const GfxRenderer& renderer, const int cx, const int cy, const int r, const bool ink = true) {
  const int inner = r - kSamIconStroke;
  for (int py = -r; py <= r; ++py)
    for (int px = -r; px <= r; ++px) {
      const int d2 = px * px + py * py;
      if (d2 <= r * r && d2 >= inner * inner) renderer.drawPixel(cx + px, cy + py, ink);
    }
}

void drawSamAppIcon(const GfxRenderer& renderer, const appVisibility::AppId id, const int ox, const int oy,
                    const bool ink = true) {
  using appVisibility::AppId;
  const auto line = [&](const int x1, const int y1, const int x2, const int y2, const int w = kSamIconStroke) {
    samLine(renderer, ox + x1, oy + y1, ox + x2, oy + y2, w, ink);
  };
  switch (id) {
    case AppId::Reading:  // open book
      line(32, 14, 12, 8);
      line(12, 8, 12, 50);
      line(12, 50, 32, 56);
      line(32, 14, 52, 8);
      line(52, 8, 52, 50);
      line(52, 50, 32, 56);
      line(32, 14, 32, 56);
      line(18, 20, 26, 22, 3);
      line(18, 30, 26, 32, 3);
      line(38, 22, 46, 20, 3);
      line(38, 32, 46, 30, 3);
      break;
    case AppId::Music:  // beamed eighth notes
      samDisc(renderer, ox + 18, oy + 50, 8, ink);
      samDisc(renderer, ox + 46, oy + 44, 8, ink);
      line(26, 50, 26, 14);
      line(54, 44, 54, 8);
      line(26, 12, 54, 6, 6);
      break;
    case AppId::Recorder:  // microphone
      renderer.drawRoundedRect(ox + 24, oy + 6, 16, 32, kSamIconStroke, 8, ink);
      samDisc(renderer, ox + 32, oy + 18, 3, ink);
      line(14, 28, 14, 40);
      line(14, 40, 22, 50);
      line(22, 50, 42, 50);
      line(42, 50, 50, 40);
      line(50, 40, 50, 28);
      line(32, 50, 32, 58);
      line(22, 58, 42, 58);
      break;
    case AppId::Dictionary:  // closed book with bookmark ribbon
      renderer.drawRect(ox + 12, oy + 8, 40, 48, kSamIconStroke, ink);
      line(20, 11, 20, 53);
      line(38, 8, 38, 24, 3);
      line(38, 24, 42, 19, 3);
      line(42, 19, 46, 24, 3);
      line(46, 24, 46, 8, 3);
      line(27, 34, 45, 34, 3);
      line(27, 43, 45, 43, 3);
      break;
    case AppId::Sudoku:  // 3x3 grid with given-number dots
      renderer.drawRect(ox + 10, oy + 10, 45, 45, kSamIconStroke, ink);
      line(25, 12, 25, 53, 3);
      line(40, 12, 40, 53, 3);
      line(12, 25, 53, 25, 3);
      line(12, 40, 53, 40, 3);
      samDisc(renderer, ox + 17, oy + 17, 3, ink);
      samDisc(renderer, ox + 47, oy + 32, 3, ink);
      samDisc(renderer, ox + 32, oy + 47, 3, ink);
      break;
    case AppId::Pomodoro:  // tomato with clock hands
      samRing(renderer, ox + 32, oy + 36, 22, ink);
      line(32, 36, 32, 22);
      line(32, 36, 42, 41);
      line(32, 14, 32, 6);
      line(32, 9, 20, 4, 3);
      line(32, 9, 44, 4, 3);
      break;
    case AppId::FileTransfer:  // up / down arrows
      line(22, 50, 22, 18);
      line(12, 28, 22, 14);
      line(32, 28, 22, 14);
      line(42, 14, 42, 46);
      line(32, 36, 42, 50);
      line(52, 36, 42, 50);
      break;
    case AppId::ReadingStats:  // bar chart
      line(12, 10, 12, 54);
      line(12, 54, 54, 54);
      renderer.fillRect(ox + 18, oy + 38, 8, 16, ink);
      renderer.fillRect(ox + 30, oy + 26, 8, 28, ink);
      renderer.fillRect(ox + 42, oy + 16, 8, 38, ink);
      break;
    case AppId::Wallpaper:  // picture frame, sun and mountains
      renderer.drawRect(ox + 8, oy + 12, 48, 40, kSamIconStroke, ink);
      samDisc(renderer, ox + 20, oy + 24, 5, ink);
      line(10, 48, 24, 32);
      line(24, 32, 34, 42);
      line(34, 42, 42, 34);
      line(42, 34, 54, 48);
      break;
    case AppId::Calculator:  // calculator body, display strip, keypad dots
      renderer.drawRoundedRect(ox + 14, oy + 6, 36, 52, kSamIconStroke, 6, ink);
      renderer.drawRect(ox + 20, oy + 12, 24, 10, 3, ink);
      for (const int ky : {30, 40, 50})
        for (const int kx : {22, 32, 42}) samDisc(renderer, ox + kx, oy + ky, 3, ink);
      break;
    case AppId::Xiaozhi:  // round robot face with antenna (line redraw, console-logo style)
      line(32, 14, 32, 8, 4);
      samDisc(renderer, ox + 32, oy + 6, 4, ink);
      renderer.drawRoundedRect(ox + 6, oy + 14, 52, 36, kSamIconStroke, 18, ink);
      samDisc(renderer, ox + 22, oy + 32, 3, ink);
      samDisc(renderer, ox + 42, oy + 32, 3, ink);
      line(26, 50, 32, 58, 4);
      line(38, 50, 32, 58, 4);
      break;
    case AppId::Todo:  // checklist with checkmark
      renderer.drawRoundedRect(ox + 14, oy + 8, 36, 48, kSamIconStroke, 6, ink);
      line(22, 20, 28, 26, 4);
      line(28, 26, 42, 14, 4);
      line(22, 38, 42, 38, 3);
      line(22, 48, 36, 48, 3);
      break;
    default:
      break;
  }
}
}  // namespace

// `index` is a visible index: hidden apps have no cell, the rest reflow in
// catalog order and fill the grid from the top-left.
Rect AppsMenuActivity::samCellRect(const int index) const {
  const MainTabLayout layout = mainTabLayout();
  const int top = layout.statusBar.height > 0 ? layout.statusBar.y : layout.content.y;
  const int gridY = top + kSamTitleH;
  constexpr int kSamCols = 2;  // two card columns: two apps per row, up to six rows
  const int rows = std::max(1, (getVisibleAppCount() + kSamCols - 1) / kSamCols);
  const int cellW = (layout.content.width - kSamPad * 2) / kSamCols;
  const int availH = layout.content.y + layout.content.height - gridY - kSamNoticeGap - kSamNoticeH;
  // Taller cells, evenly distributed (v2.1): every row gets the same
  // height, remainder pixels go one each to the first rows so the
  // grid fills the band exactly with no uneven leftover at the end.
  // Few visible rows stop at kSamMaxCellH instead of filling the band.
  const int totalCellH = std::min(rows * kSamMaxCellH, std::max(rows, availH - kSamGap * (rows - 1)));
  const int baseH = totalCellH / rows;
  const int extra = totalCellH % rows;
  const int row = index / kSamCols;
  const int cellH = baseH + (row < extra ? 1 : 0);
  const int y = gridY + row * (baseH + kSamGap) + std::min(row, extra);
  return Rect{layout.content.x + kSamPad + (index % kSamCols) * cellW, y, cellW, cellH};
}

Rect AppsMenuActivity::samNoticeRect() const {
  const MainTabLayout layout = mainTabLayout();
  const int visibleCount = getVisibleAppCount();
  if (visibleCount == 0) {
    // Keep the (cleared) notice band off the centered empty-state text.
    return Rect{layout.content.x + kSamPad, layout.content.y + layout.content.height - kSamNoticeH,
                layout.content.width - kSamPad * 2, kSamNoticeH};
  }
  const Rect last = samCellRect(visibleCount - 1);
  return Rect{layout.content.x + kSamPad, last.y + last.height + kSamNoticeGap, layout.content.width - kSamPad * 2,
              kSamNoticeH};
}

void AppsMenuActivity::drawSamCell(const int index, const bool focused) const {
  // Rounded-rectangle cards in two columns, same style as the settings
  // grid (SamPageUi::card: radius 12, white fill, black outline 2px,
  // 3px when focused; v2.5 replaced the slanted trapezoid cells).
  // samCellRect stays the touch/focus geometry; the card only insets the
  // inner edge so the two columns keep a 12px gutter while the outer
  // edges stay flush with the title. Icon left, label right in both
  // columns (the trapezoid layout mirrored the right column).
  const int appIndex = getAppIndexForVisibleIndex(index);
  if (appIndex < 0) return;
  const Rect cell = samCellRect(index);
  const int col = index % 2;
  constexpr int kCardGutter = 12;
  const Rect card{cell.x + (col ? kCardGutter / 2 : 0), cell.y, cell.width - kCardGutter / 2, cell.height};
  renderer.fillRect(cell.x, cell.y, cell.width, cell.height, false);  // clear focus-outline residue
  renderer.fillRoundedRect(card.x, card.y, card.width, card.height, 12, Color::White);
  renderer.drawRoundedRect(card.x, card.y, card.width, card.height, focused ? 3 : 2, 12, true);
  const int iconX = card.x + 12;
  const int iconY = card.y + std::max(2, (card.height - kSamIconSize) / 2);
  drawSamAppIcon(renderer, kAppEntries[appIndex].id, iconX, iconY, true);
  const int labelX = iconX + kSamIconSize + 10;
  const char* label = I18N.get(kAppEntries[appIndex].titleId);
  const std::string shown =
      renderer.truncatedText(UI_12_FONT_ID, label, card.x + card.width - labelX - 10, EpdFontFamily::BOLD);
  const int labelY = card.y + (card.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2;
  renderer.drawText(UI_12_FONT_ID, labelX, labelY, shown.c_str(), true, EpdFontFamily::BOLD);
}

void AppsMenuActivity::drawSamNotice() const {
  const Rect r = samNoticeRect();
  if (!samNoticeShown) {
    renderer.fillRect(r.x, r.y, r.width, r.height, false);
    return;
  }
  renderer.fillRoundedRect(r.x, r.y, r.width, r.height, 12, Color::Black);
  const std::string shown = renderer.truncatedText(UI_10_FONT_ID, samNotice, r.width - 16, EpdFontFamily::BOLD);
  const int tw = renderer.getTextWidth(UI_10_FONT_ID, shown.c_str(), EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, r.x + (r.width - tw) / 2,
                    r.y + (r.height - renderer.getLineHeight(UI_10_FONT_ID)) / 2, shown.c_str(), false,
                    EpdFontFamily::BOLD);
}

void AppsMenuActivity::samShowNotice(const char* text) {
  snprintf(samNotice, sizeof(samNotice), "%s", text);
  samNoticeUntil = millis() + 2500;
  samNoticeShown = true;
  requestUpdate();
}

void AppsMenuActivity::render(RenderLock&&) {
  const bool showFocus = showMainTabContentSelection();
  const int visibleCount = getVisibleAppCount();
  const int selected = visibleCount > 0 ? std::clamp(static_cast<int>(nav.selected), 0, visibleCount - 1) : -1;
  if (!samFullRender && samRenderedSelected >= 0 && selected >= 0) {
    if (samRenderedSelected != selected) drawSamCell(samRenderedSelected, false);
    if (samRenderedSelected != selected || samRenderedShowFocus != showFocus) drawSamCell(selected, showFocus);
    drawSamNotice();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    renderer.clearScreen();
    GUI.drawMainTabBar(renderer, mainTabLayout().tabBar, MainTab::Apps);
    const MainTabLayout layout = mainTabLayout();
    const int top = layout.statusBar.height > 0 ? layout.statusBar.y : layout.content.y;
    renderer.drawText(UI_12_FONT_ID, layout.content.x + kSamPad, top + 8, tr(STR_APPS_TITLE), true,
                      EpdFontFamily::BOLD);
    const auto& metrics = UITheme::getInstance().getMetrics();
    // Unified glyph/font (StatusBarSpec.h via metrics + UI_10); the
    // vertical position stays centred on the page title row this page
    // draws instead of a separate status strip.
    GUI.drawBatteryRight(renderer,
                         Rect{layout.content.x + layout.content.width - kSamPad - metrics.batteryWidth, top + 3,
                              metrics.batteryWidth, metrics.batteryHeight},
                         SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS,
                         UI_10_FONT_ID);
    if (visibleCount == 0) {
      const Rect empty{layout.content.x + kSamPad, top + kSamTitleH, layout.content.width - kSamPad * 2,
                       layout.content.y + layout.content.height - (top + kSamTitleH) - kSamNoticeH};
      UITheme::drawCenteredWrappedText(renderer, empty, UI_12_FONT_ID, tr(STR_NO_APPS_ENABLED), 2);
    } else {
      for (int i = 0; i < visibleCount; ++i) drawSamCell(i, showFocus && i == selected);
    }
    drawSamNotice();
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    samFullRender = false;
  }
  samRenderedSelected = selected;
  samRenderedShowFocus = showFocus;
}
#endif
