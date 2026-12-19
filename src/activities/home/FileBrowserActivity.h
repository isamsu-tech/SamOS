#pragma once

#include <HalStorage.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

class FileBrowserActivity final : public UiListActivity {
 public:
  enum class Mode { Books, PickFirmware, PickPng, PickAvatar, PickWallpaper };

  // One file/folder handed to this browser for a copy-paste or move flow.
  // The library shelf's multi-select uses setPendingOperation() so its
  // 複製/移動 reuse this browser's destination picker, chunked copy engine,
  // conflict handling and progress/cancel instead of a second implementation.
  struct PendingItem {
    std::string path;
    std::string entry;  // clean name, no trailing '/'
    bool isDirectory = false;
  };
  enum class PendingKind : uint8_t { None, Copy, Move };
  static void setPendingOperation(PendingKind kind, std::vector<PendingItem> items);

 private:
  enum class EditAction : uint8_t { Rename, Move, Delete, Open, Copy, Paste, NewFolder };
  enum class BrowserState : uint8_t { Browsing, ChoosingMoveDestination };

  // Deletion
  bool removeDirFile(const std::string& fullPath);
  void promptDelete(const std::string& fullPath, const std::string& entry);

  void showEditMenu();
  void executeEditAction(EditAction action);
  void promptRename();
  void beginMove();
  void cancelMove();
  void completeMove();
  bool relocateDirectoryData(const std::string& oldPath, const std::string& newPath);
  bool relocatePathData(const std::string& oldPath, const std::string& newPath, bool isDirectory);
  void finishEdit(const std::string& returnPath, int fallbackIndex, const std::string& selectedEntry = "");
  void showNotice(StrId message);
  std::string selectedPath() const;

  // --- SamOS copy/paste + new folder -------------------------------------
  // Clipboard: remembered sources (files and/or folders) for this browser
  // session, from a single long-press copy or a multi-select 複製. It
  // survives folder navigation inside the browser (including the music
  // page pushed over it) and is cleared on onExit().
  std::vector<PendingItem> clipboardItems;
  void copySelectedToClipboard();
  void clearClipboard();
  void promptNewFolder();
  void beginPaste();
  // How a paste/move resolves destination names that already exist (or
  // collide with another item in the same batch). Asked once per batch.
  enum class ConflictPolicy : uint8_t { Overwrite, AutoRename, Skip };
  void startCopy(ConflictPolicy policy);
  void showNoticeText(const std::string& title, const std::string& body);

  // Chunked copy job, stepped from handleCustomInput() each loop pass with
  // a small time budget so input (Back / tap 取消) stays live and the
  // progress screen repaints between slices instead of freezing the UI for
  // a whole large file. Data lands in a "<name>.samos-copy-part" sibling
  // first and is renamed over the destination only once complete, so a
  // cancel/failure never destroys an existing destination file.
  enum class CopyPhase : uint8_t { Scanning, Copying };
  bool copyActive = false;
  CopyPhase copyPhase = CopyPhase::Scanning;
  // Top-level items still to paste, in order. Scanning totals every job's
  // bytes first so the % covers the whole batch; Copying then runs one job
  // at a time through its own temp sibling.
  struct CopyJob {
    std::string srcPath;
    std::string destEntry;  // final clean name inside copyDestDir
    bool isDirectory = false;
    bool overwrite = false;
  };
  std::vector<CopyJob> copyJobs;
  size_t copyJobIndex = 0;
  int copyDoneCount = 0;
  int copyFailedCount = 0;
  int copySkippedCount = 0;
  std::string copyDestDir;    // folder the paste lands in
  std::string copyDestEntry;  // current job's final clean name
  std::string copyTempPath;   // sibling temp path actually written
  std::string copyCurrentName;
  bool startNextCopyJob();  // false: no job left (batch finished)
  // Directory work stack: (source dir, temp destination dir). Scanning
  // walks it to total the bytes first (accurate % for folders); Copying
  // walks it again creating folders and queueing files one at a time.
  std::vector<std::pair<std::string, std::string>> copyDirStack;
  std::vector<std::pair<std::string, std::string>> copyFileQueue;
  HalFile copySrc;
  HalFile copyDst;
  bool copyFileOpen = false;
  bool copyFailed = false;
  uint64_t copyTotalBytes = 0;
  uint64_t copyDoneBytes = 0;
  int copyLastPercent = -1;
  uint32_t copyLastRenderMs = 0;
  std::unique_ptr<char[]> copyBuffer;  // 8 KiB chunk, freed when the job ends
  void stepCopy();
  bool openNextCopyFile();  // false: queue+stack exhausted (or failed)
  // Current job ended: install its temp sibling (or drop it) and advance to
  // the next job; cancelled stops the whole batch, keeping finished items.
  void finishCopyJob(bool success, bool cancelled);
  void finishCopyBatch(bool cancelled);
  void drawCopyScreen(UiScreen& screen);
  Rect copyCancelRect() const;

