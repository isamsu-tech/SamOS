#include "FileBrowserActivity.h"

#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "InxItemLayout.h"
#include "MappedInputManager.h"
#include "ReadingStatsStore.h"
#include "RecentBooksStore.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/SubpageLayout.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "components/icons/inx_library.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"
#include "util/FileEditUtils.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "activities/home/SamStorageActivity.h"
#endif

namespace fui = freeink::ui;

namespace {
constexpr unsigned long GO_HOME_MS = 1000;
constexpr size_t NAME_BUFFER_SIZE = 500;
constexpr size_t MAX_COMPONENT_BYTES = 255;
constexpr char MOVE_HERE_ENTRY[] = "\x01";

std::string cleanEntryName(std::string entry) {
  if (!entry.empty() && entry.back() == '/') entry.pop_back();
  return entry;
}

std::string joinPath(const std::string& parent, const std::string& name) {
  return parent == "/" ? "/" + name : parent + "/" + name;
}

// Trim to at most maxBytes without splitting a UTF-8 sequence.
std::string trimUtf8Bytes(std::string s, const size_t maxBytes) {
  if (s.size() <= maxBytes) return s;
  s.resize(maxBytes);
  // Walk back over continuation bytes to the lead byte of the last
  // sequence; keep it only when the sequence is complete within the cap.
  size_t i = s.size();
  while (i > 0 && (static_cast<unsigned char>(s[i - 1]) & 0xC0) == 0x80) --i;
  if (i == 0) return {};  // nothing but continuation bytes (invalid input)
  const unsigned char lead = static_cast<unsigned char>(s[i - 1]);
  const size_t expected = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
  if (s.size() - (i - 1) < expected) s.resize(i - 1);
  return s;
}

// "book.epub" -> "book (2).epub" / folder "notes" -> "notes (2)", first
// name in `dir` that does not exist yet. Empty when 2..999 are all taken.
// `claimed` holds destination names earlier items of the same batch will
// take, so two same-named sources from different folders cannot be given
// the same auto-renamed destination.
std::string uniqueEntryName(const std::string& dir, const std::string& entry, const bool isDirectory,
                            const std::vector<std::string>* claimed = nullptr) {
  std::string stem = entry;
  std::string ext;
  if (!isDirectory) {
    const size_t dot = entry.rfind('.');
    if (dot != std::string::npos && dot > 0) {
      stem = entry.substr(0, dot);
      ext = entry.substr(dot);
    }
  }
  for (int n = 2; n <= 999; ++n) {
    const std::string suffix = " (" + std::to_string(n) + ")" + ext;
    if (suffix.size() >= MAX_COMPONENT_BYTES) return {};
    const std::string candidate = trimUtf8Bytes(stem, MAX_COMPONENT_BYTES - suffix.size()) + suffix;
    if (claimed != nullptr && std::find(claimed->begin(), claimed->end(), candidate) != claimed->end()) continue;
    if (!Storage.exists(joinPath(dir, candidate).c_str())) return candidate;
  }
  return {};
}

// Sibling temp name a copy is written to before the final rename. Never
// reuses an existing path, so cleanup after a cancel/failure can only ever
// delete data this copy created.
std::string copyTempEntryName(const std::string& dir, const std::string& entry) {
  for (int n = 0; n <= 99; ++n) {
    const std::string suffix = n == 0 ? ".samos-copy-part" : ".samos-copy-part" + std::to_string(n);
    if (suffix.size() >= MAX_COMPONENT_BYTES) return {};
    const std::string candidate = trimUtf8Bytes(entry, MAX_COMPONENT_BYTES - suffix.size()) + suffix;
    if (!Storage.exists(joinPath(dir, candidate).c_str())) return candidate;
  }
  return {};
}

// List-row trailing value: ".epub · 1.2 MB" (extension alone when size is
// unknown, empty for folders).
void formatEntryValue(const std::string& entry, const uint32_t size, char* buf, const size_t cap) {
  buf[0] = '\0';
  if (!entry.empty() && entry.back() == '/') return;
  const char* ext = "";
  if (const char* dot = strrchr(entry.c_str(), '.')) ext = dot;
  if (size == 0) {
    snprintf(buf, cap, "%s", ext);
  } else if (size < 1024) {
    snprintf(buf, cap, "%s · %u B", ext, static_cast<unsigned>(size));
  } else if (size < 1024 * 1024) {
    snprintf(buf, cap, "%s · %u KB", ext, static_cast<unsigned>((size + 512) / 1024));
  } else {
    snprintf(buf, cap, "%s · %u.%u MB", ext, static_cast<unsigned>(size / (1024 * 1024)),
             static_cast<unsigned>((size % (1024 * 1024)) * 10 / (1024 * 1024)));
  }
}

// In-memory directory-listing cache (SamOS v1.2). Re-entering a folder or
// stepping back to a parent used to re-enumerate the whole directory
// (openNextFile + getName + fileSize per entry) every time; a 500-file
// folder paid that on every navigation. Listings are stashed by move (no
// string copies) in a 4-slot LRU, capped so a huge folder cannot pin the
// heap while a book is open (the cache survives onExit): at most 512
// entries per folder, 768 across slots. A slot is only
// served when mode and the hidden-files setting match, it is under five
// minutes old, and no library-dirty mark (upload/download/rename/delete/
// move anywhere) has landed since it was filled — the generation check is
// what keeps an arrival in another activity from going unnoticed. A
// persistent SD cache was rejected: validating it needs the same directory
// enumeration it would save (FAT directory mtimes are unreliable and the
// root has none), and writing it on every navigation wears the card.
struct DirCacheSlot {
  std::string path;
  int mode = -1;
  bool showHidden = false;
  uint32_t generation = 0;
  uint32_t filledMs = 0;
  uint32_t lastUse = 0;
  std::vector<std::string> files;
  std::vector<uint32_t> sizes;
};
constexpr size_t DIR_CACHE_SLOTS = 4;
constexpr size_t DIR_CACHE_MAX_PER_DIR = 512;
constexpr size_t DIR_CACHE_MAX_ENTRIES = 768;
constexpr uint32_t DIR_CACHE_TTL_MS = 5u * 60u * 1000u;
DirCacheSlot dirCache[DIR_CACHE_SLOTS];
uint32_t dirCacheUseCounter = 0;

void clearDirCache() {
  for (auto& slot : dirCache) slot = DirCacheSlot{};
}

void stashDirCache(std::string path, const int mode, const bool showHidden, std::vector<std::string>&& files,
                   std::vector<uint32_t>&& sizes) {
  if (path.empty() || files.size() > DIR_CACHE_MAX_PER_DIR) return;
  // Replace a stale slot for the same folder, else take the LRU slot.
  DirCacheSlot* target = nullptr;
  for (auto& slot : dirCache) {
    if (slot.path == path && slot.mode == mode) target = &slot;
  }
  if (!target) {
    target = &dirCache[0];
    for (auto& slot : dirCache) {
      if (slot.path.empty() || slot.lastUse < target->lastUse) target = &slot;
    }
  }
  *target = DirCacheSlot{};
  target->path = std::move(path);
  target->mode = mode;
  target->showHidden = showHidden;
  target->generation = library::libraryIndexDirtyGeneration();
  target->filledMs = millis();
  target->lastUse = ++dirCacheUseCounter;
  target->files = std::move(files);
  target->sizes = std::move(sizes);
  // Enforce the total cap by evicting least-recently-used other slots.
  for (;;) {
    size_t total = 0;
    DirCacheSlot* lru = nullptr;
    for (auto& slot : dirCache) {
      total += slot.files.size();
      if (&slot != target && !slot.path.empty() && (!lru || slot.lastUse < lru->lastUse)) lru = &slot;
    }
    if (total <= DIR_CACHE_MAX_ENTRIES || !lru) break;
    *lru = DirCacheSlot{};
  }
}
}  // namespace

void formatFileName(const std::string& filename, char* buffer, size_t bufferSize);
void formatFileExtension(const std::string& filename, char* buffer, size_t bufferSize);
std::string getFileName(std::string filename);
std::string getFileExtension(const std::string& filename);

FileBrowserActivity::FileBrowserActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                         std::string initialPath, const Mode mode, const bool scoped)
    : UiListActivity("FileBrowser", renderer, mappedInput, /*wantsTouchLongPress=*/true),
      mode(mode),
      basepath(initialPath.empty() ? "/" : std::move(initialPath)) {
  if (scoped) rootPath = basepath;
}

namespace {
// Library multi-select handoff, consumed by the next browser onEnter().
// File-scope (not a member) because the shelf sets it before this activity
// exists; cleared on consumption so a later plain browse never inherits it.
FileBrowserActivity::PendingKind pendingKind = FileBrowserActivity::PendingKind::None;
std::vector<FileBrowserActivity::PendingItem> pendingItems;
}  // namespace

void FileBrowserActivity::setPendingOperation(const PendingKind kind, std::vector<PendingItem> items) {
  pendingKind = kind;
  pendingItems = std::move(items);
}

void FileBrowserActivity::loadFiles(const bool forceRescan) {
  prewarmedStart = -1;
  // Checks belong to one folder: leaving it (or picking a move destination)
  // ends multi-select, while a same-folder refresh (new folder created)
  // keeps them by name.
  if (multiSelect && (browserState != BrowserState::Browsing || basepath != multiFolder)) {
    multiSelect = false;
    multiCheckedEntries.clear();
    multiFolder.clear();
  }
  if (forceRescan) {
    // A mutation (rename/move/delete) may have changed folders other than
    // the one being reloaded; drop every cached listing.
    clearDirCache();
    loadedPath.clear();
  } else if (browserState == BrowserState::Browsing) {
    // Stash the listing we are leaving (by move, no copies), then serve the
    // destination from cache when it is still trustworthy.
    if (!loadedPath.empty() && loadedPath != basepath) {
      stashDirCache(loadedPath, static_cast<int>(mode), loadedShowHidden, std::move(files), std::move(fileSizes));
    }
    loadedPath.clear();
    const uint32_t generation = library::libraryIndexDirtyGeneration();
    for (auto& slot : dirCache) {
      if (slot.path == basepath && slot.mode == static_cast<int>(mode) &&
          slot.showHidden == (SETTINGS.showHiddenFiles != 0) && slot.generation == generation &&
          millis() - slot.filledMs < DIR_CACHE_TTL_MS) {
        files = std::move(slot.files);
        fileSizes = std::move(slot.sizes);
        slot = DirCacheSlot{};
        loadedPath = basepath;
        loadedShowHidden = SETTINGS.showHiddenFiles != 0;
        rebuildRowItems();
        return;
      }
    }
  } else {
    loadedPath.clear();
  }
  files.clear();
  fileSizes.clear();
  const auto addEntry = [this](std::string name, const uint32_t size) {
    files.push_back(std::move(name));
    fileSizes.push_back(size);
  };

  auto root = Storage.open(basepath.c_str());
  if (!root || !root.isDirectory()) {
    rebuildRowItems();  // files is empty; also drops any now-stale cached rows
    return;
  }

  root.rewindDirectory();

  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    root.close();
    rebuildRowItems();
    return;
  }

  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
    const bool isDirectory = file.isDirectory();
    if ((!SETTINGS.showHiddenFiles && fileNameBuffer[0] == '.') ||
        strcmp(fileNameBuffer.get(), "System Volume Information") == 0) {
      continue;
    }

    if (isDirectory) {
      const std::string entryName(fileNameBuffer.get());
      const std::string entryPath = joinPath(basepath, entryName);
      if (browserState == BrowserState::ChoosingMoveDestination) {
        // A folder cannot be a move destination for itself or its own
        // subtree (any of the sources, when several move together).
        bool excluded = FsHelpers::isProtectedPathComponent(entryName);
        for (const auto& source : moveSources) {
          if (excluded) break;
          excluded = source.isDirectory && FsHelpers::isSameOrDescendantPath(entryPath, source.path);
        }
        if (excluded) continue;
      }
      addEntry(entryName + "/", 0);
    } else {
      if (browserState == BrowserState::ChoosingMoveDestination) continue;
      std::string_view filename{fileNameBuffer.get()};
      switch (mode) {
        case Mode::Books:
#ifdef SAMOS_LEGACY_PRODUCT
          addEntry(std::string(filename), static_cast<uint32_t>(file.fileSize()));
#else
          if (FsHelpers::hasEpubExtension(filename) || FsHelpers::hasXtcExtension(filename) ||
              FsHelpers::hasTxtExtension(filename) || FsHelpers::hasMarkdownExtension(filename) ||
              FsHelpers::hasImageExtension(filename)) {
            addEntry(std::string(filename), static_cast<uint32_t>(file.fileSize()));
          }
#endif
          break;
        case Mode::PickFirmware:
          if (FsHelpers::checkFileExtension(filename, ".bin"))
            addEntry(std::string(filename), static_cast<uint32_t>(file.fileSize()));
          break;
        case Mode::PickPng:
          if (FsHelpers::hasPngExtension(filename))
            addEntry(std::string(filename), static_cast<uint32_t>(file.fileSize()));
          break;
        case Mode::PickAvatar:
        case Mode::PickWallpaper:
          if (FsHelpers::hasPngExtension(filename) || FsHelpers::hasBmpExtension(filename) ||
              FsHelpers::hasJpgExtension(filename))
            addEntry(std::string(filename), static_cast<uint32_t>(file.fileSize()));
          break;
      }
    }
  }
  root.close();
  // Same ordering FsHelpers::sortFileList applies (folders first, natural
  // name order), via a permutation so fileSizes stays parallel to files.
  {
    std::vector<size_t> order(files.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [this](const size_t a, const size_t b) {
      const bool dirA = files[a].back() == '/';
      const bool dirB = files[b].back() == '/';
      if (dirA != dirB) return dirA;
      return FsHelpers::naturalLess(files[a], files[b]);
    });
    std::vector<std::string> sortedFiles;
    std::vector<uint32_t> sortedSizes;
    sortedFiles.reserve(files.size());
    sortedSizes.reserve(files.size());
    for (const size_t i : order) {
      sortedFiles.push_back(std::move(files[i]));
      sortedSizes.push_back(fileSizes[i]);
    }
    files = std::move(sortedFiles);
    fileSizes = std::move(sortedSizes);
  }
  if (browserState == BrowserState::ChoosingMoveDestination) {
    files.insert(files.begin(), MOVE_HERE_ENTRY);
    fileSizes.insert(fileSizes.begin(), 0);
    loadedPath.clear();  // move-destination listings are never cached
  } else {
    loadedPath = basepath;
    loadedShowHidden = SETTINGS.showHiddenFiles != 0;
  }
  rebuildRowItems();
}

