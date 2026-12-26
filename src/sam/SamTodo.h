#pragma once
// SamOS to-do list data layer: items persisted on the SD card at
// /samos/todo.tsv (one item per line:
// done(0/1) \t createdUnix \t doneUnix \t text, with \t \n \\
// escaped in the text, same convention as the vocabulary book in
// SamData). Saved atomically through a temp file.
//
// Parsing is tolerant: blank lines, CRLF, a UTF-8 BOM, missing
// trailing fields and plain-text lines (no tabs at all, e.g. a file
// hand-edited on a PC) are all accepted; a plain line becomes an
// undone item. Malformed lines are skipped, never fatal.
//
// Threading: load()/save() serialise on an internal mutex so the
// Xiaozhi MCP worker thread (TodoMcp) and the UI activity cannot
// interleave file writes. A load-modify-save sequence is not atomic
// across instances, which is fine in practice: only one foreground
// activity runs at a time, and the MCP tools only run while the
// Xiaozhi activity (not the to-do activity) is in front.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sam {

struct TodoItem {
  std::string text;
  bool done = false;
  uint32_t createdUnix = 0;
  uint32_t doneUnix = 0;  // 0 while undone
};

class SamTodo {
 public:
  static constexpr size_t kMaxItems = 500;
  // Byte cap for one item's text (truncated on a codepoint boundary).
  static constexpr size_t kMaxTextBytes = 200;

  // True even when no file exists yet (first run = empty list).
  // False only when an existing file cannot be read.
  bool load();
  bool save() const;
  const std::vector<TodoItem>& items() const { return items_; }
  size_t doneCount() const;
  // Trims surrounding whitespace; returns false when empty or full.
  // Caller saves.
  bool add(const std::string& text, uint32_t nowUnixValue);
  // Replaces one item's text (trimmed/capped like add()); done state
  // and both timestamps are preserved, so the on-disk format and the
  // item's tab do not change. False when out of range or the cleaned
  // text is empty. Caller saves.
  bool setTextAt(size_t index, const std::string& text);
  // Flips done state, stamping/clearing doneUnix. Caller saves.
  bool toggleAt(size_t index, uint32_t nowUnixValue);
  bool setDoneAt(size_t index, bool done, uint32_t nowUnixValue);
  bool removeAt(size_t index);
  // Removes every done item; returns how many. Caller saves.
  size_t clearDone();
  bool dirty() const { return dirty_; }
  void clearDirty() { dirty_ = false; }

 private:
  std::vector<TodoItem> items_;
  bool dirty_ = false;
};

}  // namespace sam