  Mode mode = Mode::Books;
  BrowserState browserState = BrowserState::Browsing;
  OptionPopup editPopup;

  // Move sources: one item (edit menu) or every checked item (multi-select
  // 移動 / library handoff). entry keeps the trailing '/' for folders.
  std::vector<PendingItem> moveSources;
  std::string moveReturnPath;
  int moveReturnIndex = 0;
  // Library handoff move: cancelling returns to the shelf, and a finished
  // move lands in the destination folder (Back then returns to the shelf).
  bool moveFromLibrary = false;

  // --- SamOS multi-select (long-press a row) -------------------------------
  // Checked rows of the CURRENT folder only; tapping toggles instead of
  // opening, Back exits the mode. The toolbar becomes 新增資料夾 / 複製 /
  // 移動 / 刪除 / 全選 / 取消 (in that order); physical-button users get the
  // same menu from a Confirm long-press while the mode is on.
  bool multiSelect = false;
  // Checked entry names (with trailing '/' for folders) in multiFolder.
  // Names, not row indices: creating a folder mid-selection reloads and
  // re-sorts the listing, and the checks must survive that refresh.
  std::vector<std::string> multiCheckedEntries;
  std::string multiFolder;
  bool isMultiChecked(int index) const;
  int multiCheckedCount() const { return static_cast<int>(multiCheckedEntries.size()); }
  bool multiCheckable(int index) const;
  void enterMultiSelect(int index);
  void exitMultiSelect();
  void toggleMultiChecked(int index);
  void showMultiMenu();
  void executeMultiAction(int action);  // 0 new folder, 1 copy, 2 move, 3 delete, 4 select all, 5 exit
  void copyCheckedToClipboard();
  void beginMoveChecked();
  void promptDeleteChecked();

  // Stepped batch job for multi move/delete: one top-level item per slice
  // from handleCustomInput(), so progress repaints and Back / tap-取消 stop
  // between items (finished items stay done). A single folder's recursive
  // delete/relocate is still one slice.
  enum class BatchKind : uint8_t { Move, Delete };
  bool batchActive = false;
  BatchKind batchKind = BatchKind::Delete;
  struct BatchItem {
    std::string srcPath;
    std::string entry;      // clean name
    std::string destEntry;  // move only: final clean name in batchDestDir
    bool isDirectory = false;
    bool overwrite = false;
  };
  std::vector<BatchItem> batchItems;
  size_t batchIndex = 0;
  int batchDoneCount = 0;
  int batchFailedCount = 0;
  int batchSkippedCount = 0;
  std::string batchDestDir;
  std::string batchReturnPath;
  int batchReturnIndex = 0;
  std::string batchCurrentName;
  void startBatch(BatchKind kind, std::vector<BatchItem> items, const std::string& destDir,
                  const std::string& returnPath, int returnIndex, int skipped);
  void stepBatch();
  void finishBatch(bool cancelled);
  void drawBatchScreen(UiScreen& screen);

  // Files state
  std::string basepath = "/";
  // Back never climbs above this folder: "/" normally, or the folder a scoped
  // browse started in, so Back there returns to the page that opened it.
  std::string rootPath = "/";
  std::vector<std::string> files;
  // Byte size per entry, parallel to `files` (0 for folders); captured during
  // the directory scan so list rows can show ".epub · 1.2 MB" without
  // re-statting every visible row on each repaint.
  std::vector<uint32_t> fileSizes;
  std::unique_ptr<char[]> fileNameBuffer;

  // SamOS: in-screen 清單/圖示 toggle (persisted via SETTINGS.inxLibraryLayout,
  // shared with the library shelf and the Settings entry).
  static constexpr freeink::ui::ActionId ACTION_LAYOUT = ACTION_USER;
  // SamOS file-operation toolbar (新增資料夾 / 貼上 / 清除複製).
  static constexpr freeink::ui::ActionId ACTION_NEW_FOLDER = ACTION_USER + 1;
  static constexpr freeink::ui::ActionId ACTION_PASTE = ACTION_USER + 2;
  static constexpr freeink::ui::ActionId ACTION_CLEAR_CLIPBOARD = ACTION_USER + 3;
  // Multi-select toolbar; the event value carries the executeMultiAction()
  // code (the FreeInkApp handler budget leaves one spare handler here).
  static constexpr freeink::ui::ActionId ACTION_MULTI = ACTION_USER + 4;
  void toggleLayout();
  bool layoutToggleVisible() const;  // Books browsing on a main-tabs theme