// Derives rowNames/rowExtensions/rowItems from `files`. Called whenever
// `files` changes (end of loadFiles()) so buildScreen() can reuse the cached
// rows on every repaint instead of re-deriving a name/extension string (and a
// ListItem) per file each time it's called.
void FileBrowserActivity::rebuildRowItems() {
  rowsUseFileIcons = UITheme::getInstance().getTheme().showsFileIcons();
  if (!UITheme::getInstance().hasMainTabs()) {
    rowNames.clear();
    rowExtensions.clear();
    rowItems.clear();
    gridLabels.clear();
    return;
  }
  rowNames.resize(files.size());
  rowExtensions.resize(files.size());
  rowItems.clear();
  rowItems.reserve(files.size());
  gridLabels.clear();
  if (usesIconLayout()) {
    gridLabels.resize(files.size());
    const int labelWidth = std::max(1, renderer.getScreenWidth() / InxGridGeometry::columns - 16);
    for (size_t i = 0; i < files.size(); ++i) {
      gridLabels[i] = renderer.truncatedText(UI_10_FONT_ID, getFileName(files[i]).c_str(), labelWidth);
    }
  }
  for (size_t i = 0; i < files.size(); i++) {
    rowNames[i] = files[i] == MOVE_HERE_ENTRY ? tr(STR_MOVE_HERE) : getFileName(files[i]);
    if (files[i] == MOVE_HERE_ENTRY) {
      rowExtensions[i].clear();
    } else {
      char valueBuf[32];
      formatEntryValue(files[i], i < fileSizes.size() ? fileSizes[i] : 0, valueBuf, sizeof(valueBuf));
      rowExtensions[i] = valueBuf;
    }
    fui::ListItem item;
    item.label = rowNames[i].c_str();
    if (!rowExtensions[i].empty()) item.value = rowExtensions[i].c_str();
    if (files[i] != MOVE_HERE_ENTRY) item.icon = listIconFor(UITheme::getFileIcon(files[i]));
    item.actionValue = static_cast<int16_t>(i);
    rowItems.push_back(item);
  }

  // One SD pass for every CJK filename in the folder; repaints then hit the
  // resident tables instead of re-reading per-string. Getter form: no
  // concatenated copy (a bare-new string append aborts under heap pressure).
  // The last index covers the bottom path band: basepath (possibly a CJK
  // folder name) draws in the same small font, so it must live in the same
  // batch or it would evict the rows' glyphs when the heap gate disables
  // union merging. (prewarmFallbackText appends the truncation ellipsis.)
  struct PrewarmCtx {
    const std::vector<std::string>* names;
    const std::string* path;
  } prewarmCtx{&rowNames, &basepath};
  renderer.prewarmFallbackText(
      uiScaleSpec().smallFontId,
      [](const void* ctx, uint32_t i) -> const char* {
        const auto* c = static_cast<const PrewarmCtx*>(ctx);
        return i < c->names->size() ? (*c->names)[i].c_str() : c->path->c_str();
      },
      &prewarmCtx, static_cast<uint32_t>(rowNames.size()) + 1);
}

bool FileBrowserActivity::usesIconLayout() const {
  return mode == Mode::Books && browserState == BrowserState::Browsing && UITheme::getInstance().hasMainTabs() &&
         InxGridGeometry::layoutFrom(SETTINGS.inxLibraryLayout) == InxItemLayout::Icons;
}

void FileBrowserActivity::drawIconGrid(UiScreen& screen, const fui::Rect rect) const {
  const int start = InxGridGeometry::pageStart(nav.selected, files.size());
  constexpr int iconSize = 72;
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const bool showSelection = showMainTabContentSelection();
  for (int slot = 0; slot < InxGridGeometry::itemsPerPage && start + slot < listCount(); ++slot) {
    const int index = start + slot;
    Rect cell = InxGridGeometry::cellBounds(slot, rect.width, rect.height);
    cell.x += rect.x;
    cell.y += rect.y;
    const bool selected = showSelection && index == nav.selected;
    if (selected) renderer.fillRect(cell.x, cell.y, cell.width, cell.height, true);
    const UIIcon type = UITheme::getFileIcon(files[index]);
    const uint8_t* icon = type == UIIcon::Folder ? FolderLarge : (type == UIIcon::Image ? ImageLarge : BookLarge);
    const int iconX = cell.x + (cell.width - iconSize) / 2;
    const int iconY = cell.y + std::max(4, (cell.height - iconSize - lineHeight - 6) / 2);
    if (selected)
      renderer.drawIconInverted(icon, iconX, iconY, iconSize);
    else
      renderer.drawIcon(icon, iconX, iconY, iconSize);
    const char* label =
        index < static_cast<int>(gridLabels.size()) ? gridLabels[index].c_str() : rowNames[index].c_str();
    const int labelX = cell.x + (cell.width - renderer.getTextWidth(UI_10_FONT_ID, label)) / 2;
    renderer.drawText(UI_10_FONT_ID, labelX, iconY + iconSize + 6, label, !selected);
    if (multiSelect) {
      // Checkbox in the cell corner: outline always, filled core + check
      // strokes when ticked; colours flip on the inverted selected cell.
      const int box = 26;
      const int bx = cell.x + 6;
      const int by = cell.y + 6;
      renderer.drawRect(bx, by, box, box, 2, !selected);
      if (isMultiChecked(index)) {
        renderer.fillRect(bx + 3, by + 3, box - 6, box - 6, !selected);
        renderer.drawLine(bx + 6, by + box / 2, bx + box / 2 - 2, by + box - 7, 3, selected);
        renderer.drawLine(bx + box / 2 - 2, by + box - 7, bx + box - 6, by + 6, 3, selected);
      }
    }
    screen.frame().hit(fui::Rect{static_cast<int16_t>(cell.x), static_cast<int16_t>(cell.y),
                                 static_cast<int16_t>(cell.width), static_cast<int16_t>(cell.height)},
                       ACTION_ROW, static_cast<int16_t>(index), fui::InputTouch | fui::InputLongPress);
  }
  GUI.drawSideScrollBar(renderer, Rect{rect.x, rect.y, rect.width, rect.height}, files.size(), start,
                        InxGridGeometry::itemsPerPage);
}

bool FileBrowserActivity::layoutToggleVisible() const {
  return mode == Mode::Books && browserState == BrowserState::Browsing && !multiSelect &&
         UITheme::getInstance().hasMainTabs();
}

void FileBrowserActivity::toggleLayout() {
  const bool toList = InxGridGeometry::layoutFrom(SETTINGS.inxLibraryLayout) != InxItemLayout::List;
  SETTINGS.inxLibraryLayout = static_cast<uint8_t>(toList ? InxItemLayout::List : InxItemLayout::Icons);
  SETTINGS.saveToFile();  // persisted preference, shared with library/settings
  const int selected = nav.selected;
  {
    RenderLock lock(*this);
    rebuildRowItems();  // grid labels only exist in icon layout
    nav.reset(selected);
  }
  app.clearTapFlash();
  requestUpdate();
}

void FileBrowserActivity::onEnter() {
  UiListActivity::onEnter();
  app.on(
      ACTION_LAYOUT,
      [](const fui::ActionEvent&, void* user) { static_cast<FileBrowserActivity*>(user)->toggleLayout(); }, this);
  app.on(
      ACTION_NEW_FOLDER,
      [](const fui::ActionEvent&, void* user) { static_cast<FileBrowserActivity*>(user)->promptNewFolder(); },
      this);
  app.on(
      ACTION_PASTE,
      [](const fui::ActionEvent&, void* user) { static_cast<FileBrowserActivity*>(user)->beginPaste(); }, this);
  app.on(
      ACTION_CLEAR_CLIPBOARD,
      [](const fui::ActionEvent&, void* user) { static_cast<FileBrowserActivity*>(user)->clearClipboard(); }, this);
  app.on(
      ACTION_MULTI,
      [](const fui::ActionEvent& event, void* user) {
        static_cast<FileBrowserActivity*>(user)->executeMultiAction(event.value);
      },
      this);

  // Library multi-select handoff (see setPendingOperation): Copy lands here
  // with the clipboard loaded for the usual paste flow; Move lands directly
  // in destination picking. Consumed exactly once.
  if (pendingKind != PendingKind::None && mode == Mode::Books) {
    if (pendingKind == PendingKind::Copy) {
      clipboardItems = std::move(pendingItems);
    } else {
      moveSources = std::move(pendingItems);
      for (auto& source : moveSources) {
        if (source.isDirectory && (source.entry.empty() || source.entry.back() != '/')) source.entry += '/';
      }
      moveReturnPath = basepath;
      moveReturnIndex = 0;
      moveFromLibrary = true;
      browserState = BrowserState::ChoosingMoveDestination;
    }
    pendingKind = PendingKind::None;
    pendingItems.clear();
  }

  fileNameBuffer = makeUniqueNoThrow<char[]>(NAME_BUFFER_SIZE);
  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "malloc failed for name buffer");
    return;
  }

  auto root = Storage.open(basepath.c_str());
  if (!root) {
    basepath = "/";
    rootPath = "/";
    loadFiles();
  } else if (!root.isDirectory()) {
    const std::string oldPath = basepath;
    basepath = FsHelpers::extractFolderPath(basepath);
    loadFiles();

    const auto pos = oldPath.find_last_of('/');
    const std::string fileName = oldPath.substr(pos + 1);
    // The first screen build pulls the viewport to it (ListNav follow-on-build).
    nav.selected = static_cast<int>(findEntry(fileName));
  } else {
    loadFiles();
  }
}

void FileBrowserActivity::onExit() {
  Activity::onExit();
  // A copy should never outlive the browser (input is gated while one
  // runs); if the activity is torn down anyway, drop the partial temp data
  // instead of leaving a ".samos-copy-part" behind. The clipboard is
  // session-scoped and does not survive leaving the browser.
  if (copyActive) {
    if (copyFileOpen) {
      copySrc.close();
      copyDst.close();
      copyFileOpen = false;
    }
    copyActive = false;
    if (Storage.exists(copyTempPath.c_str())) removeDirFile(copyTempPath);
  }
  copyBuffer.reset();
  copyDirStack.clear();
  copyFileQueue.clear();
  copyJobs.clear();
  batchActive = false;
  batchItems.clear();
  multiSelect = false;
  multiCheckedEntries.clear();
  clipboardItems.clear();
  // Keep the listing for a quick return to this folder (generation/TTL in
  // loadFiles decide whether it may be served again).
  if (browserState == BrowserState::Browsing && !loadedPath.empty()) {
    stashDirCache(loadedPath, static_cast<int>(mode), loadedShowHidden, std::move(files), std::move(fileSizes));
    loadedPath.clear();
  }
  files.clear();
  fileSizes.clear();
  rowNames.clear();
  rowExtensions.clear();
  gridLabels.clear();
  rowItems.clear();
  fileNameBuffer.reset();
  moveSources.clear();
  moveReturnPath.clear();
  moveFromLibrary = false;
}

void FileBrowserActivity::selectMainTabContentEdge(const MainTabContentEdge edge) {
  moveSelectionTo(MainTabs::contentEdgeIndex(edge, listCount()));
}

