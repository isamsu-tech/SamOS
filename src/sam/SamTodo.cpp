#include "SamTodo.h"

#include <HalStorage.h>
#include <Logging.h>

#include <cstdlib>
#include <mutex>

#include "SamData.h"  // loadSdFile

namespace sam {
namespace {

constexpr const char* kTodoPath = "/samos/todo.tsv";
constexpr const char* kTodoTmpPath = "/samos/todo.tsv.tmp";
constexpr size_t kTodoMaxFileBytes = 256u * 1024;

// Serialises file access between the UI activity and the Xiaozhi MCP
// worker thread (see SamTodo.h). Never held across a load-modify-save
// sequence, only around each individual file operation.
std::mutex& todoFileMutex() {
  static std::mutex mutex;
  return mutex;
}

// Same escaping convention as the vocabulary book (SamData.cpp); kept
// local because that copy lives in an anonymous namespace there.
std::string escapeField(const std::string& field) {
  std::string out;
  out.reserve(field.size());
  for (const char c : field) {
    if (c == '\t') {
      out += "\\t";
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\\') {
      out += "\\\\";
    } else {
      out += c;
    }
  }
  return out;
}

std::string unescapeField(const std::string& field) {
  std::string out;
  out.reserve(field.size());
  for (size_t i = 0; i < field.size(); ++i) {
    if (field[i] == '\\' && i + 1 < field.size()) {
      const char next = field[++i];
      out += next == 't' ? '\t' : next == 'n' ? '\n' : next;
    } else {
      out += field[i];
    }
  }
  return out;
}

std::string trim(const std::string& text) {
  size_t begin = 0;
  size_t end = text.size();
  while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r' ||
                         text[begin] == '\n')) {
    ++begin;
  }
  while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r' ||
                         text[end - 1] == '\n')) {
    --end;
  }
  // Full-width space (U+3000, E3 80 80) is a common Zhuyin-keyboard
  // stray; trim it too.
  while (end - begin >= 3 && text.compare(begin, 3, "\xE3\x80\x80") == 0) begin += 3;
  while (end - begin >= 3 && text.compare(end - 3, 3, "\xE3\x80\x80") == 0) end -= 3;
  return text.substr(begin, end - begin);
}

// Caps text at kMaxTextBytes without splitting a UTF-8 codepoint.
std::string capText(std::string text) {
  if (text.size() > SamTodo::kMaxTextBytes) {
    size_t cut = SamTodo::kMaxTextBytes;
    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
    text.resize(cut);
  }
  return text;
}

}  // namespace

bool SamTodo::load() {
  items_.clear();
  dirty_ = false;
  std::lock_guard<std::mutex> lock(todoFileMutex());
  // First run: no to-do file yet is normal, not an error.
  if (!Storage.exists(kTodoPath)) return true;
  size_t size = 0;
  char* buffer = loadSdFile(kTodoPath, kTodoMaxFileBytes, size);
  if (!buffer) return false;
  const std::string text(buffer, size);
  free(buffer);
  size_t pos = 0;
  // Skip a UTF-8 BOM (PC editors add one).
  if (text.size() >= 3 && text.compare(0, 3, "\xEF\xBB\xBF") == 0) pos = 3;
  while (pos < text.size() && items_.size() < kMaxItems) {
    size_t lineEnd = text.find('\n', pos);
    if (lineEnd == std::string::npos) lineEnd = text.size();
    std::string line = text.substr(pos, lineEnd - pos);
    pos = lineEnd + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();  // CRLF
    if (trim(line).empty()) continue;
    TodoItem item;
    const size_t tab1 = line.find('\t');
    if (tab1 == std::string::npos) {
      // Plain-text line (hand-edited file): an undone item.
      item.text = capText(trim(line));
    } else {
      // done \t createdUnix \t doneUnix \t text; trailing fields may
      // be missing, extra tabs belong to the (escaped) text field
      // only when unescaped by hand, so keep the remainder whole.
      std::string fields[4];
      size_t fieldPos = 0;
      for (int i = 0; i < 4; ++i) {
        const size_t tab = i < 3 ? line.find('\t', fieldPos) : std::string::npos;
        fields[i] = line.substr(fieldPos, tab == std::string::npos ? std::string::npos : tab - fieldPos);
        if (tab == std::string::npos) break;
        fieldPos = tab + 1;
      }
      item.done = fields[0] == "1" || fields[0] == "true" || fields[0] == "x" || fields[0] == "X";
      item.createdUnix = static_cast<uint32_t>(strtoul(fields[1].c_str(), nullptr, 10));
      item.doneUnix = static_cast<uint32_t>(strtoul(fields[2].c_str(), nullptr, 10));
      item.text = capText(trim(unescapeField(fields[3])));
      if (!item.done) item.doneUnix = 0;
    }
    if (item.text.empty()) continue;
    items_.push_back(std::move(item));
  }
  return true;
}