  // Per-row render buffers, derived from `files` and rebuilt only when it
  // changes (loadFiles()) rather than on every repaint — buildScreen() used to
  // rebuild a name/extension string and a ListItem per file on every render
  // (cursor move, tap flash, ...), which meant a 500-file directory allocated
  // 500 strings per repaint instead of once per directory load.
  std::vector<std::string> rowNames;
  std::vector<std::string> rowExtensions;
  std::vector<std::string> gridLabels;
  std::vector<freeink::ui::ListItem> rowItems;
  // getFileName()'s "[folder]" bracket formatting depends on the active
  // theme's showsFileIcons(); tracked so a theme change while this activity is
  // paused underneath (e.g. a Settings screen reached via a picker flow)
  // invalidates the cached rows on return instead of rendering stale ones.
  bool rowsUseFileIcons = false;

  // Pull-based rows: the SDK list resolves each drawn row on demand through
  // provideRow() (fui::ListProps::rowProvider), so the only per-file
  // residency is `files` itself — no full-length rowNames/rowExtensions/
  // rowItems arrays (a 1000-file folder used to pin ~100KB of vectors plus a
  // heap copy of every display name, which aborted under -fno-exceptions
  // when the contiguous blocks no longer fit). The label/value strings for
  // the row being laid out live in these scratch buffers; the provider
  // contract only needs them valid until the next provideRow() call.
  static constexpr size_t ROW_NAME_BUF_SIZE = 512;  // NAME_BUFFER_SIZE + "[]" + terminator slack
  char rowNameBuf[ROW_NAME_BUF_SIZE]{};
  char rowExtBuf[32]{};  // ".epub · 123.4 MB"
  static void provideRow(void* ctx, uint16_t index, freeink::ui::ListItem& item);

  // CJK fallback glyphs are prewarmed for a bounded window of rows around the
  // viewport (one SD pass per list page, like the reader TOC) instead of the
  // whole folder. -1 = nothing prewarmed; reset by loadFiles().
  static constexpr int PREWARM_WINDOW = 24;
  int prewarmedStart = -1;
  void prewarmRowGlyphs(int start);

  void rebuildRowItems();
  bool usesIconLayout() const;
  void drawIconGrid(UiScreen& screen, freeink::ui::Rect rect) const;

  int listCount() const override { return static_cast<int>(files.size()); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onRowLongPress(int index) override;
  // Long-press BACK goes to root; short Back goes up a directory (home/cancel at
  // root), and Confirm activates on RELEASE (a hold is "delete").
  bool handleCustomInput() override;
  bool handleButtons() override;
  // Header shows the current folder name (battery indicator via GUI.drawHeader);
  // footer labels depend on path depth and picker mode.
  void drawChrome() override;
  void drawFooter() override;
  void activateSelected();

  // Data loading. forceRescan bypasses (and clears) the in-memory directory
  // cache: used after rename/move/delete, which may affect other folders.
  void loadFiles(bool forceRescan = false);
  // Which folder `files` currently lists (empty: none / move-destination
  // listing), so loadFiles()/onExit() can stash it into the directory cache
  // by move instead of copying strings.
  std::string loadedPath;
  bool loadedShowHidden = false;
  size_t findEntry(const std::string& name) const;

 public:
  explicit FileBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string initialPath = "/",
                               Mode mode = Mode::Books, bool scoped = false);
  void onEnter() override;
  void onExit() override;
  bool preventAutoSleep() override { return copyActive || batchActive; }
  void render(RenderLock&& lock) override;
  MainTab mainTab() const override {
#ifdef SAMOS_LEGACY_PRODUCT
    // File navigation is a child of Storage, not the book shelf.
    return MainTab::None;
#else
    return mode == Mode::Books && browserState == BrowserState::Browsing ? MainTab::Library : MainTab::None;
#endif
  }
  bool mainTabBackReturnsToTabs() const override {
    return browserState == BrowserState::Browsing && basepath == rootPath;
  }
  void selectMainTabContentEdge(MainTabContentEdge edge) override;
};