// To avoid traversing directories twice (once for cache clearing, once for deletion),
// we do both in one pass here, instead of using Storage.removeDir
bool FileBrowserActivity::removeDirFile(const std::string& fullPath) {
  auto file = Storage.open(fullPath.c_str());
  if (!file) {
    LOG_ERR("FileBrowser", "Failed to open for metadata clearing: %s", fullPath.c_str());
    return false;
  }

  if (!file.isDirectory()) {
    file.close();
    clearBookCache(fullPath);
    return Storage.remove(fullPath.c_str());
  }
  file.close();

  if (!fileNameBuffer) {
    LOG_ERR("FileBrowser", "fileNameBuffer not allocated");
    return false;
  }

  // Stack of (dirPath, postOrder): postOrder=true means rmdir this path after children are processed.
  std::vector<std::pair<std::string, bool>> stack;
  stack.reserve(16);
  stack.push_back({fullPath, false});

  while (!stack.empty()) {
    auto [currentPath, postOrder] = std::move(stack.back());
    stack.pop_back();

    if (postOrder) {
      if (!Storage.rmdir(currentPath.c_str())) {
        LOG_ERR("FileBrowser", "Failed to rmdir: %s", currentPath.c_str());
        return false;
      }
      continue;
    }

    auto dir = Storage.open(currentPath.c_str());
    if (!dir) {
      LOG_ERR("FileBrowser", "Failed to open dir: %s", currentPath.c_str());
      return false;
    }
    if (!dir.isDirectory()) {
      LOG_ERR("FileBrowser", "Not a directory: %s", currentPath.c_str());
      return false;
    }

    // Push this dir for post-order rmdir (after all children are processed).
    stack.push_back({currentPath, true});

    dir.rewindDirectory();
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      entry.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
      if (strcmp(fileNameBuffer.get(), ".") == 0 || strcmp(fileNameBuffer.get(), "..") == 0) {
        continue;
      }
      std::string entryPath = currentPath;
      if (entryPath.back() != '/') {
        entryPath += "/";
      }
      entryPath += fileNameBuffer.get();

      const bool isDir = entry.isDirectory();
      entry.close();

      if (isDir) {
        stack.push_back({std::move(entryPath), false});
      } else {
        clearBookCache(entryPath);
        if (!Storage.remove(entryPath.c_str())) {
          LOG_ERR("FileBrowser", "Failed to remove file: %s", entryPath.c_str());
          return false;
        }
      }
    }
  }

  return true;
}

std::string FileBrowserActivity::selectedPath() const {
  if (files.empty() || nav.selected < 0 || nav.selected >= listCount()) return {};
  if (files[nav.selected] == MOVE_HERE_ENTRY) return basepath;
  return joinPath(basepath, cleanEntryName(files[nav.selected]));
}

void FileBrowserActivity::showNotice(const StrId message) {
  constexpr StrId options[] = {StrId::STR_OK_BUTTON};
  editPopup.show(message, options, 1, 0, [](int) {});
  requestUpdate();
}

void FileBrowserActivity::showNoticeText(const std::string& title, const std::string& body) {
  const char* options[] = {tr(STR_OK_BUTTON)};
  editPopup.show(title.c_str(), body.c_str(), options, 1, 0, [](int) {});
  requestUpdate();
}

// --- SamOS multi-select -----------------------------------------------------

bool FileBrowserActivity::multiCheckable(const int index) const {
  if (index < 0 || index >= listCount() || files[index] == MOVE_HERE_ENTRY) return false;
  return !FsHelpers::isProtectedPathComponent(cleanEntryName(files[index]));
}

bool FileBrowserActivity::isMultiChecked(const int index) const {
  if (!multiSelect || index < 0 || index >= listCount()) return false;
  return std::find(multiCheckedEntries.begin(), multiCheckedEntries.end(), files[index]) !=
         multiCheckedEntries.end();
}

void FileBrowserActivity::enterMultiSelect(const int index) {
  if (mode != Mode::Books || browserState != BrowserState::Browsing || copyActive || batchActive ||
      !multiCheckable(index)) {
    return;
  }
  {
    RenderLock lock(*this);  // provideRow() reads the checks on the render task
    multiSelect = true;
    multiFolder = basepath;
    multiCheckedEntries.clear();
    multiCheckedEntries.push_back(files[index]);
  }
  app.clearTapFlash();
  requestUpdate(true);
}

void FileBrowserActivity::exitMultiSelect() {
  {
    RenderLock lock(*this);
    multiSelect = false;
    multiCheckedEntries.clear();
    multiFolder.clear();
  }
  app.clearTapFlash();
  requestUpdate(true);
}

void FileBrowserActivity::toggleMultiChecked(const int index) {
  if (!multiSelect || !multiCheckable(index)) return;
  {
    RenderLock lock(*this);
    const auto found = std::find(multiCheckedEntries.begin(), multiCheckedEntries.end(), files[index]);
    if (found != multiCheckedEntries.end()) {
      multiCheckedEntries.erase(found);
    } else {
      multiCheckedEntries.push_back(files[index]);
    }
  }
  app.clearTapFlash();
  requestUpdate();
}

// Physical-button path to the toolbar actions (touch users tap the toolbar
// itself): 新增資料夾 first, then 複製/移動/刪除, then 全選/取消多選.
void FileBrowserActivity::showMultiMenu() {
  if (!multiSelect) return;
  char title[64];
  snprintf(title, sizeof(title), tr(STR_SAM_MULTI_SELECTED), static_cast<unsigned>(multiCheckedCount()));
  const char* options[] = {tr(STR_NEW_FOLDER), tr(STR_COPY),         tr(STR_MOVE),
                           tr(STR_DELETE),     tr(STR_SAM_MULTI_SELECT_ALL), tr(STR_SAM_MULTI_EXIT)};
  editPopup.show(title, options, 6, 1, [this](const int index) { executeMultiAction(index); });
  requestUpdate();
}

void FileBrowserActivity::executeMultiAction(const int action) {
  if (!multiSelect || copyActive || batchActive) return;
  switch (action) {
    case 0:
      promptNewFolder();  // checks survive the same-folder refresh by name
      return;
    case 1:
      copyCheckedToClipboard();
      return;
    case 2:
      beginMoveChecked();
      return;
    case 3:
      promptDeleteChecked();
      return;
    case 4: {
      // Toggle: 全選 when anything is unchecked, clear when all are checked.
      bool allChecked = true;
      for (int i = 0; i < listCount(); i++) {
        if (multiCheckable(i) && !isMultiChecked(i)) allChecked = false;
      }
      {
        RenderLock lock(*this);
        multiCheckedEntries.clear();
        if (!allChecked) {
          for (int i = 0; i < listCount(); i++) {
            if (multiCheckable(i)) multiCheckedEntries.push_back(files[i]);
          }
        }
      }
      requestUpdate();
      return;
    }
    case 5:
      exitMultiSelect();
      return;
    default:
      return;
  }
}

void FileBrowserActivity::copyCheckedToClipboard() {
  if (multiCheckedEntries.empty()) return;
  clipboardItems.clear();
  for (const std::string& entry : multiCheckedEntries) {
    PendingItem item;
    item.entry = cleanEntryName(entry);
    item.isDirectory = !entry.empty() && entry.back() == '/';
    item.path = joinPath(basepath, item.entry);
    clipboardItems.push_back(std::move(item));
  }
  const int count = static_cast<int>(clipboardItems.size());
  exitMultiSelect();
  char body[64];
  snprintf(body, sizeof(body), tr(STR_SAM_COPIED_COUNT), static_cast<unsigned>(count));
  showNoticeText(tr(STR_COPY), body);
}

void FileBrowserActivity::beginMoveChecked() {
  if (multiCheckedEntries.empty()) return;
  moveSources.clear();
  for (const std::string& entry : multiCheckedEntries) {
    PendingItem item;
    item.entry = entry;  // keeps trailing '/' for folders
    item.isDirectory = !entry.empty() && entry.back() == '/';
    item.path = joinPath(basepath, cleanEntryName(entry));
    moveSources.push_back(std::move(item));
  }
  moveReturnPath = basepath;
  moveReturnIndex = nav.selected;
  moveFromLibrary = false;
  multiSelect = false;
  multiCheckedEntries.clear();
  multiFolder.clear();
  browserState = BrowserState::ChoosingMoveDestination;
  {
    RenderLock lock(*this);
    loadFiles();
    nav.selected = 0;
    nav.top = 0;
  }
  requestUpdate(true);
}

void FileBrowserActivity::promptDeleteChecked() {
  if (multiCheckedEntries.empty()) return;
  std::vector<BatchItem> items;
  for (const std::string& entry : multiCheckedEntries) {
    BatchItem item;
    item.entry = cleanEntryName(entry);
    item.isDirectory = !entry.empty() && entry.back() == '/';
    item.srcPath = joinPath(basepath, item.entry);
    items.push_back(std::move(item));
  }
  const std::string returnPath = basepath;
  const int returnIndex = nav.selected;
  char heading[96];
  snprintf(heading, sizeof(heading), tr(STR_SAM_MULTI_DELETE_CONFIRM), static_cast<unsigned>(items.size()));
  auto handler = [this, items, returnPath, returnIndex](const ActivityResult& result) {
    if (result.isCancelled) return;
    multiSelect = false;
    multiCheckedEntries.clear();
    multiFolder.clear();
    startBatch(BatchKind::Delete, items, "", returnPath, returnIndex, 0);
  };
  // v3.12: one confirmation only, no 取消 option; success returns straight
  // to the list (finishBatch shows no OK notice for a clean delete).
  if (!startActivityForResultWith<ConfirmationActivity>(std::move(handler), std::string(heading), std::string(),
                                                        ConfirmationActivity::BodyPlacement::Page,
                                                        /*confirmOnly=*/true)) {
    showNotice(StrId::STR_FILE_OPERATION_FAILED);
  }
}

void FileBrowserActivity::showEditMenu() {
  if (mode != Mode::Books || browserState != BrowserState::Browsing || copyActive || batchActive || multiSelect ||
      files.empty() || nav.selected < 0 || nav.selected >= listCount()) {
    return;
  }

  const std::string entry = cleanEntryName(files[nav.selected]);
  if (FsHelpers::isProtectedPathComponent(entry)) return;

  // Paste / new-folder also live on the toolbar (reachable in an empty
  // folder, where there is no row to long-press); listing them here too
  // keeps every file operation in one menu for physical-button users.
  const bool hasClipboard = !clipboardItems.empty();
  if (UITheme::getInstance().hasMainTabs()) {
    std::vector<const char*> actions = {tr(STR_COPY)};
    std::vector<EditAction> order = {EditAction::Copy};
    if (hasClipboard) {
      actions.push_back(tr(STR_PASTE));
      order.push_back(EditAction::Paste);
    }
    actions.push_back(tr(STR_NEW_FOLDER));
    order.push_back(EditAction::NewFolder);
    actions.push_back(tr(STR_RENAME));
    order.push_back(EditAction::Rename);
    actions.push_back(tr(STR_MOVE));
    order.push_back(EditAction::Move);
    actions.push_back(tr(STR_DELETE));
    order.push_back(EditAction::Delete);
    editPopup.show(entry.c_str(), actions.data(), static_cast<int>(actions.size()), 0,
                   [this, order](const int index) {
                     if (index >= 0 && index < static_cast<int>(order.size())) executeEditAction(order[index]);
                   });
  } else {
    std::vector<StrId> actions = {StrId::STR_OPEN, StrId::STR_COPY};
    std::vector<EditAction> order = {EditAction::Open, EditAction::Copy};
    if (hasClipboard) {
      actions.push_back(StrId::STR_PASTE);
      order.push_back(EditAction::Paste);
    }
    actions.push_back(StrId::STR_NEW_FOLDER);
    order.push_back(EditAction::NewFolder);
    actions.push_back(StrId::STR_DELETE);
    order.push_back(EditAction::Delete);
    actions.push_back(StrId::STR_RENAME);
    order.push_back(EditAction::Rename);
    actions.push_back(StrId::STR_MOVE);
    order.push_back(EditAction::Move);
    editPopup.show(StrId::STR_FILENAME, actions.data(), static_cast<int>(actions.size()), 0,
                   [this, order](const int index) {
                     if (index >= 0 && index < static_cast<int>(order.size())) executeEditAction(order[index]);
                   });
  }
  requestUpdate();
}

void FileBrowserActivity::executeEditAction(const EditAction action) {
  switch (action) {
    case EditAction::Rename:
      promptRename();
      return;
    case EditAction::Move:
      beginMove();
      return;
    case EditAction::Delete:
      if (!files.empty() && nav.selected >= 0 && nav.selected < listCount()) {
        promptDelete(selectedPath(), files[nav.selected]);
      }
      return;
    case EditAction::Open:
      activateSelected();
      return;
    case EditAction::Copy:
      copySelectedToClipboard();
      return;
    case EditAction::Paste:
      beginPaste();
      return;
    case EditAction::NewFolder:
      promptNewFolder();
      return;
  }
}