bool SamTodo::save() const {
  std::lock_guard<std::mutex> lock(todoFileMutex());
  Storage.ensureDirectoryExists("/samos");
  HalFile file;
  if (!Storage.openFileForWrite("SAM", kTodoTmpPath, file)) return false;
  bool ok = true;
  for (const auto& item : items_) {
    const std::string line = std::string(item.done ? "1" : "0") + "\t" + std::to_string(item.createdUnix) +
                             "\t" + std::to_string(item.doneUnix) + "\t" + escapeField(item.text) + "\n";
    if (file.write(line.data(), line.size()) != line.size()) {
      ok = false;
      break;
    }
  }
  file.flush();
  file.close();
  if (!ok) {
    Storage.remove(kTodoTmpPath);
    LOG_ERR("TODO", "save failed while writing %s", kTodoTmpPath);
    return false;
  }
  return Storage.replaceFile(kTodoTmpPath, kTodoPath);
}

size_t SamTodo::doneCount() const {
  size_t count = 0;
  for (const auto& item : items_) {
    if (item.done) ++count;
  }
  return count;
}

bool SamTodo::add(const std::string& text, uint32_t nowUnixValue) {
  const std::string cleaned = capText(trim(text));
  if (cleaned.empty() || items_.size() >= kMaxItems) return false;
  TodoItem item;
  item.text = cleaned;
  item.createdUnix = nowUnixValue;
  items_.push_back(std::move(item));
  dirty_ = true;
  return true;
}

bool SamTodo::setTextAt(size_t index, const std::string& text) {
  if (index >= items_.size()) return false;
  const std::string cleaned = capText(trim(text));
  if (cleaned.empty()) return false;
  if (items_[index].text == cleaned) return true;
  items_[index].text = cleaned;
  dirty_ = true;
  return true;
}

bool SamTodo::setDoneAt(size_t index, bool done, uint32_t nowUnixValue) {
  if (index >= items_.size()) return false;
  TodoItem& item = items_[index];
  if (item.done == done) return true;
  item.done = done;
  item.doneUnix = done ? nowUnixValue : 0;
  dirty_ = true;
  return true;
}

bool SamTodo::toggleAt(size_t index, uint32_t nowUnixValue) {
  if (index >= items_.size()) return false;
  return setDoneAt(index, !items_[index].done, nowUnixValue);
}

bool SamTodo::removeAt(size_t index) {
  if (index >= items_.size()) return false;
  items_.erase(items_.begin() + static_cast<long>(index));
  dirty_ = true;
  return true;
}

size_t SamTodo::clearDone() {
  size_t removed = 0;
  for (size_t i = items_.size(); i-- > 0;) {
    if (items_[i].done) {
      items_.erase(items_.begin() + static_cast<long>(i));
      ++removed;
    }
  }
  if (removed > 0) dirty_ = true;
  return removed;
}

}  // namespace sam
