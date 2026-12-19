#pragma once
// SamOS to-do list: tap a row (or press Confirm) to check/uncheck,
// add items through the Zhuyin keyboard (KeyboardEntryActivity),
// delete the selected item or clear completed ones behind a
// confirmation. Data layer: sam::SamTodo (/samos/todo.tsv); the same
// file backs the Xiaozhi MCP tools in TodoMcp, so voice-added items
// appear here on next entry.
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
  int selected = 0;
  std::string notice;
  unsigned long noticeUntil = 0;

  void openAdd();
  void toggleSelected();
  void confirmDeleteSelected();
  void confirmClearDone();
  // Persists after a mutation; shows the save-failed notice on error.
  void saveNow();
  void showNotice(std::string text);
  void clampSelected();

  // Layout geometry shared by render() and loop() so drawn controls
  // and their hit regions cannot drift apart (same pattern as
  // DictionaryActivity).
  int contentTop() const;
  int contentBottom() const;
  Rect summaryRect() const;
  Rect listPanel() const;
  int visibleRows() const;
  int pageStart() const;
  Rect rowRect(int visibleIndex) const;
  Rect addButton() const;
  Rect deleteButton() const;
  Rect clearDoneButton() const;
  void drawButtonLabel(const Rect& button, const char* text, bool black) const;
};