void FileBrowserActivity::promptRename() {
  if (files.empty() || nav.selected < 0 || nav.selected >= listCount()) return;

  const std::string entry = files[nav.selected];
  const std::string oldPath = selectedPath();
  const bool isDirectory = entry.back() == '/';
  const std::string extension = isDirectory ? std::string() : getFileExtension(entry);
  const size_t maxLength = MAX_COMPONENT_BYTES > extension.size() ? MAX_COMPONENT_BYTES - extension.size() : 0;
  const std::string initialName = isDirectory ? cleanEntryName(entry) : getFileName(entry);
  const int returnIndex = nav.selected;
  const std::string returnPath = basepath;

  auto handler = [this, oldPath, extension, isDirectory, returnIndex, returnPath](const ActivityResult& result) {
    if (result.isCancelled || !std::holds_alternative<KeyboardResult>(result.data)) return;

    const std::string& name = std::get<KeyboardResult>(result.data).text;
    if (!FsHelpers::isValidPathComponent(name) || FsHelpers::isProtectedPathComponent(name)) {
      showNotice(StrId::STR_INVALID_FILE_NAME);
      return;
    }

    const std::string newEntry = FileEditUtils::withPreservedExtension(name, extension);
    const std::string newPath = joinPath(returnPath, newEntry);
    if (newPath == oldPath) return;
    if (Storage.exists(newPath.c_str())) {
      showNotice(StrId::STR_TARGET_EXISTS);
      return;
    }
    if (!Storage.rename(oldPath.c_str(), newPath.c_str())) {
      LOG_ERR("FileBrowser", "Failed to rename %s to %s", oldPath.c_str(), newPath.c_str());
      showNotice(StrId::STR_FILE_OPERATION_FAILED);
      return;
    }

    const bool dataOk = relocatePathData(oldPath, newPath, isDirectory);
    finishEdit(returnPath, returnIndex, newEntry + (isDirectory ? "/" : ""));
    if (!dataOk) showNotice(StrId::STR_FILE_DATA_MIGRATION_FAILED);
  };

  if (!startActivityForResultWith<KeyboardEntryActivity>(std::move(handler), tr(STR_RENAME), initialName, maxLength,
                                                         InputType::Text)) {
    showNotice(StrId::STR_FILE_OPERATION_FAILED);
  }
}

void FileBrowserActivity::beginMove() {
  if (files.empty() || nav.selected < 0 || nav.selected >= listCount()) return;
  PendingItem item;
  item.entry = files[nav.selected];
  item.path = selectedPath();
  item.isDirectory = item.entry.back() == '/';
  moveSources.clear();
  moveSources.push_back(std::move(item));
  moveReturnPath = basepath;
  moveReturnIndex = nav.selected;
  moveFromLibrary = false;
  browserState = BrowserState::ChoosingMoveDestination;
  {
    RenderLock lock(*this);
    loadFiles();
    nav.selected = 0;
    nav.top = 0;
  }
  requestUpdate();
}

void FileBrowserActivity::cancelMove() {
  const std::string returnPath = moveReturnPath;
  const std::string sourceEntry = moveSources.empty() ? std::string() : moveSources.front().entry;
  const int returnIndex = moveReturnIndex;
  const bool fromLibrary = moveFromLibrary;
  browserState = BrowserState::Browsing;
  moveSources.clear();
  moveReturnPath.clear();
  moveFromLibrary = false;
  if (fromLibrary) {
    finish();  // back to the shelf that handed the items over
    return;
  }
  finishEdit(returnPath, returnIndex, sourceEntry);
}

void FileBrowserActivity::completeMove() {
  if (browserState != BrowserState::ChoosingMoveDestination || moveSources.empty()) return;
  if (basepath.size() > 1 && basepath.back() == '/') basepath.pop_back();

  // Classify every source against the chosen destination first; invalid
  // ones (same folder, own descendant, vanished) are skipped and counted,
  // name clashes are resolved by one policy question for the whole batch.
  std::vector<BatchItem> items;
  int skipped = 0;
  bool anyConflict = false;
  bool anySamePath = false;
  for (const auto& source : moveSources) {
    const std::string cleanEntry = cleanEntryName(source.entry);
    const std::string parent = FsHelpers::extractFolderPath(source.path);
    if (!Storage.exists(source.path.c_str()) || parent == basepath ||
        (source.isDirectory && FsHelpers::isSameOrDescendantPath(basepath, source.path))) {
      skipped++;
      continue;
    }
    BatchItem item;
    item.srcPath = source.path;
    item.entry = cleanEntry;
    item.destEntry = cleanEntry;
    item.isDirectory = source.isDirectory;
    const std::string destPath = joinPath(basepath, cleanEntry);
    if (Storage.exists(destPath.c_str())) {
      anyConflict = true;
      if (destPath == source.path) anySamePath = true;
    }
    items.push_back(std::move(item));
  }
  if (items.empty()) {
    showNotice(StrId::STR_CANNOT_MOVE_HERE);
    return;
  }
  const std::string destDir = basepath;
  const std::string returnPath = moveFromLibrary ? basepath : moveReturnPath;
  const int returnIndex = moveFromLibrary ? 0 : moveReturnIndex;
  auto launch = [this, items, destDir, returnPath, returnIndex, skipped](const ConflictPolicy policy) mutable {
    std::vector<std::string> claimed;
    std::vector<BatchItem> ready;
    int totalSkipped = skipped;
    for (auto& item : items) {
      const std::string destPath = joinPath(destDir, item.destEntry);
      const bool claimedClash =
          std::find(claimed.begin(), claimed.end(), item.destEntry) != claimed.end();
      if (claimedClash || Storage.exists(destPath.c_str())) {
        if (policy == ConflictPolicy::Skip) {
          totalSkipped++;
          continue;
        }
        if (policy == ConflictPolicy::AutoRename || destPath == item.srcPath) {
          item.destEntry = uniqueEntryName(destDir, item.entry, item.isDirectory, &claimed);
          if (item.destEntry.empty()) {
            totalSkipped++;
            continue;
          }
        } else {
          item.overwrite = true;
        }
      }
      claimed.push_back(item.destEntry);
      ready.push_back(std::move(item));
    }
    browserState = BrowserState::Browsing;
    moveSources.clear();
    moveReturnPath.clear();
    moveFromLibrary = false;
    if (ready.empty()) {
      finishEdit(returnPath, returnIndex);
      showNotice(StrId::STR_TARGET_EXISTS);
      return;
    }
    startBatch(BatchKind::Move, std::move(ready), destDir, returnPath, returnIndex, totalSkipped);
  };
  if (!anyConflict && items.size() == 1) {
    launch(ConflictPolicy::Skip);  // no clash: policy never consulted
    return;
  }
  // Even without an on-disk clash, several same-named sources need the
  // policy for their mutual collisions; ask only when a clash is possible.
  bool mutualClash = false;
  for (size_t i = 0; i < items.size() && !mutualClash; i++) {
    for (size_t j = i + 1; j < items.size(); j++) {
      if (items[i].entry == items[j].entry) mutualClash = true;
    }
  }
  if (!anyConflict && !mutualClash) {
    launch(ConflictPolicy::Skip);
    return;
  }
  std::vector<const char*> options;
  if (!anySamePath) options.push_back(tr(STR_SAM_CONFLICT_OVERWRITE_ALL));
  options.push_back(tr(STR_SAM_CONFLICT_RENAME_ALL));
  options.push_back(tr(STR_SAM_CONFLICT_SKIP));
  options.push_back(tr(STR_CANCEL));
  const int first = anySamePath ? 0 : 1;  // default: auto-rename, never overwrite
  editPopup.show(tr(STR_TARGET_EXISTS), options.data(), static_cast<int>(options.size()), first,
                 [launch, anySamePath](const int index) mutable {
                   const int choice = anySamePath ? index + 1 : index;
                   if (choice == 0) launch(ConflictPolicy::Overwrite);
                   if (choice == 1) launch(ConflictPolicy::AutoRename);
                   if (choice == 2) launch(ConflictPolicy::Skip);
                 });
  requestUpdate();
}

// --- Stepped batch job (multi move / delete) --------------------------------

void FileBrowserActivity::startBatch(const BatchKind kind, std::vector<BatchItem> items,
                                     const std::string& destDir, const std::string& returnPath,
                                     const int returnIndex, const int skipped) {
  batchKind = kind;
  batchItems = std::move(items);
  batchIndex = 0;
  batchDoneCount = 0;
  batchFailedCount = 0;
  batchSkippedCount = skipped;
  batchDestDir = destDir;
  batchReturnPath = returnPath;
  batchReturnIndex = returnIndex;
  batchCurrentName = batchItems.empty() ? std::string() : batchItems.front().entry;
  batchActive = !batchItems.empty();
  if (!batchActive) {
    finishEdit(batchReturnPath, batchReturnIndex);
    return;
  }
  requestUpdate(true);
}

void FileBrowserActivity::stepBatch() {
  const uint32_t sliceStart = millis();
  do {
    if (batchIndex >= batchItems.size()) {
      finishBatch(false);
      return;
    }
    const BatchItem& item = batchItems[batchIndex];
    batchCurrentName = item.entry;
    bool ok = false;
    if (batchKind == BatchKind::Delete) {
      ok = removeDirFile(item.srcPath);
      if (!ok) LOG_ERR("FileBrowser", "batch delete failed: %s", item.srcPath.c_str());
    } else {
      const std::string destPath = joinPath(batchDestDir, item.destEntry);
      ok = true;
      if (item.overwrite && Storage.exists(destPath.c_str())) ok = removeDirFile(destPath);
      if (ok) ok = Storage.rename(item.srcPath.c_str(), destPath.c_str());
      if (ok) {
        // Reading data (cache, recents, stats, open-book record) follows.
        if (!relocatePathData(item.srcPath, destPath, item.isDirectory)) {
          LOG_ERR("FileBrowser", "batch move data migration incomplete: %s", item.srcPath.c_str());
        }
      } else {
        LOG_ERR("FileBrowser", "batch move failed: %s -> %s", item.srcPath.c_str(), destPath.c_str());
      }
    }
    if (ok) {
      batchDoneCount++;
    } else {
      batchFailedCount++;
    }
    batchIndex++;
  } while (millis() - sliceStart < 30 && batchIndex < batchItems.size());
  if (batchIndex >= batchItems.size()) {
    finishBatch(false);
    return;
  }
  requestUpdate();
}

void FileBrowserActivity::finishBatch(const bool cancelled) {
  batchActive = false;
  const int done = batchDoneCount;
  const int failed = batchFailedCount;
  const int skipped = batchSkippedCount;
  batchItems.clear();
  // finishEdit marks the library index dirty and force-rescans listings, so
  // the shelf and every cached folder see the move/delete on next entry.
  finishEdit(batchReturnPath, batchReturnIndex);
  // v3.12: a clean delete goes straight back to the list — no second OK
  // notice. Cancelled/failed deletes and moves keep their result notice.
  if (!cancelled && failed == 0 && skipped == 0 && batchKind == BatchKind::Delete) return;
  char body[96];
  if (cancelled) {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_CANCELLED), static_cast<unsigned>(done));
  } else if (failed > 0 || skipped > 0) {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_DONE_FAILED), static_cast<unsigned>(done),
             static_cast<unsigned>(failed + skipped));
  } else {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_DONE), static_cast<unsigned>(done));
  }
  showNoticeText((batchKind == BatchKind::Move ? tr(STR_MOVE) : tr(STR_DELETE)), body);
}

void FileBrowserActivity::drawBatchScreen(UiScreen& screen) {
  (void)screen;
  const int pageWidth = renderer.getScreenWidth();
  const int pad = UITheme::getInstance().getMetrics().contentSidePadding;
  const int barWidth = pageWidth - pad * 2;
  const int barY = renderer.getScreenHeight() / 3;
  const int total = static_cast<int>(batchItems.size());
  const int percent = total == 0 ? 100 : static_cast<int>(batchIndex * 100 / batchItems.size());
  const std::string name = renderer.truncatedText(UI_10_FONT_ID, batchCurrentName.c_str(), barWidth);
  renderer.drawText(UI_10_FONT_ID, pad, barY - renderer.getLineHeight(UI_10_FONT_ID) - 16, name.c_str());
  renderer.drawRect(pad, barY, barWidth, 18, 2, true);
  if (percent > 0) renderer.fillRect(pad + 2, barY + 2, (barWidth - 4) * percent / 100, 14, true);
  char status[96];
  snprintf(status, sizeof(status), "%s %u/%u", (batchKind == BatchKind::Move ? tr(STR_SAM_MOVING) : tr(STR_SAM_DELETING)),
           static_cast<unsigned>(std::min<size_t>(batchIndex + 1, batchItems.size())),
           static_cast<unsigned>(total));
  renderer.drawText(UI_10_FONT_ID, pad, barY + 30, status);
  renderer.drawText(SMALL_FONT_ID, pad, barY + 30 + renderer.getLineHeight(UI_10_FONT_ID) + 8,
                    tr(STR_COPY_CANCEL_HINT));
  const Rect cancel = copyCancelRect();
  renderer.drawRoundedRect(cancel.x, cancel.y, cancel.width, cancel.height, 2, 8, true);
  const char* label = tr(STR_CANCEL);
  const int tw = renderer.getTextWidth(UI_10_FONT_ID, label);
  const int th = renderer.getLineHeight(UI_10_FONT_ID);
  renderer.drawText(UI_10_FONT_ID, cancel.x + (cancel.width - tw) / 2, cancel.y + (cancel.height - th) / 2, label);
}

