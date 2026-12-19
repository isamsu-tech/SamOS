#ifdef SAMOS_PRODUCT
#include "TodoMcp.h"

#include <Logging.h>

#include <cstdio>

#include "activities/apps/xiaozhi/XiaozhiProtocol.h"  // wire::jsonEscape
#include "sam/SamData.h"                              // sam::nowUnix
#include "sam/SamTodo.h"

namespace sam::todo_mcp {
namespace {

// Tool names follow the Xiaozhi device-tool convention
// (self.<area>.<action>, e.g. self.audio_speaker.set_volume on
// official firmware). Descriptions are what the server LLM reads to
// decide when to call, so they spell out the voice use cases.
constexpr const char* kToolsJson = R"JSON([
{"name":"self.todo.list","description":"列出使用者的待辦事項清單，含編號與完成狀態。當使用者問「我有什麼待辦事項」「待辦清單」時使用。","inputSchema":{"type":"object","properties":{}}},
{"name":"self.todo.add","description":"新增一項待辦事項。當使用者說「幫我記下…」「新增待辦…」「提醒我…」時使用。","inputSchema":{"type":"object","properties":{"text":{"type":"string","description":"待辦事項內容"}},"required":["text"]}},
{"name":"self.todo.complete","description":"把一項待辦事項標記為完成（或取消完成）。可用編號（index，從 1 開始，與 list 的編號相同）或內容關鍵字（text）指定。當使用者說「買牛奶完成了」「把第 2 項打勾」時使用。","inputSchema":{"type":"object","properties":{"index":{"type":"integer","description":"待辦編號，從 1 開始"},"text":{"type":"string","description":"待辦內容或關鍵字"},"done":{"type":"boolean","description":"true=完成（預設），false=取消完成"}}}},
{"name":"self.todo.delete","description":"刪除一項待辦事項。可用編號（index，從 1 開始）或內容關鍵字（text）指定。當使用者說「刪掉買牛奶那項」時使用。","inputSchema":{"type":"object","properties":{"index":{"type":"integer","description":"待辦編號，從 1 開始"},"text":{"type":"string","description":"待辦內容或關鍵字"}}}},
{"name":"self.todo.clear_completed","description":"清除所有已完成的待辦事項。當使用者說「清掉完成的待辦」時使用。","inputSchema":{"type":"object","properties":{}}}
])JSON";

std::string textResult(const std::string& text, bool isError) {
  return std::string("{\"content\":[{\"type\":\"text\",\"text\":\"") + xiaozhi::wire::jsonEscape(text) +
         "\"}],\"isError\":" + (isError ? "true" : "false") + "}";
}

std::string describeList(const SamTodo& todo) {
  if (todo.items().empty()) return "目前沒有待辦事項。";
  std::string out = "待辦事項共 " + std::to_string(todo.items().size()) + " 項，已完成 " +
                    std::to_string(todo.doneCount()) + " 項：";
  for (size_t i = 0; i < todo.items().size(); ++i) {
    const TodoItem& item = todo.items()[i];
    out += "\n" + std::to_string(i + 1) + ". " + (item.done ? "（已完成）" : "") + item.text;
  }
  return out;
}

// Resolves the target item from arguments: 1-based index wins, else
// first item whose text contains the keyword (preferring an undone
// match for complete, so "牛奶完成了" hits the open one). -1 = none.
int resolveIndex(const SamTodo& todo, JsonVariantConst arguments, bool preferUndone) {
  const int count = static_cast<int>(todo.items().size());
  if (!arguments["index"].isNull()) {
    const int index = arguments["index"].as<int>();
    return index >= 1 && index <= count ? index - 1 : -1;
  }
  const std::string keyword = arguments["text"] | "";
  if (keyword.empty()) return -1;
  int firstMatch = -1;
  for (int i = 0; i < count; ++i) {
    if (todo.items()[static_cast<size_t>(i)].text.find(keyword) == std::string::npos) continue;
    if (firstMatch < 0) firstMatch = i;
    if (preferUndone && !todo.items()[static_cast<size_t>(i)].done) return i;
    if (!preferUndone) return i;
  }
  return firstMatch;
}

bool saveOrError(SamTodo& todo, std::string& resultJson) {
  if (todo.save()) {
    todo.clearDirty();
    return true;
  }
  resultJson = textResult("待辦事項儲存失敗，請檢查 SD 卡。", true);
  return false;
}

}  // namespace

const char* toolsListJson() { return kToolsJson; }

bool callTool(const std::string& name, JsonVariantConst arguments, std::string& resultJson) {
  const bool isList = name == "self.todo.list";
  const bool isAdd = name == "self.todo.add";
  const bool isComplete = name == "self.todo.complete";
  const bool isDelete = name == "self.todo.delete";
  const bool isClear = name == "self.todo.clear_completed";
  if (!isList && !isAdd && !isComplete && !isDelete && !isClear) return false;

  SamTodo todo;
  if (!todo.load()) {
    resultJson = textResult("待辦事項讀取失敗，請檢查 SD 卡。", true);
    return true;
  }
  LOG_INF("TODO", "MCP tool %s (%u items)", name.c_str(), static_cast<unsigned>(todo.items().size()));

  if (isList) {
    resultJson = textResult(describeList(todo), false);
    return true;
  }
  if (isAdd) {
    const std::string text = arguments["text"] | "";
    if (!todo.add(text, nowUnix())) {
      resultJson = textResult(text.empty() ? "沒有收到待辦內容。" : "待辦事項已達上限，無法新增。", true);
      return true;
    }
    if (!saveOrError(todo, resultJson)) return true;
    resultJson = textResult("已新增待辦事項：" + todo.items().back().text + "（共 " +
                                std::to_string(todo.items().size()) + " 項）",
                            false);
    return true;
  }
  if (isClear) {
    const size_t removed = todo.clearDone();
    if (removed > 0 && !saveOrError(todo, resultJson)) return true;
    resultJson = textResult(removed > 0 ? "已清除 " + std::to_string(removed) + " 項已完成的待辦事項。"
                                        : "沒有已完成的待辦事項可清除。",
                            false);
    return true;
  }
  // complete / delete share target resolution.
  const int index = resolveIndex(todo, arguments, isComplete);
  if (index < 0) {
    resultJson = textResult("找不到符合的待辦事項。\n" + describeList(todo), true);
    return true;
  }
  const std::string itemText = todo.items()[static_cast<size_t>(index)].text;
  if (isComplete) {
    const bool done = arguments["done"] | true;
    todo.setDoneAt(static_cast<size_t>(index), done, nowUnix());
    if (!saveOrError(todo, resultJson)) return true;
    resultJson = textResult(std::string(done ? "已完成：" : "已取消完成：") + itemText, false);
  } else {
    todo.removeAt(static_cast<size_t>(index));
    if (!saveOrError(todo, resultJson)) return true;
    resultJson = textResult("已刪除待辦事項：" + itemText, false);
  }
  return true;
}

}  // namespace sam::todo_mcp
#endif  // SAMOS_PRODUCT
