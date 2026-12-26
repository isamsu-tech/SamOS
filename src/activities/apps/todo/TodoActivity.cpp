#ifdef SAMOS_PRODUCT
#include "TodoActivity.h"

#include <HalDisplay.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>
#include <vector>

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
constexpr int kTabHeight = 56;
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

// Greedy codepoint wrap for the detail page (same approach as
// DictionaryActivity): item text is mostly unspaced Chinese, so the
// word-based GfxRenderer::wrappedText would truncate it instead of
// showing the full content. Every character lands on some line.
std::vector<std::string> wrapDetailText(const GfxRenderer& renderer, const std::string& text, int maxWidth) {
  std::vector<std::string> lines;
  std::string line;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t next = pos + 1;
    while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80) ++next;
    const std::string ch = text.substr(pos, next - pos);
    if (ch == "\n") {
      lines.push_back(line);
      line.clear();
    } else if (ch == "\r") {
      // Tolerate CRLF in hand-edited items.
    } else if (!line.empty() && renderer.getTextWidth(UI_12_FONT_ID, (line + ch).c_str()) > maxWidth) {
      lines.push_back(line);
      line = ch;
    } else {
      line += ch;
    }
    pos = next;
    if (lines.size() > 200) break;
  }
  if (!line.empty() || lines.empty()) lines.push_back(line);
  return lines;
}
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
  showDone = false;
  selected = 0;
  detailOpen = false;
  detailIndex = -1;
  detailDraft.clear();
  detailScroll = 0;
  clampSelected();
  requestUpdate();
}

void TodoActivity::onExit() {
  if (todo.dirty()) todo.save();
  Activity::onExit();
}

// ---- Filtered tab view ----------------------------------------------------

int TodoActivity::visibleCount() const {
  const int total = static_cast<int>(todo.items().size());
  const int done = static_cast<int>(todo.doneCount());
  return showDone ? done : total - done;
}

int TodoActivity::itemIndexAt(int pos) const {
  if (pos < 0) return -1;
  int seen = 0;
  for (int i = 0; i < static_cast<int>(todo.items().size()); ++i) {
    if (todo.items()[static_cast<size_t>(i)].done == showDone) {
      if (seen == pos) return i;
      ++seen;
    }
  }
  return -1;
}

int TodoActivity::positionOf(int itemIndex) const {
  int pos = 0;
  for (int i = 0; i < itemIndex && i < static_cast<int>(todo.items().size()); ++i) {
    if (todo.items()[static_cast<size_t>(i)].done == showDone) ++pos;
  }
  return pos;
}

void TodoActivity::clampSelected() {
  const int count = visibleCount();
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
          // New items are pending: land on the 未完成 tab showing it.
          showDone = false;
          selected = positionOf(static_cast<int>(todo.items().size()) - 1);
          saveNow();
          if (notice.empty()) showNotice(tr(STR_SAM_TODO_ADDED));
        }
        requestUpdate();
      },
      tr(STR_SAM_TODO_ADD), std::string(), sam::SamTodo::kMaxTextBytes, InputType::Text);
}

void TodoActivity::toggleSelected() {
  const int index = itemIndexAt(selected);
  if (index < 0) return;
  if (todo.toggleAt(static_cast<size_t>(index), sam::nowUnix())) {
    // The item just moved to the other tab; keep the cursor on the
    // next item in this tab (clamped to the new end).
    clampSelected();
    saveNow();
    requestUpdate();
  }
}

void TodoActivity::openDetail(int itemIndex) {
  if (itemIndex < 0 || itemIndex >= static_cast<int>(todo.items().size())) return;
  detailOpen = true;
  detailIndex = itemIndex;
  detailDraft = todo.items()[static_cast<size_t>(itemIndex)].text;
  detailScroll = 0;
  requestUpdate();
}

void TodoActivity::closeDetail() {
  detailOpen = false;
  detailIndex = -1;
  detailDraft.clear();
  detailScroll = 0;
}

void TodoActivity::openEditKeyboard() {
  if (!detailOpen) return;
  // KeyboardEntryActivity carries the Zhuyin IME on SamOS. Its result
  // only updates the draft; nothing is stored until 儲存 on the
  // detail page, and cancelling the keyboard keeps the old draft.
  startActivityForResultWith<KeyboardEntryActivity>(
      [this](const ActivityResult& activityResult) {
        if (!activityResult.isCancelled) {
          detailDraft = std::get<KeyboardResult>(activityResult.data).text;
          detailScroll = 0;
        }
        requestUpdate();
      },
      tr(STR_SAM_TODO_EDIT), detailDraft, sam::SamTodo::kMaxTextBytes, InputType::Text);
}

