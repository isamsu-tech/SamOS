#pragma once
// Xiaozhi MCP tools for the SamOS to-do list. The Xiaozhi protocol
// lets the server LLM call device-side tools over the same WebSocket
// (JSON-RPC 2.0 inside {"type":"mcp","payload":{...}} messages):
// the device declares "mcp":true in its hello features, answers
// initialize / tools/list, and executes tools/call. This module
// implements the to-do tools against the same /samos/todo.tsv the
// TodoActivity edits, so "幫我記下買牛奶" spoken to 小智AI lands in
// the 待辦事項 app, and the app reflects voice changes on next entry.
//
// Wiring (coordinator, in XiaozhiClient.cpp — kept out of this
// module so the audio fixes there do not collide):
//   1. hello + OTA protocol features: "mcp":false -> "mcp":true
//      (two places).
//   2. #include "activities/apps/todo/TodoMcp.h"
//   3. In the mcp branch of handleJson: tools/list result becomes
//      {"tools":<toolsListJson()>} and tools/call dispatches to
//      callTool(name, arguments, resultJson).
//
// Threading: callTool runs on the Xiaozhi worker thread. SamTodo
// serialises its file operations; the to-do activity is never in the
// foreground while a voice session runs. Tool results (item text)
// go to the Xiaozhi server only when the user asks by voice.
#include <ArduinoJson.h>

#include <string>

namespace sam::todo_mcp {

// JSON array of tool descriptors for the MCP tools/list result.
// Static storage; do not free.
const char* toolsListJson();

// Executes one tools/call. On return, resultJson holds the MCP
// result object ({"content":[...],"isError":...}) ready to embed in
// the JSON-RPC response. Returns false only when `name` is not a
// to-do tool (caller falls back to its unsupported-tool reply);
// tool-level failures return true with isError set.
bool callTool(const std::string& name, JsonVariantConst arguments, std::string& resultJson);

}  // namespace sam::todo_mcp
