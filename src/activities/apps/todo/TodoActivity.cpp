#ifdef SAMOS_PRODUCT
#include "TodoActivity.h"

#include <HalDisplay.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>

#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "sam/SamData.h"  // sam::nowUnix

namespace {
// Same layout constants as DictionaryActivity (480x800 portrait,
// full content band between header and button hints).
constexpr int kMargin = 24;
constexpr int kGap = 16;
constexpr int kHeaderGap = 20;
constexpr int kButtonHeight = 64;
constexpr int kButtonGap = 12;
constexpr int kCheckboxSize = 36;
constexpr unsigned long kLongPressMs = 600;

bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

// Vertical pitch for one line of `fontId`, including leading (CJK ink
// is taller than the Latin advance getLineHeight reports).
int titlePitch(const GfxRenderer& renderer) { return renderer.getLineHeight(UI_12_FONT_ID) + 14; }
int bodyPitch(const GfxRenderer& renderer) { return renderer.getLineHeight(UI_10_FONT_ID) + 12; }
}  // namespace

TodoActivity::TodoActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("Todo", renderer, mappedInput) {}

void TodoActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  // Reload on every entry so items added by voice (Xiaozhi MCP tools
  // write the same file) show up without restarting the app.
  if (!todo.load()) {
    LOG_ERR("TODO", "todo.tsv exists but could not be read");
  }
  selected = 0;
  clampSelected();
  requestUpdate();
}

void TodoActivity::onExit() {
  if (todo.dirty()) todo.save();
  Activity::onExit();
}

void TodoActivity::clampSelected() {
  const int count = static_cast<int>(todo.items().size());
  selected = count == 0 ? 0 : std::max(0, std::min(selected, count - 1));
}

void TodoActivity::showNotice(std::string text) {
  notice = std::move(text);
  noticeUntil = millis() + 2500;
  requestUpdate();
}

void TodoActivity::saveNow() {
  if (todo.save()) {
    todo.clearDirty();
  } else {
    showNotice(tr(STR_SAM_TODO_SAVE_FAILED));
  }
}

void TodoActivity::openAdd() {
  if (todo.items().size() >= sam::SamTodo::kMaxItems) {
    showNotice(tr(STR_SAM_TODO_FULL));
    return;
  }
  // KeyboardEntryActivity carries the Zhuyin IME on SamOS.
  startActivityForResultWith<KeyboardEntryActivity>(
      [this](const ActivityResult& activityResult) {
        if (activityResult.isCancelled) return;
        const std::string text = std::get<KeyboardResult>(activityResult.data).text;
        if (todo.add(text, sam::nowUnix())) {
          selected = static_cast<int>(todo.items().size()) - 1;
          saveNow();
          if (notice.empty()) showNotice(tr(STR_SAM_TODO_ADDED));
        }
        requestUpdate();
      },
      tr(STR_SAM_TODO_ADD), std::string(), sam::SamTodo::kMaxTextBytes, InputType::Text);
}

void TodoActivity::toggleSelected() {
  if (todo.toggleAt(static_cast<size_t>(selected), sam::nowUnix())) {
    saveNow();
    requestUpdate();
  }
}

void TodoActivity::confirmDeleteSelected() {
  const int count = static_cast<int>(todo.items().size());
  if (count == 0 || selected < 0 || selected >= count) return;
  const int index = selected;
  startActivityForResultWith<ConfirmationActivity>(
      [this, index](const ActivityResult& result) {
        if (result.isCancelled) {
          requestUpdate();
          return;
        }
        if (todo.removeAt(static_cast<size_t>(index))) {
          clampSelected();
          saveNow();
          if (notice.empty()) showNotice(tr(STR_SAM_DELETED));
        }
        requestUpdate();
      },
      tr(STR_SAM_TODO_DELETE_CONFIRM), todo.items()[static_cast<size_t>(index)].text);
}

void TodoActivity::confirmClearDone() {
  if (todo.doneCount() == 0) return;
  startActivityForResultWith<ConfirmationActivity>(
      [this](const ActivityResult& result) {
        if (result.isCancelled) {
          requestUpdate();
          return;
        }
        if (todo.clearDone() > 0) {
          clampSelected();
          saveNow();
          if (notice.empty()) showNotice(tr(STR_SAM_DELETED));
        }
        requestUpdate();
      },
      tr(STR_SAM_TODO_CLEAR_DONE_CONFIRM), tr(STR_SAM_TODO_CLEAR_DONE));
}

// ---- Shared layout geometry -------------------------------------------

int TodoActivity::contentTop() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  return metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + kHeaderGap;
}

int TodoActivity::contentBottom() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  return renderer.getScreenHeight() - metrics.buttonHintsHeight - 12;
}