// --- SamOS copy/paste + new folder ---------------------------------------

void FileBrowserActivity::copySelectedToClipboard() {
  if (mode != Mode::Books || browserState != BrowserState::Browsing || copyActive || files.empty() ||
      nav.selected < 0 || nav.selected >= listCount()) {
    return;
  }
  const std::string entry = cleanEntryName(files[nav.selected]);
  if (FsHelpers::isProtectedPathComponent(entry)) return;
  clipboardItems.clear();
  PendingItem item;
  item.path = selectedPath();
  item.entry = entry;
  item.isDirectory = files[nav.selected].back() == '/';
  clipboardItems.push_back(std::move(item));
  // Confirm what was copied and reveal the paste toolbar underneath.
  const char* options[] = {tr(STR_OK_BUTTON)};
  editPopup.show(tr(STR_COPIED_PREFIX), clipboardItems.front().entry.c_str(), options, 1, 0, [](int) {});
  requestUpdate();
}

void FileBrowserActivity::clearClipboard() {
  clipboardItems.clear();
  requestUpdate();
}

void FileBrowserActivity::promptNewFolder() {
  if (mode != Mode::Books || browserState != BrowserState::Browsing || copyActive || batchActive) return;
  const std::string returnPath = basepath;
  const int returnIndex = nav.selected;
  // KeyboardEntryActivity carries the Zhuyin IME on SamOS, so folder names
  // can be typed in Traditional Chinese like every other text field.
  auto handler = [this, returnPath, returnIndex](const ActivityResult& result) {
    if (result.isCancelled || !std::holds_alternative<KeyboardResult>(result.data)) return;
    const std::string& name = std::get<KeyboardResult>(result.data).text;
    if (!FsHelpers::isValidPathComponent(name) || FsHelpers::isProtectedPathComponent(name)) {
      showNotice(StrId::STR_INVALID_FILE_NAME);
      return;
    }
    const std::string newPath = joinPath(returnPath, name);
    if (Storage.exists(newPath.c_str())) {
      showNotice(StrId::STR_TARGET_EXISTS);
      return;
    }
    if (!Storage.mkdir(newPath.c_str(), false)) {
      LOG_ERR("FileBrowser", "Failed to create folder: %s", newPath.c_str());
      showNotice(StrId::STR_FILE_OPERATION_FAILED);
      return;
    }
    finishEdit(returnPath, returnIndex, name + "/");
  };
  if (!startActivityForResultWith<KeyboardEntryActivity>(std::move(handler), tr(STR_NEW_FOLDER), std::string(),
                                                         MAX_COMPONENT_BYTES, InputType::Text)) {
    showNotice(StrId::STR_FILE_OPERATION_FAILED);
  }
}

void FileBrowserActivity::beginPaste() {
  if (mode != Mode::Books || browserState != BrowserState::Browsing || copyActive || batchActive ||
      clipboardItems.empty()) {
    return;
  }
  // Drop sources that vanished or cannot land here (a folder into itself
  // or a descendant); paste the rest rather than failing the whole batch.
  std::vector<PendingItem> usable;
  int unusable = 0;
  for (const auto& item : clipboardItems) {
    auto source = Storage.open(item.path.c_str());
    const bool ok = source && source.isDirectory() == item.isDirectory &&
                    !(item.isDirectory && FsHelpers::isSameOrDescendantPath(basepath, item.path));
    if (source) source.close();
    if (ok) {
      usable.push_back(item);
    } else {
      unusable++;
    }
  }
  if (usable.empty()) {
    clearClipboard();
    showNotice(StrId::STR_COPY_SOURCE_GONE);
    return;
  }
  clipboardItems = usable;
  bool anyConflict = false;
  bool anySamePath = false;
  for (const auto& item : clipboardItems) {
    const std::string destPath = joinPath(basepath, item.entry);
    if (Storage.exists(destPath.c_str())) anyConflict = true;
    if (destPath == item.path) anySamePath = true;
  }
  bool mutualClash = false;
  for (size_t i = 0; i < clipboardItems.size() && !mutualClash; i++) {
    for (size_t j = i + 1; j < clipboardItems.size(); j++) {
      if (clipboardItems[i].entry == clipboardItems[j].entry) mutualClash = true;
    }
  }
  if (!anyConflict && !mutualClash) {
    startCopy(ConflictPolicy::Skip);  // no clash: policy never consulted
    return;
  }
  // One policy question for the whole batch. Pasting onto a source itself
  // cannot overwrite, so that choice disappears when it would apply.
  std::vector<const char*> options;
  if (!anySamePath) options.push_back(tr(STR_SAM_CONFLICT_OVERWRITE_ALL));
  options.push_back(tr(STR_SAM_CONFLICT_RENAME_ALL));
  options.push_back(tr(STR_SAM_CONFLICT_SKIP));
  options.push_back(tr(STR_CANCEL));
  char countBuf[64];
  snprintf(countBuf, sizeof(countBuf), tr(STR_SAM_MULTI_SELECTED),
           static_cast<unsigned>(clipboardItems.size()));
  const std::string headline = clipboardItems.size() == 1 ? clipboardItems.front().entry : countBuf;
  editPopup.show(tr(STR_TARGET_EXISTS), headline.c_str(), options.data(), static_cast<int>(options.size()),
                 anySamePath ? 0 : 1, [this, anySamePath](const int index) {
                   const int choice = anySamePath ? index + 1 : index;
                   if (choice == 0) startCopy(ConflictPolicy::Overwrite);
                   if (choice == 1) startCopy(ConflictPolicy::AutoRename);
                   if (choice == 2) startCopy(ConflictPolicy::Skip);
                 });
  requestUpdate();
  (void)unusable;  // counted again as skipped when the batch reports
}

void FileBrowserActivity::startCopy(const ConflictPolicy policy) {
  copyJobs.clear();
  copySkippedCount = 0;
  std::vector<std::string> claimed;
  for (const auto& item : clipboardItems) {
    CopyJob job;
    job.srcPath = item.path;
    job.destEntry = item.entry;
    job.isDirectory = item.isDirectory;
    const std::string destPath = joinPath(basepath, item.entry);
    const bool claimedClash = std::find(claimed.begin(), claimed.end(), item.entry) != claimed.end();
    if (claimedClash || Storage.exists(destPath.c_str())) {
      if (policy == ConflictPolicy::Skip) {
        copySkippedCount++;
        continue;
      }
      if (policy == ConflictPolicy::AutoRename || destPath == item.path) {
        job.destEntry = uniqueEntryName(basepath, item.entry, item.isDirectory, &claimed);
        if (job.destEntry.empty()) {
          copySkippedCount++;
          continue;
        }
      } else {
        job.overwrite = true;
      }
    }
    claimed.push_back(job.destEntry);
    copyJobs.push_back(std::move(job));
  }
  if (copyJobs.empty()) {
    showNotice(StrId::STR_TARGET_EXISTS);
    return;
  }
  copyBuffer = makeUniqueNoThrow<char[]>(8192);
  if (!copyBuffer) {
    LOG_ERR("FileBrowser", "copy setup failed (buffer OOM)");
    showNotice(StrId::STR_FILE_OPERATION_FAILED);
    return;
  }
  copyDestDir = basepath;
  copyJobIndex = 0;
  copyDoneCount = 0;
  copyFailedCount = 0;
  copyFileOpen = false;
  copyFailed = false;
  copyTotalBytes = 0;
  copyDoneBytes = 0;
  copyLastPercent = -1;
  copyLastRenderMs = 0;
  copyCurrentName = copyJobs.front().destEntry;
  copyDirStack.clear();
  copyFileQueue.clear();
  // Scanning totals every job first (folders walked, files statted) so the
  // progress % covers the whole batch, then Copying runs job by job.
  copyPhase = CopyPhase::Scanning;
  for (const auto& job : copyJobs) {
    if (job.isDirectory) {
      copyDirStack.push_back({job.srcPath, ""});
    } else {
      auto source = Storage.open(job.srcPath.c_str());
      copyTotalBytes += source ? source.fileSize64() : 0;
      if (source) source.close();
    }
  }
  copyActive = true;
  requestUpdate(true);
}

// Set up the next job's temp sibling and queue. False when none remain.
bool FileBrowserActivity::startNextCopyJob() {
  while (copyJobIndex < copyJobs.size()) {
    const CopyJob& job = copyJobs[copyJobIndex];
    const std::string tempEntry = copyTempEntryName(copyDestDir, job.destEntry);
    if (tempEntry.empty()) {
      LOG_ERR("FileBrowser", "copy: no temp name for %s", job.destEntry.c_str());
      copyFailedCount++;
      copyJobIndex++;
      continue;
    }
    copyDestEntry = job.destEntry;
    copyTempPath = joinPath(copyDestDir, tempEntry);
    copyCurrentName = job.destEntry;
    copyFailed = false;
    copyDirStack.clear();
    copyFileQueue.clear();
    if (job.isDirectory) {
      if (!Storage.mkdir(copyTempPath.c_str(), false) && !Storage.exists(copyTempPath.c_str())) {
        LOG_ERR("FileBrowser", "copy: cannot create temp dir %s", copyTempPath.c_str());
        copyFailedCount++;
        copyJobIndex++;
        continue;
      }
      copyDirStack.push_back({job.srcPath, copyTempPath});
    } else {
      copyFileQueue.push_back({job.srcPath, copyTempPath});
    }
    return true;
  }
  return false;
}

bool FileBrowserActivity::openNextCopyFile() {
  // Expand directories until a file is queued. The queue only ever holds
  // one directory's files (the next directory is expanded once it drains),
  // so a huge tree cannot pin a path string per file in RAM.
  while (copyFileQueue.empty() && !copyDirStack.empty()) {
    auto [srcDir, dstDir] = std::move(copyDirStack.back());
    copyDirStack.pop_back();
    auto dir = Storage.open(srcDir.c_str());
    if (!dir || !dir.isDirectory() || !fileNameBuffer) {
      LOG_ERR("FileBrowser", "copy: cannot open source dir %s", srcDir.c_str());
      copyFailed = true;
      return false;
    }
    dir.rewindDirectory();
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      entry.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
      if (strcmp(fileNameBuffer.get(), ".") == 0 || strcmp(fileNameBuffer.get(), "..") == 0) continue;
      const std::string name(fileNameBuffer.get());
      const bool isDirectory = entry.isDirectory();
      entry.close();
      if (isDirectory) {
        const std::string dstSub = joinPath(dstDir, name);
        if (!Storage.mkdir(dstSub.c_str(), false) && !Storage.exists(dstSub.c_str())) {
          LOG_ERR("FileBrowser", "copy: cannot create dir %s", dstSub.c_str());
          copyFailed = true;
          return false;
        }
        copyDirStack.push_back({joinPath(srcDir, name), dstSub});
      } else {
        copyFileQueue.push_back({joinPath(srcDir, name), joinPath(dstDir, name)});
      }
    }
    dir.close();
  }
  if (copyFileQueue.empty()) return false;  // exhausted: copy is complete
  auto [srcPath, dstPath] = std::move(copyFileQueue.back());
  copyFileQueue.pop_back();
  const size_t slash = srcPath.rfind('/');
  copyCurrentName = slash == std::string::npos ? srcPath : srcPath.substr(slash + 1);
  if (!Storage.openFileForRead("COPY", srcPath, copySrc) || !Storage.openFileForWrite("COPY", dstPath, copyDst)) {
    LOG_ERR("FileBrowser", "copy: cannot open %s -> %s", srcPath.c_str(), dstPath.c_str());
    copySrc = HalFile();
    copyDst = HalFile();
    copyFailed = true;
    return false;
  }
  copyFileOpen = true;
  return true;
}

