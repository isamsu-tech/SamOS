#pragma once
// SamOS to-do list with two tabs (v3.10): 未完成 / 已完成. Only the
// checkbox square toggles an item between the tabs; tapping the item
// text opens a detail page showing the full text, where it can be
// edited directly (Zhuyin keyboard) and then saved, deleted, or the
// edit cancelled without touching the stored item. Add items through
// the Zhuyin keyboard (KeyboardEntryActivity), delete the selected
// pending item, or clear all completed items behind a confirmation.
// Data layer: sam::SamTodo (/samos/todo.tsv); the same file backs the
// Xiaozhi MCP tools in TodoMcp, so voice-added items appear here on
// next entry.
#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "sam/SamTodo.h"
#include "util/ButtonNavigator.h"

class TodoActivity final : public Activity {
 public:
  TodoActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  ButtonNavigator buttonNavigator;
  sam::SamTodo todo;
  bool showDone = false;  // false = 未完成 tab, true = 已完成 tab
  int selected = 0;       // position within the current tab
  std::string notice;
  unsigned long noticeUntil = 0;

  // Detail/edit page state. detailDraft is the not-yet-saved text:
  // keyboard edits land here first, 儲存 commits it through
  // SamTodo::setTextAt, 取消 discards it, 刪除 removes the item.
  bool detailOpen = false;
  int detailIndex = -1;  // index into todo.items() while detailOpen
  std::string detailDraft;
  int detailScroll = 0;  // first wrapped line shown in the detail panel

  // Filtered view over todo.items() for the current tab, computed by
  // scanning (no allocation): visibleCount() items, the pos-th of them
  // is items()[itemIndexAt(pos)].
  int visibleCount() const;
  int itemIndexAt(int pos) const;  // -1 when out of range
  int positionOf(int itemIndex) const;

  void openAdd();
  void toggleSelected();
  void openDetail(int itemIndex);
  void closeDetail();
  void openEditKeyboard();
  void saveDetail();
  // One confirmation (confirmOnly, the file/book deletion convention);
  // Back / tap-outside still cancels. fromDetail returns to the list
  // after a confirmed delete instead of staying on the detail page.
  void confirmDeleteAt(int itemIndex, bool fromDetail);
  void confirmClearDone();
  // Persists after a mutation; shows the save-failed notice on error.
  void saveNow();
  void showNotice(std::string text);
  void clampSelected();
  void loopDetail();
  void scrollDetail(int deltaPages);
  void renderList();
  void renderDetail();
  void drawNotice(int buttonTopY) const;

  // Layout geometry shared by render() and loop() so drawn controls
  // and their hit regions cannot drift apart (same pattern as
  // DictionaryActivity).
  int contentTop() const;
  int contentBottom() const;
  Rect tabRect(bool doneTab) const;
  Rect hintRect() const;
  Rect listPanel() const;
  int visibleRows() const;
  int pageStart() const;
  Rect rowRect(int visibleIndex) const;
  // Hit regions inside one row: only checkboxHitRect toggles the item,
  // textHitRect opens the detail page. They are disjoint with a 6 px
  // gap; taps elsewhere in the row only move the selection.
  Rect checkboxHitRect(const Rect& row) const;
  Rect textHitRect(const Rect& row) const;
  Rect addButton() const;
  // Right bottom button: 刪除 on the pending tab, 清除已完成 on done.
  Rect secondButton() const;
  // Detail page geometry: status chip, full-text panel (tap to edit),
  // hint line, then 儲存 / 刪除 / 取消 across the bottom.
  Rect detailStatusChip() const;
  Rect detailPanel() const;
  Rect detailHintRect() const;
  Rect detailButton(int index) const;  // 0 = 儲存, 1 = 刪除, 2 = 取消
  int detailVisibleLines() const;
  void drawButtonLabel(const Rect& button, const char* text, bool black) const;
};