Rect TodoActivity::summaryRect() const {
  return Rect{kMargin, contentTop(), renderer.getScreenWidth() - 2 * kMargin, bodyPitch(renderer)};
}

Rect TodoActivity::listPanel() const {
  const int top = summaryRect().y + summaryRect().height + 12;
  const int bottom = addButton().y - kGap;
  return Rect{kMargin, top, renderer.getScreenWidth() - 2 * kMargin, bottom - top};
}

int TodoActivity::visibleRows() const {
  const int minRowHeight = titlePitch(renderer) + 30;
  return std::max(1, listPanel().height / minRowHeight);
}

int TodoActivity::pageStart() const {
  const int visible = visibleRows();
  return std::max(0, selected) / visible * visible;
}

Rect TodoActivity::rowRect(int visibleIndex) const {
  const Rect panel = listPanel();
  const int step = panel.height / visibleRows();
  return Rect{panel.x, panel.y + visibleIndex * step, panel.width, step};
}

Rect TodoActivity::addButton() const {
  const int fullWidth = renderer.getScreenWidth() - 2 * kMargin;
  const int width = (fullWidth - 2 * kButtonGap) / 3;
  return Rect{kMargin, contentBottom() - kButtonHeight, width, kButtonHeight};
}

Rect TodoActivity::deleteButton() const {
  const Rect add = addButton();
  return Rect{add.x + add.width + kButtonGap, add.y, add.width, kButtonHeight};
}

Rect TodoActivity::clearDoneButton() const {
  const Rect add = addButton();
  const int x = add.x + 2 * (add.width + kButtonGap);
  return Rect{x, add.y, renderer.getScreenWidth() - kMargin - x, kButtonHeight};
}

void TodoActivity::drawButtonLabel(const Rect& button, const char* text, bool black) const {
  const std::string shown = renderer.truncatedText(UI_12_FONT_ID, text, button.width - 16);
  const int x = button.x + (button.width - renderer.getTextWidth(UI_12_FONT_ID, shown.c_str())) / 2;
  const int y = button.y + (button.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2;
  renderer.drawText(UI_12_FONT_ID, x, y, shown.c_str(), black);
}

// ---- Input --------------------------------------------------------------

void TodoActivity::loop() {
  if (!notice.empty() && static_cast<long>(millis() - noticeUntil) >= 0) {
    notice.clear();
    requestUpdate();
  }
  const int count = static_cast<int>(todo.items().size());

  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (inRect(tapX, tapY, addButton())) {
      openAdd();
      return;
    }
    if (count > 0 && inRect(tapX, tapY, deleteButton())) {
      confirmDeleteSelected();
      return;
    }
    if (todo.doneCount() > 0 && inRect(tapX, tapY, clearDoneButton())) {
      confirmClearDone();
      return;
    }
    if (count > 0) {
      const int start = pageStart();
      const int visible = visibleRows();
      for (int row = 0; row < visible && start + row < count; ++row) {
        if (inRect(tapX, tapY, rowRect(row))) {
          selected = start + row;
          toggleSelected();
          return;
        }
      }
    }
    return;
  }

  if (count > 0) {
    const auto swipe = mappedInput.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
      const int pageItems = visibleRows();
      const int next = swipe == MappedInputManager::SwipeDir::Up
                           ? ButtonNavigator::nextPageIndex(selected, count, pageItems)
                           : ButtonNavigator::previousPageIndex(selected, count, pageItems);
      if (next != selected) {
        selected = next;
        requestUpdate();
      }
      return;
    }
    buttonNavigator.onNext([this, count] {
      selected = ButtonNavigator::nextIndex(selected, count);
      requestUpdate();
    });
    buttonNavigator.onPrevious([this, count] {
      selected = ButtonNavigator::previousIndex(selected, count);
      requestUpdate();
    });
  }

  // Long-press Confirm adds an item (its release is suppressed by
  // wasLongPressed, so it cannot also toggle); short Confirm toggles
  // the selected item, or opens the keyboard when the list is empty.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, kLongPressMs)) {
    openAdd();
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (count == 0) {
      openAdd();
    } else {
      toggleSelected();
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    activityManager.goToApps();
  }
}

// ---- Rendering ------------------------------------------------------------

void TodoActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_TODO));

  const int count = static_cast<int>(todo.items().size());
  // Summary line: progress left, usage hint right.
  char summary[64];
  snprintf(summary, sizeof(summary), tr(STR_SAM_TODO_COUNT),
           static_cast<unsigned>(todo.doneCount()), static_cast<unsigned>(count));
  const Rect summaryBox = summaryRect();
  renderer.drawText(UI_10_FONT_ID, summaryBox.x, summaryBox.y, summary, true);
  const int hintWidth = renderer.getTextWidth(UI_10_FONT_ID, tr(STR_SAM_TODO_HINT));
  if (renderer.getTextWidth(UI_10_FONT_ID, summary) + 16 + hintWidth <= summaryBox.width) {
    renderer.drawText(UI_10_FONT_ID, summaryBox.x + summaryBox.width - hintWidth, summaryBox.y,
                      tr(STR_SAM_TODO_HINT), true);
  }

  const Rect panel = listPanel();
  if (count == 0) {
    const int blockHeight = titlePitch(renderer) + 16 + bodyPitch(renderer);
    int y = panel.y + (panel.height - blockHeight) / 2;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_SAM_TODO_EMPTY), true, EpdFontFamily::BOLD);
    y += titlePitch(renderer) + 16;
    const std::string hint =
        renderer.truncatedText(UI_10_FONT_ID, tr(STR_SAM_TODO_EMPTY_HINT), sw - 2 * kMargin);
    renderer.drawCenteredText(UI_10_FONT_ID, y, hint.c_str(), true);
  } else {
    const int visible = visibleRows();
    const int start = pageStart();
    renderer.drawRoundedRect(panel.x, panel.y, panel.width, panel.height, 1, 12, true);
    for (int row = 0; row + 1 < visible && start + row + 1 < count; ++row) {
      const Rect rect = rowRect(row);
      renderer.drawLine(panel.x + 24, rect.y + rect.height, panel.x + panel.width - 24,
                        rect.y + rect.height, true);
    }
    for (int row = 0; row < visible && start + row < count; ++row) {
      const int index = start + row;
      const auto& item = todo.items()[static_cast<size_t>(index)];
      const Rect rect = rowRect(row);
      const bool isSelected = index == selected;
      if (isSelected) {
        renderer.fillRoundedRect(rect.x + 8, rect.y + 6, rect.width - 16, rect.height - 12, 10,
                                 Color::Black);
      }
      const bool ink = !isSelected;  // black on white, white on selection
      const int checkX = rect.x + 24;
      const int checkY = rect.y + (rect.height - kCheckboxSize) / 2;
      renderer.drawRoundedRect(checkX, checkY, kCheckboxSize, kCheckboxSize, 2, 6, ink);
      if (item.done) {
        // Check mark: short down-stroke, long up-stroke.
        renderer.drawLine(checkX + 8, checkY + 19, checkX + 15, checkY + 26, 4, ink);
        renderer.drawLine(checkX + 15, checkY + 26, checkX + 28, checkY + 10, 4, ink);
      }
      const int textX = checkX + kCheckboxSize + 18;
      const int textWidth = rect.x + rect.width - 24 - textX;
      const std::string shown = renderer.truncatedText(UI_12_FONT_ID, item.text.c_str(), textWidth);
      const int textY = rect.y + (rect.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2;
      renderer.drawText(UI_12_FONT_ID, textX, textY, shown.c_str(), ink);
      if (item.done) {
        const int strikeY = textY + renderer.getLineHeight(UI_12_FONT_ID) / 2;
        renderer.drawLine(textX, strikeY, textX + renderer.getTextWidth(UI_12_FONT_ID, shown.c_str()),
                          strikeY, 2, ink);
      }
    }
  }

  // Bottom actions: add (filled), delete selected, clear completed.
  const Rect add = addButton();
  renderer.fillRoundedRect(add.x, add.y, add.width, add.height, 12, Color::Black);
  drawButtonLabel(add, tr(STR_SAM_TODO_ADD), false);
  const Rect del = deleteButton();
  renderer.drawRoundedRect(del.x, del.y, del.width, del.height, count > 0 ? 2 : 1, 12, true);
  drawButtonLabel(del, tr(STR_SAM_DELETE), true);
  const Rect clear = clearDoneButton();
  renderer.drawRoundedRect(clear.x, clear.y, clear.width, clear.height,
                           todo.doneCount() > 0 ? 2 : 1, 12, true);
  drawButtonLabel(clear, tr(STR_SAM_TODO_CLEAR_DONE), true);

  if (!notice.empty()) {
    // Toast just above the button row, clear of the hints.
    const int height = 52;
    const int y = add.y - 8 - height;
    renderer.fillRect(0, y, sw, height, true);
    const std::string shown = renderer.truncatedText(UI_12_FONT_ID, notice.c_str(), sw - 2 * kMargin);
    renderer.drawCenteredText(UI_12_FONT_ID, y + (height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2,
                              shown.c_str(), false);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
#endif  // SAMOS_PRODUCT