void FileBrowserActivity::stepCopy() {
  // Small time slice per loop pass: input is polled between slices, so
  // Back / tap-取消 stays responsive and progress can repaint mid-copy.
  const uint32_t sliceStart = millis();
  while (millis() - sliceStart < 30) {
    if (copyPhase == CopyPhase::Scanning) {
      if (copyDirStack.empty()) {
        copyPhase = CopyPhase::Copying;
        if (!startNextCopyJob()) {
          finishCopyBatch(false);
          return;
        }
        continue;
      }
      const std::string srcDir = std::move(copyDirStack.back().first);
      copyDirStack.pop_back();
      auto dir = Storage.open(srcDir.c_str());
      if (!dir || !dir.isDirectory() || !fileNameBuffer) {
        LOG_ERR("FileBrowser", "copy scan: cannot open %s", srcDir.c_str());
        copyFailedCount++;
        finishCopyBatch(false);
        return;
      }
      dir.rewindDirectory();
      for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
        entry.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
        if (strcmp(fileNameBuffer.get(), ".") == 0 || strcmp(fileNameBuffer.get(), "..") == 0) continue;
        if (entry.isDirectory()) {
          copyDirStack.push_back({joinPath(srcDir, fileNameBuffer.get()), ""});
        } else {
          copyTotalBytes += entry.fileSize64();
        }
        entry.close();
      }
      dir.close();
      continue;
    }
    // Copying
    if (!copyFileOpen) {
      if (!openNextCopyFile()) {
        finishCopyJob(!copyFailed, false);
        return;
      }
      continue;
    }
    const int read = copySrc.read(copyBuffer.get(), 8192);
    if (read < 0) {
      LOG_ERR("FileBrowser", "copy: read failed on %s", copyCurrentName.c_str());
      finishCopyJob(false, false);
      return;
    }
    if (read == 0) {
      copySrc.close();
      copyDst.flush();
      copyDst.close();
      copyFileOpen = false;
      continue;
    }
    if (copyDst.write(copyBuffer.get(), static_cast<size_t>(read)) != static_cast<size_t>(read)) {
      LOG_ERR("FileBrowser", "copy: write failed on %s (card full?)", copyCurrentName.c_str());
      finishCopyJob(false, false);
      return;
    }
    copyDoneBytes += static_cast<uint64_t>(read);
  }
  const int percent =
      copyPhase == CopyPhase::Scanning || copyTotalBytes == 0
          ? 0
          : static_cast<int>(std::min<uint64_t>(100, copyDoneBytes * 100 / copyTotalBytes));
  const uint32_t now = millis();
  if (percent != copyLastPercent || now - copyLastRenderMs >= 600) {
    copyLastPercent = percent;
    copyLastRenderMs = now;
    requestUpdate();
  }
}

void FileBrowserActivity::finishCopyJob(const bool success, const bool cancelled) {
  if (copyFileOpen) {
    copySrc.close();
    copyDst.close();
    copyFileOpen = false;
  }
  copyDirStack.clear();
  copyFileQueue.clear();
  if (cancelled) {
    // Only the in-flight temp sibling is removed; finished items stay, and
    // an existing overwrite target is untouched until its copy completes.
    if (!copyTempPath.empty() && Storage.exists(copyTempPath.c_str())) removeDirFile(copyTempPath);
    finishCopyBatch(true);
    return;
  }
  bool ok = success;
  if (ok && copyJobIndex < copyJobs.size()) {
    const CopyJob& job = copyJobs[copyJobIndex];
    const std::string destPath = joinPath(copyDestDir, copyDestEntry);
    if (job.overwrite && Storage.exists(destPath.c_str())) ok = removeDirFile(destPath);
    if (ok) ok = Storage.rename(copyTempPath.c_str(), destPath.c_str());
    if (!ok) LOG_ERR("FileBrowser", "copy: cannot move %s to %s", copyTempPath.c_str(), destPath.c_str());
  }
  if (!ok && !copyTempPath.empty() && Storage.exists(copyTempPath.c_str())) removeDirFile(copyTempPath);
  if (ok) {
    copyDoneCount++;
  } else {
    copyFailedCount++;
  }
  copyJobIndex++;
  copyTempPath.clear();
  if (!startNextCopyJob()) finishCopyBatch(false);
}

void FileBrowserActivity::finishCopyBatch(const bool cancelled) {
  if (copyFileOpen) {
    copySrc.close();
    copyDst.close();
    copyFileOpen = false;
  }
  copyActive = false;
  copyBuffer.reset();
  copyDirStack.clear();
  copyFileQueue.clear();
  const int done = copyDoneCount;
  const int failed = copyFailedCount;
  const int skipped = copySkippedCount;
  const bool single = copyJobs.size() == 1 && skipped == 0;
  std::string lastEntry;
  if (!copyJobs.empty()) {
    const CopyJob& last = copyJobs.back();
    lastEntry = last.destEntry + (last.isDirectory ? "/" : "");
  }
  copyJobs.clear();
  // Clipboard is kept so the same items can be pasted into more folders.
  // finishEdit marks the library index dirty and force-rescans listings.
  if (done > 0) finishEdit(copyDestDir, 0, lastEntry);
  if (cancelled) {
    if (done == 0) {
      showNotice(StrId::STR_COPY_CANCELLED);
    } else {
      char body[96];
      snprintf(body, sizeof(body), tr(STR_SAM_BATCH_CANCELLED), static_cast<unsigned>(done));
      showNoticeText(tr(STR_COPY), body);
    }
    return;
  }
  if (single && done == 1) {
    showNotice(StrId::STR_COPY_DONE);
    return;
  }
  char body[96];
  if (failed > 0 || skipped > 0) {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_DONE_FAILED), static_cast<unsigned>(done),
             static_cast<unsigned>(failed + skipped));
  } else {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_DONE), static_cast<unsigned>(done));
  }
  showNoticeText(tr(STR_COPY), body);
}

Rect FileBrowserActivity::copyCancelRect() const {
  const int width = 220;
  const int height = 56;
  return Rect{(renderer.getScreenWidth() - width) / 2, renderer.getScreenHeight() - 170, width, height};
}

void FileBrowserActivity::drawCopyScreen(UiScreen& screen) {
  (void)screen;
  const int pageWidth = renderer.getScreenWidth();
  const int pad = UITheme::getInstance().getMetrics().contentSidePadding;
  const int barWidth = pageWidth - pad * 2;
  const int barY = renderer.getScreenHeight() / 3;
  const int percent = copyPhase == CopyPhase::Scanning || copyTotalBytes == 0
                          ? 0
                          : static_cast<int>(std::min<uint64_t>(100, copyDoneBytes * 100 / copyTotalBytes));

  const std::string name = renderer.truncatedText(UI_10_FONT_ID, copyCurrentName.c_str(), barWidth);
  renderer.drawText(UI_10_FONT_ID, pad, barY - renderer.getLineHeight(UI_10_FONT_ID) - 16, name.c_str());
  renderer.drawRect(pad, barY, barWidth, 18, 2, true);
  if (percent > 0) renderer.fillRect(pad + 2, barY + 2, (barWidth - 4) * percent / 100, 14, true);

  char status[96];
  if (copyPhase == CopyPhase::Scanning) {
    snprintf(status, sizeof(status), "%s", tr(STR_COPYING));
  } else if (copyJobs.size() > 1) {
    snprintf(status, sizeof(status), "%d%%  (%u/%u)  %llu / %llu KB", percent,
             static_cast<unsigned>(std::min<size_t>(copyJobIndex + 1, copyJobs.size())),
             static_cast<unsigned>(copyJobs.size()), static_cast<unsigned long long>(copyDoneBytes / 1024),
             static_cast<unsigned long long>(copyTotalBytes / 1024));
  } else {
    snprintf(status, sizeof(status), "%d%%  %llu / %llu KB", percent,
             static_cast<unsigned long long>(copyDoneBytes / 1024),
             static_cast<unsigned long long>(copyTotalBytes / 1024));
  }
  renderer.drawText(UI_10_FONT_ID, pad, barY + 30, status);
  renderer.drawText(SMALL_FONT_ID, pad, barY + 30 + renderer.getLineHeight(UI_10_FONT_ID) + 8,
                    tr(STR_COPY_CANCEL_HINT));

  const Rect cancel = copyCancelRect();
  renderer.drawRoundedRect(cancel.x, cancel.y, cancel.width, cancel.height, 2, 8, true);
  const char* label = tr(STR_CANCEL);
  const int tw = renderer.getTextWidth(UI_10_FONT_ID, label);
  const int th = renderer.getLineHeight(UI_10_FONT_ID);
  renderer.drawText(UI_10_FONT_ID, cancel.x + (cancel.width - tw) / 2, cancel.y + (cancel.height - th) / 2, label);
}

bool FileBrowserActivity::relocateDirectoryData(const std::string& oldPath, const std::string& newPath) {
  if (!fileNameBuffer) return false;

  bool ok = true;
  std::vector<std::string> directories;
  directories.reserve(16);
  directories.push_back(newPath);
  while (!directories.empty()) {
    std::string directoryPath = std::move(directories.back());
    directories.pop_back();
    auto directory = Storage.open(directoryPath.c_str());
    if (!directory || !directory.isDirectory()) {
      LOG_ERR("FileBrowser", "Failed to scan moved directory: %s", directoryPath.c_str());
      ok = false;
      continue;
    }

    directory.rewindDirectory();
    for (auto entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
      entry.getName(fileNameBuffer.get(), NAME_BUFFER_SIZE);
      if (strcmp(fileNameBuffer.get(), ".") == 0 || strcmp(fileNameBuffer.get(), "..") == 0) continue;
      const std::string entryPath = joinPath(directoryPath, fileNameBuffer.get());
      if (entry.isDirectory()) {
        directories.push_back(entryPath);
        continue;
      }
      const std::string oldEntryPath = FsHelpers::rebasePath(entryPath, newPath, oldPath);
      if (!relocateBookArtifacts(oldEntryPath, entryPath)) ok = false;
    }
  }

  if (!RECENT_BOOKS.updatePathPrefix(oldPath, newPath)) ok = false;
  if (!READING_STATS.updateBookPathPrefix(oldPath, newPath)) ok = false;
  if (FsHelpers::isSameOrDescendantPath(APP_STATE.openEpubPath, oldPath)) {
    APP_STATE.openEpubPath = FsHelpers::rebasePath(APP_STATE.openEpubPath, oldPath, newPath);
    if (!APP_STATE.saveToFile()) ok = false;
  }
  return ok;
}

bool FileBrowserActivity::relocatePathData(const std::string& oldPath, const std::string& newPath,
                                           const bool isDirectory) {
  if (isDirectory) return relocateDirectoryData(oldPath, newPath);
  return relocateBookArtifacts(oldPath, newPath) && relocateBookReferences(oldPath, newPath);
}

void FileBrowserActivity::finishEdit(const std::string& returnPath, const int fallbackIndex,
                                     const std::string& selectedEntry) {
  RenderLock lock(*this);
#ifdef SAMOS_LEGACY_PRODUCT
  SamStorageActivity::invalidateScan();  // files may have arrived or left
#endif
  basepath = returnPath;
  // Rename/move/delete (and a cancelled move, harmlessly) — the library
  // index and every cached listing must re-verify; neither happened before,
  // so the shelf kept showing deleted/renamed books until a manual rebuild.
  library::markLibraryIndexDirty();
  loadFiles(true);
  if (!selectedEntry.empty()) {
    nav.selected = static_cast<int>(findEntry(selectedEntry));
  } else if (files.empty()) {
    nav.selected = 0;
  } else {
    nav.selected = std::clamp(fallbackIndex, 0, listCount() - 1);
  }
  nav.follow(listCount());
  lock.unlock();
  requestUpdate(true);
}

void FileBrowserActivity::promptDelete(const std::string& fullPath, const std::string& entry) {
  const int returnIndex = nav.selected;
  auto handler = [this, fullPath, returnIndex](const ActivityResult& result) {
    if (result.isCancelled) return;
    if (removeDirFile(fullPath)) {
      finishEdit(basepath, returnIndex);
      return;
    }
    LOG_ERR("FileBrowser", "Failed to delete: %s", fullPath.c_str());
    showNotice(StrId::STR_FILE_OPERATION_FAILED);
  };

  const std::string heading = tr(STR_DELETE) + std::string("? ");
  if (!startActivityForResultWith<ConfirmationActivity>(std::move(handler), heading, cleanEntryName(entry),
                                                        ConfirmationActivity::BodyPlacement::Page,
                                                        /*confirmOnly=*/true)) {
    showNotice(StrId::STR_FILE_OPERATION_FAILED);
  }
}

void FileBrowserActivity::activateIndex(const int index) {
  // Activation navigates or opens; a lingering flash would gray an unrelated
  // row on the next list. In multi-select a tap toggles the check instead.
  app.clearTapFlash();
  if (multiSelect) {
    toggleMultiChecked(index);
    return;
  }
  activateSelected();
}

