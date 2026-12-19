#ifdef SAMOS_PRODUCT
#include "SamTouchZoneActivity.h"

#include <HalDisplay.h>
#include <I18n.h>

#include "CrossPointSettings.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr int kMargin = 24;
constexpr int kGap = 8;
constexpr int kPresetRowHeight = 56;

// One geometry source for drawing and hit-testing.
struct Layout {
  Rect presetRow;
  Rect cells[9];
  int hintY;
};

Layout computeLayout(const GfxRenderer& renderer) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  Layout layout{};
  const int presetY = metrics.topPadding + metrics.headerHeight + 16;
  layout.presetRow = Rect{kMargin, presetY, sw - 2 * kMargin, kPresetRowHeight};
  const int cellSize = (sw - 2 * kMargin - 2 * kGap) / 3;
  const int gridTop = presetY + kPresetRowHeight + 16;
  for (int i = 0; i < 9; ++i) {
    layout.cells[i] = Rect{kMargin + (i % 3) * (cellSize + kGap), gridTop + (i / 3) * (cellSize + kGap), cellSize,
                           cellSize};
  }
  layout.hintY = gridTop + 3 * cellSize + 2 * kGap + 20;
  return layout;
}

bool inRect(const int x, const int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

const char* actionLabel(const uint8_t action) {
  switch (action) {
    case CrossPointSettings::SAM_ZONE_PREV_PAGE:
      return tr(STR_SAM_ZONE_PREV);
    case CrossPointSettings::SAM_ZONE_NEXT_PAGE:
      return tr(STR_SAM_ZONE_NEXT);
    case CrossPointSettings::SAM_ZONE_READER_MENU:
      return tr(STR_READER_MENU);
    case CrossPointSettings::SAM_ZONE_BOOKMARK:
      return tr(STR_BOOKMARK_OPTION);
    case CrossPointSettings::SAM_ZONE_DICTIONARY:
      return tr(STR_DICTIONARY);
    case CrossPointSettings::SAM_ZONE_NONE:
    default:
      return tr(STR_NONE_OPT);
  }
}

const char* presetLabel(const uint8_t preset) {
  switch (preset) {
    case CrossPointSettings::SAM_ZONE_PRESET_SYMMETRIC:
      return tr(STR_SAM_ZONE_PRESET_SYMMETRIC);
    case CrossPointSettings::SAM_ZONE_PRESET_BOTTOM:
      return tr(STR_SAM_ZONE_PRESET_BOTTOM);
    case CrossPointSettings::SAM_ZONE_PRESET_MIRROR:
      return tr(STR_SAM_ZONE_PRESET_MIRROR);
    case CrossPointSettings::SAM_ZONE_PRESET_NEXT_EVERYWHERE:
      return tr(STR_SAM_ZONE_PRESET_NEXT);
    case CrossPointSettings::SAM_ZONE_PRESET_CUSTOM:
      return tr(STR_SAM_ZONE_PRESET_CUSTOM);
    case CrossPointSettings::SAM_ZONE_PRESET_CLASSIC:
    default:
      return tr(STR_SAM_ZONE_PRESET_CLASSIC);
  }
}

void drawCenteredInRect(const GfxRenderer& renderer, const Rect& rect, const char* text, const bool black) {
  const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, text, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, rect.x + (rect.width - textWidth) / 2,
                    rect.y + (rect.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, text, black,
                    EpdFontFamily::BOLD);
}
}  // namespace

SamTouchZoneActivity::SamTouchZoneActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("SamTouchZones", renderer, mappedInput) {}

void SamTouchZoneActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  selected = 0;
  requestUpdate();
}

void SamTouchZoneActivity::cyclePreset(const int delta) {
  // Cycle over the named presets only; leaving Custom overwrites the cells,
  // which the hint line warns about.
  constexpr int kPresetCount = CrossPointSettings::SAM_ZONE_PRESET_CUSTOM;
  int next = SETTINGS.samTouchZonePreset;
  if (next >= kPresetCount) {
    next = delta >= 0 ? 0 : kPresetCount - 1;
  } else {
    next = (next + delta + kPresetCount) % kPresetCount;
  }
  SETTINGS.applySamTouchZonePreset(static_cast<uint8_t>(next));
  SETTINGS.saveToFile();
  requestUpdate();
}