void TodoActivity::saveDetail() {
  if (!detailOpen || detailIndex < 0 || detailIndex >= static_cast<int>(todo.items().size())) {
    closeDetail();
    requestUpdate();
    return;
  }
  if (!todo.setTextAt(static_cast<size_t>(detailIndex), detailDraft)) {
    // Empty (or whitespace-only) draft: keep editing instead of
    // silently deleting the item.
    showNotice(tr(STR_SAM_TODO_EMPTY_TEXT));
    return;
  }
  const int index = detailIndex;
  closeDetail();
  // The done state did not change, so the item is still on this tab.
  selected = positionOf(index);
  clampSelected();
  notice.clear();
  saveNow();
  if (notice.empty()) showNotice(tr(STR_SAM_TODO_SAVED));
  requestUpdate();
}

void TodoActivity::confirmDeleteAt(int itemIndex, bool fromDetail) {
  if (itemIndex < 0 || itemIndex >= static_cast<int>(todo.items().size())) return;
  startActivityForResultWith<ConfirmationActivity>(
      [this, itemIndex, fromDetail](const ActivityResult& result) {
        if (result.isCancelled) {
          // Stay where we were: list, or detail page with its draft.
          requestUpdate();
          return;
        }
        if (todo.removeAt(static_cast<size_t>(itemIndex))) {
          if (fromDetail) closeDetail();
          clampSelected();
          notice.clear();
          saveNow();
          if (notice.empty()) showNotice(tr(STR_SAM_DELETED));
        }
        requestUpdate();
      },
      tr(STR_SAM_TODO_DELETE_CONFIRM), todo.items()[static_cast<size_t>(itemIndex)].text,
      ConfirmationActivity::BodyPlacement::Page,
      /*confirmOnly=*/true);  // one confirmation, no 取消 option (v3.12 convention)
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

Rect TodoActivity::tabRect(bool doneTab) const {
  const int fullWidth = renderer.getScreenWidth() - 2 * kMargin;
  const int width = (fullWidth - kButtonGap) / 2;
  const int x = doneTab ? kMargin + width + kButtonGap : kMargin;
  const int w = doneTab ? renderer.getScreenWidth() - kMargin - x : width;
  return Rect{x, contentTop(), w, kTabHeight};
}

Rect TodoActivity::hintRect() const {
  return Rect{kMargin, contentTop() + kTabHeight + 10, renderer.getScreenWidth() - 2 * kMargin,
              bodyPitch(renderer)};
}

Rect TodoActivity::listPanel() const {
  const int top = hintRect().y + hintRect().height + 12;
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

Rect TodoActivity::checkboxHitRect(const Rect& row) const {
  // The drawn square sits at row.x + 24 with size kCheckboxSize; the
  // hit region pads it by 12 px on each side (60 px wide) and leaves
  // a 6 px dead gap before the text region, so a tap meant for the
  // text cannot toggle the item and vice versa.
  return Rect{row.x + 12, row.y + 3, 60, row.height - 6};
}

Rect TodoActivity::textHitRect(const Rect& row) const {
  const int x = row.x + 24 + kCheckboxSize + 18;  // where the text is drawn
  return Rect{x, row.y + 3, row.x + row.width - 12 - x, row.height - 6};
}

Rect TodoActivity::detailStatusChip() const {
  return Rect{kMargin, contentTop(), 132, 44};
}

Rect TodoActivity::detailPanel() const {
  const Rect chip = detailStatusChip();
  const int top = chip.y + chip.height + 12;
  const int bottom = detailHintRect().y - 12;
  return Rect{kMargin, top, renderer.getScreenWidth() - 2 * kMargin, bottom - top};
}

Rect TodoActivity::detailHintRect() const {
  return Rect{kMargin, addButton().y - kGap - bodyPitch(renderer),
              renderer.getScreenWidth() - 2 * kMargin, bodyPitch(renderer)};
}

Rect TodoActivity::detailButton(int index) const {
  const int fullWidth = renderer.getScreenWidth() - 2 * kMargin;
  const int width = (fullWidth - 2 * kButtonGap) / 3;
  const int x = kMargin + index * (width + kButtonGap);
  const int w = index == 2 ? renderer.getScreenWidth() - kMargin - x : width;
  return Rect{x, addButton().y, w, kButtonHeight};
}

int TodoActivity::detailVisibleLines() const {
  return std::max(1, (detailPanel().height - 48) / titlePitch(renderer));
}

Rect TodoActivity::addButton() const {
  const int fullWidth = renderer.getScreenWidth() - 2 * kMargin;
  const int width = (fullWidth - kButtonGap) / 2;
  return Rect{kMargin, contentBottom() - kButtonHeight, width, kButtonHeight};
}

Rect TodoActivity::secondButton() const {
  const Rect add = addButton();
  const int x = add.x + add.width + kButtonGap;
  return Rect{x, add.y, renderer.getScreenWidth() - kMargin - x, kButtonHeight};
}

void TodoActivity::drawButtonLabel(const Rect& button, const char* text, bool black) const {
  const std::string shown = renderer.truncatedText(UI_12_FONT_ID, text, button.width - 16);
  const int x = button.x + (button.width - renderer.getTextWidth(UI_12_FONT_ID, shown.c_str())) / 2;
  const int y = button.y + (button.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2;
  renderer.drawText(UI_12_FONT_ID, x, y, shown.c_str(), black);
}

// ---- Input --------------------------------------------------------------

void TodoActivity::loopDetail() {
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (inRect(tapX, tapY, detailButton(0))) {
      saveDetail();
    } else if (inRect(tapX, tapY, detailButton(1))) {
      confirmDeleteAt(detailIndex, /*fromDetail=*/true);
    } else if (inRect(tapX, tapY, detailButton(2))) {
      closeDetail();  // 取消: discard the draft, stored item untouched
      requestUpdate();
    } else if (inRect(tapX, tapY, detailPanel())) {
      openEditKeyboard();
    }
    return;
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    scrollDetail(swipe == MappedInputManager::SwipeDir::Up ? 1 : -1);
    return;
  }
  // Direction keys page through long content, matching the hints.
  buttonNavigator.onNext([this] { scrollDetail(1); });
  buttonNavigator.onPrevious([this] { scrollDetail(-1); });

  // Confirm edits (same as tapping the text); Back cancels like the
  // 取消 button. A long Confirm press is consumed so its release
  // cannot also open the keyboard.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, kLongPressMs)) {
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    openEditKeyboard();
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    closeDetail();
    requestUpdate();
  }
}

void TodoActivity::scrollDetail(int deltaPages) {
  const Rect panel = detailPanel();
  const int totalLines = static_cast<int>(wrapDetailText(renderer, detailDraft, panel.width - 48).size());
  const int maxScroll = std::max(0, totalLines - detailVisibleLines());
  const int next = std::max(0, std::min(maxScroll, detailScroll + deltaPages * detailVisibleLines()));
  if (next != detailScroll) {
    detailScroll = next;
    requestUpdate();
  }
}

void TodoActivity::loop() {
  if (!notice.empty() && static_cast<long>(millis() - noticeUntil) >= 0) {
    notice.clear();
    requestUpdate();
  }
  if (detailOpen) {
    loopDetail();
    return;
  }
  const int count = visibleCount();

  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (inRect(tapX, tapY, tabRect(false)) || inRect(tapX, tapY, tabRect(true))) {
      const bool doneTab = inRect(tapX, tapY, tabRect(true));
      if (doneTab != showDone) {
        showDone = doneTab;
        selected = 0;
        clampSelected();
        requestUpdate();
      }
      return;
    }
    if (inRect(tapX, tapY, addButton())) {
      openAdd();
      return;
    }
    if (inRect(tapX, tapY, secondButton())) {
      if (showDone) {
        confirmClearDone();
      } else if (count > 0) {
        confirmDeleteAt(itemIndexAt(selected), /*fromDetail=*/false);
      }
      return;
    }
    if (count > 0) {
      const int start = pageStart();
      const int visible = visibleRows();
      for (int row = 0; row < visible && start + row < count; ++row) {
        const Rect rect = rowRect(row);
        if (!inRect(tapX, tapY, rect)) continue;
        selected = start + row;
        if (inRect(tapX, tapY, checkboxHitRect(rect))) {
          // Only the square toggles 未完成 <-> 已完成.
          toggleSelected();
        } else if (inRect(tapX, tapY, textHitRect(rect))) {
          // Tapping the item itself shows the full content; it must
          // never move the item to the other tab.
          openDetail(itemIndexAt(selected));
        } else {
          requestUpdate();  // row padding: selection only
        }
        return;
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
  // wasLongPressed, so it cannot also open the detail page); short
  // Confirm opens the selected item's full content, like tapping its
  // text -- toggling is the checkbox square's job only. On an empty
  // pending tab it opens the add keyboard instead.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, kLongPressMs)) {
    openAdd();
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (count == 0) {
      if (!showDone) openAdd();
    } else {
      openDetail(itemIndexAt(selected));
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    activityManager.goToApps();
  }
}

// ---- Rendering ------------------------------------------------------------

void TodoActivity::render(RenderLock&&) {
  if (detailOpen) {
    renderDetail();
  } else {
    renderList();
  }
}

void TodoActivity::drawNotice(int buttonTopY) const {
  if (notice.empty()) return;
  // Toast just above the button row, clear of the hints.
  const int sw = renderer.getScreenWidth();
  const int height = 52;
  const int y = buttonTopY - 8 - height;
  renderer.fillRect(0, y, sw, height, true);
  const std::string shown = renderer.truncatedText(UI_12_FONT_ID, notice.c_str(), sw - 2 * kMargin);
  renderer.drawCenteredText(UI_12_FONT_ID, y + (height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2,
                            shown.c_str(), false);
}

void TodoActivity::renderList() {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_TODO));

  const int total = static_cast<int>(todo.items().size());
  const int done = static_cast<int>(todo.doneCount());
  const int count = visibleCount();

  // Tabs: 未完成 N / 已完成 N, the active one filled black.
  for (const bool doneTab : {false, true}) {
    const Rect tab = tabRect(doneTab);
    const bool active = doneTab == showDone;
    char label[48];
    snprintf(label, sizeof(label), doneTab ? tr(STR_SAM_TODO_TAB_DONE) : tr(STR_SAM_TODO_TAB_PENDING),
             static_cast<unsigned>(doneTab ? done : total - done));
    if (active) {
      renderer.fillRoundedRect(tab.x, tab.y, tab.width, tab.height, 12, Color::Black);
    } else {
      renderer.drawRoundedRect(tab.x, tab.y, tab.width, tab.height, 2, 12, true);
    }
    drawButtonLabel(tab, label, !active);
  }

  // Hint line under the tabs, per tab.
  const Rect hintBox = hintRect();
  renderer.drawCenteredText(UI_10_FONT_ID, hintBox.y,
                            showDone ? tr(STR_SAM_TODO_HINT_DONE) : tr(STR_SAM_TODO_HINT), true);

  const Rect panel = listPanel();
  if (count == 0) {
    const int blockHeight = titlePitch(renderer) + 16 + bodyPitch(renderer);
    int y = panel.y + (panel.height - blockHeight) / 2;
    renderer.drawCenteredText(UI_12_FONT_ID, y,
                              showDone ? tr(STR_SAM_TODO_EMPTY_DONE) : tr(STR_SAM_TODO_EMPTY), true,
                              EpdFontFamily::BOLD);
    if (!showDone) {
      y += titlePitch(renderer) + 16;
      const std::string hint =
          renderer.truncatedText(UI_10_FONT_ID, tr(STR_SAM_TODO_EMPTY_HINT), sw - 2 * kMargin);
      renderer.drawCenteredText(UI_10_FONT_ID, y, hint.c_str(), true);
    }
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
      const int index = itemIndexAt(start + row);
      if (index < 0) break;
      const auto& item = todo.items()[static_cast<size_t>(index)];
      const Rect rect = rowRect(row);
      const bool isSelected = start + row == selected;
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

  // Bottom actions: add (filled on pending), then 刪除 (pending) or
  // 清除已完成 (done, filled per the mockup).
  const Rect add = addButton();
  if (!showDone) {
    renderer.fillRoundedRect(add.x, add.y, add.width, add.height, 12, Color::Black);
    drawButtonLabel(add, tr(STR_SAM_TODO_ADD), false);
  } else {
    renderer.drawRoundedRect(add.x, add.y, add.width, add.height, 2, 12, true);
    drawButtonLabel(add, tr(STR_SAM_TODO_ADD), true);
  }
  const Rect second = secondButton();
  if (showDone) {
    if (done > 0) {
      renderer.fillRoundedRect(second.x, second.y, second.width, second.height, 12, Color::Black);
      drawButtonLabel(second, tr(STR_SAM_TODO_CLEAR_DONE), false);
    } else {
      renderer.drawRoundedRect(second.x, second.y, second.width, second.height, 1, 12, true);
      drawButtonLabel(second, tr(STR_SAM_TODO_CLEAR_DONE), true);
    }
  } else {
    renderer.drawRoundedRect(second.x, second.y, second.width, second.height, count > 0 ? 2 : 1, 12,
                             true);
    drawButtonLabel(second, tr(STR_SAM_DELETE), true);
  }

  drawNotice(add.y);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void TodoActivity::renderDetail() {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_TODO));

  const bool valid = detailIndex >= 0 && detailIndex < static_cast<int>(todo.items().size());
  const bool done = valid && todo.items()[static_cast<size_t>(detailIndex)].done;
  const bool unsaved = valid && detailDraft != todo.items()[static_cast<size_t>(detailIndex)].text;

  // Status chip: which tab this item belongs to (display only --
  // toggling stays on the list's checkbox square).
  const Rect chip = detailStatusChip();
  if (done) {
    renderer.fillRoundedRect(chip.x, chip.y, chip.width, chip.height, 12, Color::Black);
  } else {
    renderer.drawRoundedRect(chip.x, chip.y, chip.width, chip.height, 2, 12, true);
  }
  const char* stateText = done ? tr(STR_SAM_TODO_STATE_DONE) : tr(STR_SAM_TODO_STATE_PENDING);
  const int chipTextX = chip.x + (chip.width - renderer.getTextWidth(UI_10_FONT_ID, stateText)) / 2;
  const int chipTextY = chip.y + (chip.height - renderer.getLineHeight(UI_10_FONT_ID)) / 2 - 2;
  renderer.drawText(UI_10_FONT_ID, chipTextX, chipTextY, stateText, !done);

  // Full content, wrapped per codepoint so nothing is truncated.
  const Rect panel = detailPanel();
  renderer.drawRoundedRect(panel.x, panel.y, panel.width, panel.height, 1, 12, true);
  const int textX = panel.x + 24;
  const int textWidth = panel.width - 48;
  const std::vector<std::string> lines = wrapDetailText(renderer, detailDraft, textWidth);
  const int visibleLines = detailVisibleLines();
  const int maxScroll = std::max(0, static_cast<int>(lines.size()) - visibleLines);
  const int scroll = std::max(0, std::min(detailScroll, maxScroll));
  int y = panel.y + 24;
  if (detailDraft.empty()) {
    renderer.drawText(UI_12_FONT_ID, textX, y, tr(STR_SAM_TODO_EMPTY_TEXT), true);
  } else {
    for (int i = 0; i < visibleLines && scroll + i < static_cast<int>(lines.size()); ++i) {
      renderer.drawText(UI_12_FONT_ID, textX, y, lines[static_cast<size_t>(scroll + i)].c_str(), true);
      y += titlePitch(renderer);
    }
  }
  if (maxScroll > 0) {
    // Scroll thumb on the panel's right edge; swipe pages through.
    const int trackX = panel.x + panel.width - 14;
    const int trackY = panel.y + 16;
    const int trackHeight = panel.height - 32;
    const int thumbHeight = std::max(24, trackHeight * visibleLines / static_cast<int>(lines.size()));
    const int thumbY = trackY + (trackHeight - thumbHeight) * scroll / maxScroll;
    renderer.drawLine(trackX, trackY, trackX, trackY + trackHeight, 1, true);
    renderer.fillRect(trackX - 2, thumbY, 5, thumbHeight, true);
  }

  const Rect hintBox = detailHintRect();
  renderer.drawCenteredText(UI_10_FONT_ID, hintBox.y,
                            unsaved ? tr(STR_SAM_TODO_UNSAVED) : tr(STR_SAM_TODO_DETAIL_HINT), true);

  // 儲存 (filled) / 刪除 / 取消.
  const Rect save = detailButton(0);
  renderer.fillRoundedRect(save.x, save.y, save.width, save.height, 12, Color::Black);
  drawButtonLabel(save, tr(STR_SAVE), false);
  const Rect del = detailButton(1);
  renderer.drawRoundedRect(del.x, del.y, del.width, del.height, 2, 12, true);
  drawButtonLabel(del, tr(STR_SAM_DELETE), true);
  const Rect cancel = detailButton(2);
  renderer.drawRoundedRect(cancel.x, cancel.y, cancel.width, cancel.height, 2, 12, true);
  drawButtonLabel(cancel, tr(STR_CANCEL), true);

  drawNotice(save.y);

  const auto labels =
      mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_SAM_TODO_EDIT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}
#endif  // SAMOS_PRODUCT
