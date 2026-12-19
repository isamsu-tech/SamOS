#ifdef SAMOS_PRODUCT
#include "SamNumberPadActivity.h"

#include <HalDisplay.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <utility>

#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr int kMargin = 24;
constexpr int kKeyGap = 12;
constexpr int kKeyHeight = 76;
// Key index -> digit, -1 clear, -2 backspace. Layout:
//   1 2 3 / 4 5 6 / 7 8 9 / C 0 ⌫
constexpr int kKeyDigit[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, -1, 0, -2};
bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}
}  // namespace

SamNumberPadActivity::SamNumberPadActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string titleIn,
                                           const int initialValue, const int minIn, const int maxIn,
                                           std::string unitIn)
    : Activity("SamNumberPad", renderer, mappedInput),
      title(std::move(titleIn)),
      unitLabel(std::move(unitIn)),
      minValue(minIn),
      maxValue(maxIn),
      value(initialValue) {}

void SamNumberPadActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  requestUpdate();
}

int SamNumberPadActivity::shownValue() const { return value; }

void SamNumberPadActivity::pressKey(const int key) {
  const int digit = kKeyDigit[key];
  if (digit >= 0) {
    // First digit replaces the initial value instead of appending to it.
    const int next = edited ? value * 10 + digit : digit;
    if (next > maxValue * 10) return;  // hard cap; confirm() enforces the real range
    value = next;
    edited = true;
  } else if (digit == -1) {
    value = 0;
    edited = true;
  } else {
    value /= 10;
    edited = true;
  }
  requestUpdate();
}

void SamNumberPadActivity::confirm() {
  if (value < minValue || value > maxValue) {
    requestUpdate();  // range hint is already on screen; stay for correction
    return;
  }
  ActivityResult result;
  result.data = IntervalResult{value};
  setResult(std::move(result));
  finish();
}

void SamNumberPadActivity::loop() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  const int keyW = (sw - 2 * kMargin - 2 * kKeyGap) / 3;
  const int padTop = metrics.topPadding + metrics.headerHeight + 190;
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    for (int key = 0; key < 12; ++key) {
      const Rect rect{kMargin + (key % 3) * (keyW + kKeyGap), padTop + (key / 3) * (kKeyHeight + kKeyGap), keyW,
                      kKeyHeight};
      if (inRect(tapX, tapY, rect)) {
        selectedKey = key;
        pressKey(key);
        return;
      }
    }
    // Confirm button under the pad.
    const Rect confirmRect{kMargin, padTop + 4 * (kKeyHeight + kKeyGap) + 8, sw - 2 * kMargin, 56};
    if (inRect(tapX, tapY, confirmRect)) {
      confirm();
      return;
    }
  }
  buttonNavigator.onNext([this] {
    selectedKey = ButtonNavigator::nextIndex(selectedKey, 12);
    requestUpdate();
  });
  buttonNavigator.onPrevious([this] {
    selectedKey = ButtonNavigator::previousIndex(selectedKey, 12);
    requestUpdate();
  });
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    selectedKey = (selectedKey + 11) % 12;
    requestUpdate();
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    selectedKey = (selectedKey + 1) % 12;
    requestUpdate();
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    pressKey(selectedKey);
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
  }
}

void SamNumberPadActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, title.c_str());

  int y = metrics.topPadding + metrics.headerHeight + 36;
  char valueText[32];
  snprintf(valueText, sizeof(valueText), "%d %s", shownValue(), unitLabel.c_str());
  renderer.drawCenteredText(NOTOSANS_18_FONT_ID, y, valueText, true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(NOTOSANS_18_FONT_ID) + 12;
  char rangeText[64];
  snprintf(rangeText, sizeof(rangeText), tr(STR_SAM_NUMBER_RANGE), minValue, maxValue, unitLabel.c_str());
  const bool inRange = value >= minValue && value <= maxValue;
  renderer.drawCenteredText(SMALL_FONT_ID, y, rangeText, inRange);
  if (!inRange) {
    // Underline the hint so the out-of-range state reads in 1-bit.
    const int tw = renderer.getTextWidth(SMALL_FONT_ID, rangeText);
    renderer.fillRect((sw - tw) / 2, y + renderer.getLineHeight(SMALL_FONT_ID) + 2, tw, 2, true);
  }

  const int keyW = (sw - 2 * kMargin - 2 * kKeyGap) / 3;
  const int padTop = metrics.topPadding + metrics.headerHeight + 190;
  for (int key = 0; key < 12; ++key) {
    const Rect rect{kMargin + (key % 3) * (keyW + kKeyGap), padTop + (key / 3) * (kKeyHeight + kKeyGap), keyW,
                    kKeyHeight};
    const bool isSelected = key == selectedKey;
    if (isSelected) {
      renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 12, Color::Black);
    } else {
      renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 12, true);
    }
    char label[8];
    const int digit = kKeyDigit[key];
    if (digit >= 0) {
      snprintf(label, sizeof(label), "%d", digit);
    } else if (digit == -1) {
      snprintf(label, sizeof(label), "%s", tr(STR_SAM_NUMBER_CLEAR));
    } else {
      snprintf(label, sizeof(label), "%s", tr(STR_SAM_NUMBER_BACKSPACE));
    }
    const int font = digit >= 0 ? UI_12_FONT_ID : UI_10_FONT_ID;
    const int tw = renderer.getTextWidth(font, label, EpdFontFamily::BOLD);
    renderer.drawText(font, rect.x + (rect.width - tw) / 2,
                      rect.y + (rect.height - renderer.getLineHeight(font)) / 2, label, !isSelected,
                      EpdFontFamily::BOLD);
  }
  const Rect confirmRect{kMargin, padTop + 4 * (kKeyHeight + kKeyGap) + 8, sw - 2 * kMargin, 56};
  if (inRange) {
    renderer.fillRoundedRect(confirmRect.x, confirmRect.y, confirmRect.width, confirmRect.height,
                             confirmRect.height / 2, Color::Black);
  } else {
    renderer.drawRoundedRect(confirmRect.x, confirmRect.y, confirmRect.width, confirmRect.height, 2,
                             confirmRect.height / 2, true);
  }
  const char* confirmLabel = tr(STR_CONFIRM);
  const int cw = renderer.getTextWidth(UI_12_FONT_ID, confirmLabel, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, confirmRect.x + (confirmRect.width - cw) / 2,
                    confirmRect.y + (confirmRect.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, confirmLabel,
                    !inRange, EpdFontFamily::BOLD);
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