void SamTouchZoneActivity::cycleCell(const int cell, const int delta) {
  if (cell < 0 || cell >= 9) return;
  constexpr int kActionCount = CrossPointSettings::SAM_ZONE_ACTION_COUNT;
  SETTINGS.samTouchZones[cell] =
      static_cast<uint8_t>((SETTINGS.samTouchZones[cell] + delta + kActionCount) % kActionCount);
  SETTINGS.samTouchZonePreset = CrossPointSettings::SAM_ZONE_PRESET_CUSTOM;
  SETTINGS.saveToFile();
  requestUpdate();
}

void SamTouchZoneActivity::loop() {
  const Layout layout = computeLayout(renderer);
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (inRect(tapX, tapY, layout.presetRow)) {
      selected = 0;
      cyclePreset(tapX < renderer.getScreenWidth() / 2 ? -1 : +1);
      return;
    }
    for (int i = 0; i < 9; ++i) {
      if (!inRect(tapX, tapY, layout.cells[i])) continue;
      selected = i + 1;
      cycleCell(i, +1);
      return;
    }
  }
  buttonNavigator.onNext([this] {
    selected = ButtonNavigator::nextIndex(selected, kSelectionCount);
    requestUpdate();
  });
  buttonNavigator.onPrevious([this] {
    selected = ButtonNavigator::previousIndex(selected, kSelectionCount);
    requestUpdate();
  });
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    if (selected == 0) {
      cyclePreset(-1);
    } else {
      cycleCell(selected - 1, -1);
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Right) ||
             mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (selected == 0) {
      cyclePreset(+1);
    } else {
      cycleCell(selected - 1, +1);
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
  }
}

void SamTouchZoneActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_TOUCH_ZONES));

  const Layout layout = computeLayout(renderer);

  // Preset row: label left, current preset right (tap either half to cycle).
  if (selected == 0) {
    renderer.fillRoundedRect(layout.presetRow.x, layout.presetRow.y, layout.presetRow.width,
                             layout.presetRow.height, 12, Color::Black);
  } else {
    renderer.drawRoundedRect(layout.presetRow.x, layout.presetRow.y, layout.presetRow.width,
                             layout.presetRow.height, 2, 12, true);
  }
  const bool presetBlack = selected != 0;
  const int rowTextY = layout.presetRow.y + (layout.presetRow.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2;
  renderer.drawText(UI_12_FONT_ID, layout.presetRow.x + 20, rowTextY, tr(STR_SAM_ZONE_PRESET), presetBlack);
  const char* preset = presetLabel(SETTINGS.samTouchZonePreset);
  const int presetWidth = renderer.getTextWidth(UI_12_FONT_ID, preset, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, layout.presetRow.x + layout.presetRow.width - 20 - presetWidth, rowTextY, preset,
                    presetBlack, EpdFontFamily::BOLD);

  // The 3x3 grid itself, each cell labelled with its action.
  for (int i = 0; i < 9; ++i) {
    const Rect& cell = layout.cells[i];
    const bool isSelected = selected == i + 1;
    if (isSelected) {
      renderer.fillRoundedRect(cell.x, cell.y, cell.width, cell.height, 12, Color::Black);
    } else {
      renderer.drawRoundedRect(cell.x, cell.y, cell.width, cell.height, 2, 12, true);
    }
    drawCenteredInRect(renderer, cell, actionLabel(SETTINGS.samTouchZones[i]), !isSelected);
  }

  renderer.drawCenteredText(SMALL_FONT_ID, layout.hintY, tr(STR_SAM_ZONE_HINT), true);
  // No second hint: a menu cell now always opens the reader menu, so the old
  // "needs Show Reader Menu set to Tap" line (STR_SAM_ZONE_MENU_HINT) would
  // be wrong. The string stays until the next i18n cleanup.
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
#endif  // SAMOS_PRODUCT