void FileBrowserActivity::onRowLongPress(const int index) {
  app.clearTapFlash();
  if (mode != Mode::Books) {
    activateSelected();
  } else if (multiSelect) {
    toggleMultiChecked(index);
  } else if (browserState == BrowserState::Browsing && multiCheckable(index)) {
    // SamOS: touch long-press enters multi-select with this row checked.
    // Single operations remain reachable with one item checked (複製/移動/
    // 刪除 on the toolbar); the edit menu (重新命名 etc.) stays on the
    // physical Confirm hold in activateSelected().
    enterMultiSelect(index);
  } else {
    showEditMenu();
  }
}

void FileBrowserActivity::activateSelected() {
  if (copyActive || batchActive || files.empty()) return;
  if (multiSelect) {
    toggleMultiChecked(nav.selected);
    return;
  }
  // A touch activation can carry a row index captured before a delete/reload
  // shrank the list; the next render re-registers the rows.
  if (nav.selected < 0 || nav.selected >= listCount()) return;

  const std::string& entry = files[nav.selected];
  if (browserState == BrowserState::ChoosingMoveDestination && entry == MOVE_HERE_ENTRY) {
    completeMove();
    return;
  }
  const bool isDirectory = (entry.back() == '/');

  if (mode != Mode::Books && !isDirectory) {
    std::string cleanBasePath = basepath;
    if (cleanBasePath.back() != '/') cleanBasePath += "/";
    ActivityResult res{FilePathResult{cleanBasePath + entry}};
    res.isCancelled = false;
    setResult(std::move(res));
    finish();
    return;
  }

  if (UITheme::getInstance().hasMainTabs() && mode == Mode::Books && browserState == BrowserState::Browsing &&
      mappedInput.getHeldTime() >= GO_HOME_MS) {
    showEditMenu();
    return;
  }

  RenderLock lock(*this);
  if (basepath.back() != '/') basepath += "/";
  if (isDirectory) {
    basepath += entry.substr(0, entry.length() - 1);
    loadFiles();
    nav.selected = 0;
    nav.top = 0;
    lock.unlock();
    requestUpdate();
  } else {
    const std::string fullPath = basepath + entry;
    lock.unlock();
#ifdef SAMOS_PRODUCT
    // Audio files play in the music page, pushed over this browser so
    // Back returns to the exact folder/selection/scroll position (the
    // browser activity stays alive on the stack; nothing reloads).
    // Extension match is case-insensitive (.MP3/.WAV included).
    if (FsHelpers::checkFileExtension(fullPath, ".mp3") || FsHelpers::checkFileExtension(fullPath, ".wav")) {
      // activateSelected() appended a trailing '/' to basepath above;
      // restore the canonical form or the resumed browser would treat
      // Back as "up from /music/" -> "/music" and join paths with "//".
      if (basepath.size() > 1 && basepath.back() == '/') basepath.pop_back();
      activityManager.pushMusicFile(fullPath);
      return;
    }
#endif
#ifdef SAMOS_LEGACY_PRODUCT
    if (!FsHelpers::hasEpubExtension(fullPath) && !FsHelpers::hasXtcExtension(fullPath) &&
        !FsHelpers::hasTxtExtension(fullPath) && !FsHelpers::hasMarkdownExtension(fullPath) &&
        !FsHelpers::hasBmpExtension(fullPath) && !FsHelpers::hasPngExtension(fullPath) &&
        !FsHelpers::hasJpgExtension(fullPath)) {
      showNotice(StrId::STR_SAM_NO_PREVIEW);
      return;
    }
#endif
    onSelectBook(fullPath);
  }
}

bool FileBrowserActivity::handleCustomInput() {
  // While a copy runs this is its engine room: one time slice per loop
  // pass, with Back / tap-取消 checked between slices. Everything else
  // (rows, swipes, buttons) is swallowed until the job ends.
  if (copyActive) {
    const Rect cancel = copyCancelRect();
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasTapInRect(cancel.x, cancel.y, cancel.width, cancel.height)) {
      finishCopyJob(false, true);
    } else {
      stepCopy();
    }
    return true;
  }
  if (batchActive) {
    const Rect cancel = copyCancelRect();
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasTapInRect(cancel.x, cancel.y, cancel.width, cancel.height)) {
      finishBatch(true);
    } else {
      stepBatch();
    }
    return true;
  }
  if (editPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return true;

  if (usesIconLayout()) {
    const auto swipe = mappedInput.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
      const int next =
          swipe == MappedInputManager::SwipeDir::Up
              ? ButtonNavigator::nextPageIndex(nav.selected, listCount(), InxGridGeometry::itemsPerPage)
              : ButtonNavigator::previousPageIndex(nav.selected, listCount(), InxGridGeometry::itemsPerPage);
      moveSelectionTo(next);
      return true;
    }
  }

  // Long press BACK (1s+) goes to root folder (Books mode only).
  // In firmware-pick mode we keep navigation simple: short Back = up dir / cancel.
  if (mode == Mode::Books && browserState == BrowserState::Browsing &&
      mappedInput.wasReleased(MappedInputManager::Button::Back) && mappedInput.getHeldTime() >= GO_HOME_MS &&
      basepath != rootPath) {
    {
      // buildScreen() runs on the render task and reads basepath plus the
      // row caches rebuildRowItems() frees; mutate only under the render lock.
      RenderLock lock(*this);
      basepath = rootPath;
      loadFiles();
      nav.selected = 0;
      nav.top = 0;
    }
    requestUpdate();
    return true;
  }

  return false;
}

bool FileBrowserActivity::handleButtons() {
  if (copyActive || batchActive) return true;  // handleCustomInput owns input during a job
  if (multiSelect && mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, GO_HOME_MS)) {
    app.clearTapFlash();
    showMultiMenu();
    return true;
  }
  if (!UITheme::getInstance().hasMainTabs() && mode == Mode::Books && browserState == BrowserState::Browsing &&
      mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, GO_HOME_MS)) {
    app.clearTapFlash();
    if (multiCheckable(nav.selected)) {
      enterMultiSelect(nav.selected);
    } else {
      showEditMenu();
    }
    return true;
  }
  if (multiSelect && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    exitMultiSelect();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelected();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // Short press: go up one directory, or go home if at root
    if (mappedInput.getHeldTime() < GO_HOME_MS) {
      if (basepath != rootPath) {
        const std::string oldPath = basepath;

        {
          // buildScreen() runs on the render task and reads basepath plus the
          // row caches rebuildRowItems() frees; mutate only under the render lock.
          RenderLock lock(*this);
          basepath.replace(basepath.find_last_of('/'), std::string::npos, "");
          if (basepath.empty()) basepath = "/";
          loadFiles();

          const auto pos = oldPath.find_last_of('/');
          const std::string dirName = oldPath.substr(pos + 1) + "/";
          nav.selected = static_cast<int>(findEntry(dirName));
          nav.top = 0;
          nav.follow(listCount());
        }

        requestUpdate();
      } else if (browserState == BrowserState::ChoosingMoveDestination) {
        cancelMove();
      } else if (mode != Mode::Books) {
        ActivityResult res;
        res.isCancelled = true;
        setResult(std::move(res));
        finish();
      } else {
#ifdef SAMOS_LEGACY_PRODUCT
        // SamOS file browsing is a child of Storage. Finish the child instead
        // of replacing the entire activity stack with Home.
        finish();
#else
        onGoHome();
#endif
      }
    }
    return true;
  }

  return false;
}

std::string getFileName(std::string filename) {
  if (filename.back() == '/') {
    filename.pop_back();
    if (!UITheme::getInstance().getTheme().showsFileIcons()) {
      return "[" + filename + "]";
    }
    return filename;
  }
  const auto pos = filename.rfind('.');
  return filename.substr(0, pos);
}

std::string getFileExtension(const std::string& filename) {
  if (filename.back() == '/') {
    return "";
  }
  const auto pos = filename.rfind('.');
  return filename.substr(pos);
}

void FileBrowserActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect content = pageContentRect();
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(content.y), static_cast<int16_t>(renderer.getScreenWidth() - content.x - content.width),
      static_cast<int16_t>(renderer.getScreenHeight() - content.y - content.height), static_cast<int16_t>(content.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  if (copyActive) {
    drawCopyScreen(screen);
    return;
  }
  if (batchActive) {
    drawBatchScreen(screen);
    return;
  }

  // SamOS: obvious 清單/圖示 segmented toggle under the header (Books mode).
  // The active mode is filled; tapping either side flips the persisted
  // inxLibraryLayout preference (same one the library shelf reads).
  if (layoutToggleVisible()) {
    const fui::Rect band = screen.takeTop(52, static_cast<int16_t>(metrics.verticalSpacing));
    const int segW = 88;
    const int segH = 44;
    const int segY = band.y + (band.height - segH) / 2;
    const int segX = band.x + band.width - segW * 2 - metrics.contentSidePadding;
    const bool listMode = InxGridGeometry::layoutFrom(SETTINGS.inxLibraryLayout) == InxItemLayout::List;
    const char* labels[2] = {tr(STR_LAYOUT_LIST), tr(STR_LAYOUT_ICONS)};
    for (int i = 0; i < 2; ++i) {
      const Rect seg{segX + i * segW, segY, segW, segH};
      const bool active = (i == 0) == listMode;
      if (active) {
        renderer.fillRoundedRect(seg.x, seg.y, seg.width, seg.height, 8, Color::Black);
      } else {
        renderer.drawRoundedRect(seg.x, seg.y, seg.width, seg.height, 2, 8, true);
      }
      const int tw = renderer.getTextWidth(UI_10_FONT_ID, labels[i]);
      const int th = renderer.getLineHeight(UI_10_FONT_ID);
      renderer.drawText(UI_10_FONT_ID, seg.x + (seg.width - tw) / 2, seg.y + (seg.height - th) / 2, labels[i],
                        !active);
      screen.frame().hit(fui::Rect{static_cast<int16_t>(seg.x), static_cast<int16_t>(seg.y),
                                   static_cast<int16_t>(seg.width), static_cast<int16_t>(seg.height)},
                         ACTION_LAYOUT, static_cast<int16_t>(i), fui::InputTouch);
    }
    renderer.drawText(UI_10_FONT_ID, band.x + metrics.contentSidePadding,
                      band.y + (band.height - renderer.getLineHeight(UI_10_FONT_ID)) / 2, tr(STR_LAYOUT));
  }

  // SamOS file-operation toolbar: 新增資料夾 always (also in an empty
  // folder, where no row can be long-pressed), plus 貼上到此處 / 清除複製
  // and a "已複製：<name>" hint while the clipboard holds items. In
  // multi-select it becomes 已選 N 項 plus 新增資料夾 / 複製 / 移動 / 刪除 /
  // 全選 / 取消 (two rows of three, in that order).
  if (mode == Mode::Books && browserState == BrowserState::Browsing) {
    const bool hasClipboard = !clipboardItems.empty();
    const int pad = metrics.contentSidePadding;
    const int gap = 8;
    const int btnH = 44;
    struct ToolbarButton {
      const char* label;
      freeink::ui::ActionId action;
      int16_t value;
    };
    if (multiSelect) {
      const fui::Rect band = screen.takeTop(140, static_cast<int16_t>(metrics.verticalSpacing));
      char hint[64];
      snprintf(hint, sizeof(hint), tr(STR_SAM_MULTI_SELECTED), static_cast<unsigned>(multiCheckedCount()));
      renderer.drawText(SMALL_FONT_ID, band.x + pad, band.y + 2, hint);
      const ToolbarButton buttons[6] = {{tr(STR_NEW_FOLDER), ACTION_MULTI, 0},
                                        {tr(STR_COPY), ACTION_MULTI, 1},
                                        {tr(STR_MOVE), ACTION_MULTI, 2},
                                        {tr(STR_DELETE), ACTION_MULTI, 3},
                                        {tr(STR_SAM_MULTI_SELECT_ALL), ACTION_MULTI, 4},
                                        {tr(STR_CANCEL), ACTION_MULTI, 5}};
      const int avail = band.width - pad * 2;
      const int btnW = (avail - gap * 2) / 3;
      for (int i = 0; i < 6; ++i) {
        const Rect btn{band.x + pad + (i % 3) * (btnW + gap), band.y + 32 + (i / 3) * (btnH + gap), btnW, btnH};
        renderer.drawRoundedRect(btn.x, btn.y, btn.width, btn.height, 2, 8, true);
        const int tw = renderer.getTextWidth(UI_10_FONT_ID, buttons[i].label);
        const int th = renderer.getLineHeight(UI_10_FONT_ID);
        renderer.drawText(UI_10_FONT_ID, btn.x + (btn.width - tw) / 2, btn.y + (btn.height - th) / 2,
                          buttons[i].label);
        screen.frame().hit(fui::Rect{static_cast<int16_t>(btn.x), static_cast<int16_t>(btn.y),
                                     static_cast<int16_t>(btn.width), static_cast<int16_t>(btn.height)},
                           buttons[i].action, buttons[i].value, fui::InputTouch);
      }
    } else {
      const fui::Rect band = screen.takeTop(static_cast<int16_t>(hasClipboard ? 92 : 52),
                                            static_cast<int16_t>(metrics.verticalSpacing));
      if (hasClipboard) {
        std::string hintText;
        if (clipboardItems.size() == 1) {
          hintText = std::string(tr(STR_COPIED_PREFIX)) + clipboardItems.front().entry;
        } else {
          char buf[64];
          snprintf(buf, sizeof(buf), tr(STR_SAM_COPIED_COUNT), static_cast<unsigned>(clipboardItems.size()));
          hintText = buf;
        }
        const std::string hint = renderer.truncatedText(SMALL_FONT_ID, hintText.c_str(), band.width - pad * 2);
        renderer.drawText(SMALL_FONT_ID, band.x + pad, band.y + 2, hint.c_str());
      }
      const int btnY = band.y + band.height - btnH - 4;
      const int count = hasClipboard ? 3 : 1;
      const int avail = band.width - pad * 2;
      const int btnW = hasClipboard ? (avail - gap * (count - 1)) / count : std::min(avail, 200);
      const ToolbarButton buttons[3] = {{tr(STR_NEW_FOLDER), ACTION_NEW_FOLDER, 0},
                                        {tr(STR_PASTE_HERE), ACTION_PASTE, 0},
                                        {tr(STR_CLEAR_COPY), ACTION_CLEAR_CLIPBOARD, 0}};
      for (int i = 0; i < count; ++i) {
        const Rect btn{band.x + pad + i * (btnW + gap), btnY, btnW, btnH};
        renderer.drawRoundedRect(btn.x, btn.y, btn.width, btn.height, 2, 8, true);
        const int tw = renderer.getTextWidth(UI_10_FONT_ID, buttons[i].label);
        const int th = renderer.getLineHeight(UI_10_FONT_ID);
        renderer.drawText(UI_10_FONT_ID, btn.x + (btn.width - tw) / 2, btn.y + (btn.height - th) / 2,
                          buttons[i].label);
        screen.frame().hit(fui::Rect{static_cast<int16_t>(btn.x), static_cast<int16_t>(btn.y),
                                     static_cast<int16_t>(btn.width), static_cast<int16_t>(btn.height)},
                           buttons[i].action, buttons[i].value, fui::InputTouch);
      }
    }
  }

  // Full path band at the bottom: separator on top, left-truncated so the
  // deepest directory stays visible.
  {
    const int pathLineHeight = renderer.getLineHeight(SMALL_FONT_ID);
    const fui::Rect band = screen.takeBottom(static_cast<int16_t>(pathLineHeight + metrics.verticalSpacing));
    screen.target().fill(fui::Rect{band.x, band.y, band.width, 3}, fui::Paint::solid(fui::Color::Black));
    const int pathY =
        band.y + metrics.verticalSpacing / 2 + (band.height - metrics.verticalSpacing / 2 - pathLineHeight) / 2;
    const int pathMaxWidth = band.width - metrics.contentSidePadding * 2;
    const char* pathStr = basepath.c_str();
    const char* pathDisplay = pathStr;
    char leftTruncBuf[256];
    if (renderer.getTextWidth(SMALL_FONT_ID, pathStr) > pathMaxWidth) {
      const char ellipsis[] = "\xe2\x80\xa6";  // UTF-8 ellipsis (…)
      const int ellipsisWidth = renderer.getTextWidth(SMALL_FONT_ID, ellipsis);
      const int available = pathMaxWidth - ellipsisWidth;
      // Walk forward from the start until the suffix fits, skipping UTF-8 continuation bytes
      const char* p = pathStr;
      while (*p) {
        if (renderer.getTextWidth(SMALL_FONT_ID, p) <= available) break;
        ++p;
        while (*p && (static_cast<unsigned char>(*p) & 0xC0) == 0x80) ++p;
      }
      snprintf(leftTruncBuf, sizeof(leftTruncBuf), "%s%s", ellipsis, p);
      pathDisplay = leftTruncBuf;
    }
    renderer.drawText(SMALL_FONT_ID, band.x + metrics.contentSidePadding, pathY, pathDisplay);
  }

  if (files.empty()) {
    screen.centeredText(mode == Mode::PickFirmware ? tr(STR_NO_BIN_FILES) : tr(STR_NO_FILES_FOUND),
                        screen.theme().bodyText);
    return;
  }

  // rowNames/rowExtensions/rowItems are built once per loadFiles() call (see
  // rebuildRowItems()) and reused here. getFileName()'s folder-bracket format
  // depends on the theme, so a theme change picked up while this activity was
  // paused underneath another screen invalidates the cache before it's read.
  if (rowsUseFileIcons != UITheme::getInstance().getTheme().showsFileIcons()) {
    rebuildRowItems();
  }

  if (usesIconLayout()) {
    nav.visibleRows = InxGridGeometry::itemsPerPage;
    nav.drawnRows = InxGridGeometry::itemsPerPage;
    nav.top = InxGridGeometry::pageStart(nav.selected, listCount());
    drawIconGrid(screen, screen.body());
    return;
  }

  fui::ListProps props;
  props.rowProvider = &FileBrowserActivity::provideRow;
  props.rowProviderCtx = this;
  props.count = static_cast<uint16_t>(files.size());
  props.action = ACTION_ROW;
  // Tap opens/navigates; long-press prompts delete (physical buttons stay in loop()).
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  props.valueInset = 8;  // air between the extension and the row edge
  // Match the pre-FreeInkUI file-list size while keeping two-line wrapping for
  // long names.
  fui::TextStyle label = UITheme::getInstance().hasMainTabs() ? screen.theme().bodyText : screen.theme().smallText;
  label.maxLines = 2;
  props.labelText = label;
  // The trailing value here is just the short extension: skip the balanced
  // 60%-band wrap cap and let both name lines run the full width before it.
  props.balanceWrappedLabelWithValue = false;
  // Wrapped two-line names shrink how many rows fit a page, so the last row
  // of a page can end up in leftover space: draw it as a partial preview so
  // files past the fold are visibly present, not silently absent.
  props.partialTrailingRow = UITheme::getInstance().hasMainTabs();
  syncListViewport(screen, props);
  prewarmRowGlyphs(nav.top);
  screen.list(props);
}

void FileBrowserActivity::drawChrome() {
  const auto pageWidth = renderer.getScreenWidth();
  const auto& metrics = UITheme::getInstance().getMetrics();

  std::string folderName =
      batchActive ? std::string((batchKind == BatchKind::Move ? tr(STR_SAM_MOVING) : tr(STR_SAM_DELETING)))
      : copyActive                                            ? std::string(tr(STR_COPYING))
      : browserState == BrowserState::ChoosingMoveDestination ? std::string(tr(STR_MOVE))
      : mode == Mode::PickFirmware                          ? std::string(tr(STR_SELECT_FIRMWARE_FILE))
      : mode == Mode::PickPng                               ? std::string(tr(STR_CUSTOM_IMAGE))
      : mode == Mode::PickWallpaper
          ? std::string(tr(STR_SAM_SELECT_WALLPAPER))
          : ((basepath == "/") ? std::string(tr(STR_SD_CARD)) : basepath.substr(basepath.rfind('/') + 1));
  // Header via GUI.drawHeader (already FreeInkUI-themed) for the battery
  // indicator; the rest of the screen renders through the app.
  drawPageHeader(Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, folderName.c_str());
}

void FileBrowserActivity::drawFooter() {
  if (copyActive || batchActive) {
    const auto labels = mainTabButtonLabels(tr(STR_CANCEL), "", true);
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    return;
  }
  const char* backLabel =
      browserState == BrowserState::ChoosingMoveDestination
          ? tr(STR_BACK)
          : ((basepath == rootPath) ? (mode != Mode::Books ? tr(STR_BACK) : tr(STR_HOME)) : tr(STR_BACK));
  // In PickFirmware mode, Confirm on a .bin returns the path to the caller (not "open"); show
  // STR_SELECT instead. Directories in the same picker still descend, so keep STR_OPEN there.
  const bool selectingFile = mode != Mode::Books && !files.empty() && nav.selected >= 0 && nav.selected < listCount() &&
                             files[nav.selected].back() != '/';
  const bool movingHere = browserState == BrowserState::ChoosingMoveDestination && !files.empty() &&
                          nav.selected >= 0 && nav.selected < listCount() && files[nav.selected] == MOVE_HERE_ENTRY;
  const char* confirmLabel = files.empty() ? ""
                             : multiSelect ? tr(STR_SELECT)
                             : (movingHere ? tr(STR_MOVE_HERE) : (selectingFile ? tr(STR_SELECT) : tr(STR_OPEN)));
  const auto labels = mainTabButtonLabels(backLabel, confirmLabel, !files.empty());
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void FileBrowserActivity::render(RenderLock&& lock) {
  if (editPopup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

size_t FileBrowserActivity::findEntry(const std::string& name) const {
  const auto found = std::find(files.begin(), files.end(), name);
  return found == files.end() ? 0 : static_cast<size_t>(found - files.begin());
}

void formatFileName(const std::string& filename, char* buffer, const size_t bufferSize) {
  if (filename.empty()) {
    buffer[0] = '\0';
    return;
  }
  const bool isDirectory = filename.back() == '/';
  const size_t dot = isDirectory ? filename.size() - 1 : filename.rfind('.');
  const int length = static_cast<int>(dot == std::string::npos ? filename.size() : dot);
  const char* format = isDirectory && !UITheme::getInstance().getTheme().showsFileIcons() ? "[%.*s]" : "%.*s";
  snprintf(buffer, bufferSize, format, length, filename.c_str());
  // Compose only the display copy; filesystem lookup needs the raw entry bytes.
  utf8ComposeNfcInPlace(buffer);
}

void formatFileExtension(const std::string& filename, char* buffer, const size_t bufferSize) {
  buffer[0] = '\0';
  if (filename.empty() || filename.back() == '/') return;
  if (const char* extension = strrchr(filename.c_str(), '.')) snprintf(buffer, bufferSize, "%s", extension);
}

void FileBrowserActivity::provideRow(void* ctx, const uint16_t index, fui::ListItem& item) {
  auto* self = static_cast<FileBrowserActivity*>(ctx);
  if (index >= self->files.size()) return;
  const std::string& entry = self->files[index];
  if (entry == MOVE_HERE_ENTRY) {
    item.label = tr(STR_MOVE_HERE);
    item.actionValue = static_cast<int16_t>(index);
    return;
  }
  formatFileName(entry, self->rowNameBuf, sizeof(self->rowNameBuf));
  if (self->multiSelect) {
    // "[x] name" / "[ ] name": ASCII checkbox, no glyph-coverage risk.
    const char* box = self->isMultiChecked(index) ? "[x] " : "[ ] ";
    const size_t nameLen = strlen(self->rowNameBuf);
    const size_t shift = std::min<size_t>(4, sizeof(self->rowNameBuf) - 1 - std::min(nameLen, sizeof(self->rowNameBuf) - 5));
    memmove(self->rowNameBuf + shift, self->rowNameBuf, std::min(nameLen, sizeof(self->rowNameBuf) - 1 - shift));
    memcpy(self->rowNameBuf, box, shift);
    self->rowNameBuf[std::min(nameLen + shift, sizeof(self->rowNameBuf) - 1)] = '\0';
  }
  item.label = self->rowNameBuf;
  formatEntryValue(entry, index < self->fileSizes.size() ? self->fileSizes[index] : 0, self->rowExtBuf,
                   sizeof(self->rowExtBuf));
  if (self->rowExtBuf[0] != '\0') {
    item.value = self->rowExtBuf;
  }
  item.icon = listIconFor(UITheme::getFileIcon(entry));
  item.actionValue = static_cast<int16_t>(index);
}

void FileBrowserActivity::prewarmRowGlyphs(const int start) {
  const int total = static_cast<int>(files.size());
  int clamped = start;
  if (clamped > total - PREWARM_WINDOW) clamped = total - PREWARM_WINDOW;
  if (clamped < 0) clamped = 0;
  if (clamped == prewarmedStart) return;
  prewarmedStart = clamped;
  const int count = total - clamped < PREWARM_WINDOW ? total - clamped : PREWARM_WINDOW;

  struct PrewarmCtx {
    FileBrowserActivity* self;
    int first;
    int count;
  } prewarmCtx{this, clamped, count};
  renderer.prewarmFallbackText(
      uiScaleSpec().smallFontId,
      [](const void* ctx, uint32_t i) -> const char* {
        auto* c = const_cast<PrewarmCtx*>(static_cast<const PrewarmCtx*>(ctx));
        if (i < static_cast<uint32_t>(c->count)) {
          formatFileName(c->self->files[c->first + i], c->self->rowNameBuf, sizeof(c->self->rowNameBuf));
          return c->self->rowNameBuf;
        }
        return c->self->basepath.c_str();
      },
      &prewarmCtx, static_cast<uint32_t>(count) + 1);
}
