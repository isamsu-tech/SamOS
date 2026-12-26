#include "LibraryListActivity.h"

#include <FreeInkUIIcon.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryText.h>
#include <Logging.h>
#include <Memory.h>
#include <Utf8.h>

#include <algorithm>
#include <cctype>
#include <cstdio>

#include "CrossPointSettings.h"
#include "InxItemLayout.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "activities/home/FileBrowserActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "components/icons/headerIcons.h"
#include "components/icons/listIcons.h"
#include "components/icons/search32.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include <Bitmap.h>
#include <FsHelpers.h>

#include "ReadingStatsStore.h"
#include "components/SamPageUi.h"
#include "components/controls/button.h"
#include "util/BookCoverLoader.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "activities/home/SamStorageActivity.h"
#endif
#endif

namespace fui = freeink::ui;

namespace {
constexpr int SIDE_PADDING = 12;
constexpr unsigned long LONG_PRESS_MS = 1000;

constexpr int RECENT_TAB = 0;
constexpr int TITLE_TAB = 1;
constexpr int AUTHOR_TAB = 2;
constexpr int TAB_SLOTS = AUTHOR_TAB + 1;

constexpr bool isDescending(const library::SortOrder order) {
  return order == library::SortOrder::RecentDesc || order == library::SortOrder::TitleDesc ||
         order == library::SortOrder::AuthorDesc;
}

constexpr bool isRecentSort(const library::SortOrder order) {
  return order == library::SortOrder::RecentAsc || order == library::SortOrder::RecentDesc;
}

constexpr bool isAuthorSort(const library::SortOrder order) {
  return order == library::SortOrder::AuthorAsc || order == library::SortOrder::AuthorDesc;
}

constexpr library::SortOrder orderForTab(const int tab, const uint8_t descendingTabs) {
  const bool descending = (descendingTabs & (1u << tab)) != 0;
  if (tab == TITLE_TAB) return descending ? library::SortOrder::TitleDesc : library::SortOrder::TitleAsc;
  if (tab == AUTHOR_TAB) return descending ? library::SortOrder::AuthorDesc : library::SortOrder::AuthorAsc;
  return descending ? library::SortOrder::RecentDesc : library::SortOrder::RecentAsc;
}

bool booksFolderExists() {
  HalFile dir = Storage.open(library::LIBRARY_BOOKS_ROOT);
  const bool ok = dir && dir.isDirectory();
  if (dir) dir.close();
  return ok;
}

// Case-insensitive "/books/" prefix (FAT): recents recorded with a
// differently-cased folder still count as inside the shelf's root.
bool pathInBooksFolder(const std::string& path) {
  constexpr char prefix[] = "/books/";
  if (path.size() <= sizeof(prefix) - 1) return false;
  for (size_t i = 0; i < sizeof(prefix) - 1; i++) {
    if (tolower(static_cast<unsigned char>(path[i])) != prefix[i]) return false;
  }
  return true;
}

const char* tabLabelFor(const int tab) {
  if (tab == TITLE_TAB) return tr(STR_LIBRARY_TAB_TITLE);
  if (tab == AUTHOR_TAB) return tr(STR_LIBRARY_TAB_AUTHOR);
  return tr(STR_LIBRARY_TAB_RECENT);
}

#ifdef SAMOS_LEGACY_PRODUCT
// Format badges for list rows: the book type as one letter in a rounded
// frame (E=EPUB, T=TXT, M=MD, X=XTC), replacing both the generic file icon
// and the "EPUB -" text the value column used to carry, so the title gets
// that width back. 32x32 Mask1 (bit 0 = draw), same convention as the
// generated list icons; the frame is x/y 3..28, radius 6, 2 px stroke.
static const uint8_t kFormatBadgeEBits[] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01, 0xFF,
    0xFC, 0x00, 0x00, 0x3F, 0xF8, 0x7F, 0xFE, 0x1F, 0xF1, 0xFF, 0xFF, 0x8F, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xE7, 0xFF, 0xFF, 0xE7, 0xE7, 0xE0, 0x07, 0xE7, 0xE7, 0xE0, 0x07, 0xE7,
    0xE7, 0xE7, 0xFF, 0xE7, 0xE7, 0xE7, 0xFF, 0xE7, 0xE7, 0xE7, 0xFF, 0xE7, 0xE7, 0xE0, 0x1F, 0xE7,
    0xE7, 0xE0, 0x1F, 0xE7, 0xE7, 0xE7, 0xFF, 0xE7, 0xE7, 0xE7, 0xFF, 0xE7, 0xE7, 0xE7, 0xFF, 0xE7,
    0xE7, 0xE0, 0x07, 0xE7, 0xE7, 0xE0, 0x07, 0xE7, 0xE7, 0xFF, 0xFF, 0xE7, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xF1, 0xFF, 0xFF, 0x8F, 0xF8, 0x7F, 0xFE, 0x1F, 0xFC, 0x00, 0x00, 0x3F,
    0xFF, 0x80, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
static const uint8_t kFormatBadgeTBits[] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01, 0xFF,
    0xFC, 0x00, 0x00, 0x3F, 0xF8, 0x7F, 0xFE, 0x1F, 0xF1, 0xFF, 0xFF, 0x8F, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xE7, 0xFF, 0xFF, 0xE7, 0xE7, 0xE0, 0x07, 0xE7, 0xE7, 0xE0, 0x07, 0xE7,
    0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFE, 0x7F, 0xE7,
    0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFE, 0x7F, 0xE7,
    0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFE, 0x7F, 0xE7, 0xE7, 0xFF, 0xFF, 0xE7, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xF1, 0xFF, 0xFF, 0x8F, 0xF8, 0x7F, 0xFE, 0x1F, 0xFC, 0x00, 0x00, 0x3F,
    0xFF, 0x80, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
static const uint8_t kFormatBadgeMBits[] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01, 0xFF,
    0xFC, 0x00, 0x00, 0x3F, 0xF8, 0x7F, 0xFE, 0x1F, 0xF1, 0xFF, 0xFF, 0x8F, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xE7, 0xFF, 0xFF, 0xE7, 0xE7, 0xCF, 0xF3, 0xE7, 0xE7, 0xC7, 0xE3, 0xE7,
    0xE7, 0xC3, 0xC3, 0xE7, 0xE7, 0xC1, 0xC3, 0xE7, 0xE7, 0xC8, 0x03, 0xE7, 0xE7, 0xCC, 0x13, 0xE7,
    0xE7, 0xCE, 0x33, 0xE7, 0xE7, 0xCF, 0xF3, 0xE7, 0xE7, 0xCF, 0xF3, 0xE7, 0xE7, 0xCF, 0xF3, 0xE7,
    0xE7, 0xCF, 0xF3, 0xE7, 0xE7, 0xCF, 0xF3, 0xE7, 0xE7, 0xFF, 0xFF, 0xE7, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xF1, 0xFF, 0xFF, 0x8F, 0xF8, 0x7F, 0xFE, 0x1F, 0xFC, 0x00, 0x00, 0x3F,
    0xFF, 0x80, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
static const uint8_t kFormatBadgeXBits[] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x01, 0xFF,
    0xFC, 0x00, 0x00, 0x3F, 0xF8, 0x7F, 0xFE, 0x1F, 0xF1, 0xFF, 0xFF, 0x8F, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xE7, 0xFF, 0xFF, 0xE7, 0xE7, 0xE7, 0xE7, 0xE7, 0xE7, 0xE3, 0xC7, 0xE7,
    0xE7, 0xF1, 0x8F, 0xE7, 0xE7, 0xF1, 0x8F, 0xE7, 0xE7, 0xF8, 0x1F, 0xE7, 0xE7, 0xFC, 0x3F, 0xE7,
    0xE7, 0xFC, 0x3F, 0xE7, 0xE7, 0xF8, 0x1F, 0xE7, 0xE7, 0xF1, 0x8F, 0xE7, 0xE7, 0xF1, 0x8F, 0xE7,
    0xE7, 0xE3, 0xC7, 0xE7, 0xE7, 0xE7, 0xE7, 0xE7, 0xE7, 0xFF, 0xFF, 0xE7, 0xF3, 0xFF, 0xFF, 0xCF,
    0xF3, 0xFF, 0xFF, 0xCF, 0xF1, 0xFF, 0xFF, 0x8F, 0xF8, 0x7F, 0xFE, 0x1F, 0xFC, 0x00, 0x00, 0x3F,
    0xFF, 0x80, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
};
fui::BitmapRef formatBadgeFor(const std::string& path) {
  const uint8_t* bits = FsHelpers::hasEpubExtension(path)       ? kFormatBadgeEBits
                        : FsHelpers::hasTxtExtension(path)      ? kFormatBadgeTBits
                        : FsHelpers::hasMarkdownExtension(path) ? kFormatBadgeMBits
                        : FsHelpers::hasXtcExtension(path)      ? kFormatBadgeXBits
                                                                : nullptr;
  if (!bits) return {};
  return fui::BitmapRef{bits, 32, 32, fui::BitmapFormat::Mask1};
}
#endif

}  // namespace

LibraryListActivity::LibraryListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiTabListActivity("Library", renderer, mappedInput, true) {
  // Three short tab labels: a full-slot pill would stretch across a third of
  // the screen, so cap it at the label plus padding (slots stay put).
  tabPillMaxPad = 16;
}

void LibraryListActivity::onEnter() {
  // One lock across the base lifecycle AND the data phase: the base onEnter
  // schedules a paint, and the render task must not read the index or the
  // filter before they are in place. The rebuild also needs the lock: the
  // render task's SD-loaded fonts read glyph data at draw time, and the walk
  // needs the card to itself.
  RenderLock lock(*this);
  UiTabListActivity::onEnter();
  app.on(ACTION_SEARCH, &LibraryListActivity::searchActionTrampoline, this);
#ifndef SAMOS_LEGACY_PRODUCT
  // The product reaches rebuild through More. Keep its six-handler budget:
  // row, sort tab, search, back, reading filter and shelf options.
  app.on(ACTION_REBUILD, &LibraryListActivity::rebuildActionTrampoline, this);
#endif
  app.on(ACTION_BACK, &LibraryListActivity::backActionTrampoline, this);
#ifdef SAMOS_LEGACY_PRODUCT
  app.on(
      ACTION_READING_FILTER,
      [](const fui::ActionEvent& event, void* user) {
        auto& self = *static_cast<LibraryListActivity*>(user);
        if (event.value < 0 || event.value > 2) return;
        RenderLock lock(self);
        self.readingFilter = event.value;
        self.applyFilter();
        self.activeNav().reset();
        self.app.clearTapFlash();
        self.requestUpdate();
      },
      this);
  app.on(
      ACTION_SHELF_OPTIONS,
      [](const fui::ActionEvent& event, void* user) {
        auto& self = *static_cast<LibraryListActivity*>(user);
        // SamOS multi-select toolbar rides this action (handler budget is
        // full): values 2..7 = 新增資料夾/複製/移動/刪除/全選/取消.
        if (event.value >= 2 && event.value <= 7) {
          self.app.clearTapFlash();
          self.executeMultiAction(event.value - 2);
          return;
        }
        RenderLock lock(self);
        self.app.clearTapFlash();
        // SamOS: value 1 is the 清單/圖示 layout toggle (the six-handler
        // budget leaves no room for a dedicated action). Persisted via the
        // shared inxLibraryLayout preference; selection survives the flip.
        if (event.value == 1) {
          const bool toList = InxGridGeometry::layoutFrom(SETTINGS.inxLibraryLayout) != InxItemLayout::List;
          SETTINGS.inxLibraryLayout = static_cast<uint8_t>(toList ? InxItemLayout::List : InxItemLayout::Icons);
          SETTINGS.saveToFile();
          self.shelfStart = -1;
          self.activeNav().reset(self.activeNav().selected);
          self.requestUpdate();
          return;
        }
        static constexpr StrId options[] = {StrId::STR_SAM_SORT_RECENT_DESC, StrId::STR_SAM_SORT_RECENT_ASC,
                                            StrId::STR_SAM_SORT_TITLE_ASC,   StrId::STR_SAM_SORT_TITLE_DESC,
                                            StrId::STR_SAM_SORT_AUTHOR_ASC,  StrId::STR_SAM_SORT_AUTHOR_DESC,
                                            StrId::STR_LIBRARY_REBUILD};
        const int selected =
            self.activeTabIndex * 2 + (isDescending(self.sortOrder) == (self.activeTabIndex == RECENT_TAB) ? 0 : 1);
        self.optionPopup.show(StrId::STR_SAM_LIBRARY_TOOLS, options, std::size(options), selected,
                              [&self](int choice) {
                                if (choice == 6) {
                                  self.promptRebuildIndex();
                                  return;
                                }
                                if (choice < 0 || choice >= 6 || self.degraded) return;
                                const int tab = choice / 2;
                                const bool descending = tab == RECENT_TAB ? choice % 2 == 0 : choice % 2 != 0;
                                if (descending)
                                  self.descendingTabs |= static_cast<uint8_t>(1u << tab);
                                else
                                  self.descendingTabs &= static_cast<uint8_t>(~(1u << tab));
                                self.selectTab(tab, false);
                              });
        self.requestUpdate();
      },
      this);
#endif

  // Recent is backed by the resident store. Prune before opening the index so
  // its persistence write never overlaps the long-lived index reader.
  if (RECENT_BOOKS.pruneMissing()) RECENT_BOOKS.saveToFile();

  // Cache-first: a valid index in the current metadata mode paints at once,
  // even when marked dirty or possibly stale from a computer-side copy; the
  // incremental refresh is deferred to loop() (runPendingRefresh). Only a
  // missing/invalid/wrong-mode index still blocks here, as before.
  const bool readMetadata = SETTINGS.libraryUseMetadata != 0;
  const bool cacheUsable = index.open(library::libraryIndexPath()) && index.header().metadataEnabled == readMetadata;
  pendingRefresh = cacheUsable && library::libraryIndexVerifyDue();
  enteredMs = millis();
  if (!cacheUsable) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    rebuildIndex();
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot open library index");
  }
  degraded = index.isOpen() && index.ranksDegraded();
  if (index.isOpen() && index.dedupDegraded()) {
    LOG_ERR("LIB", "index was built without duplicate detection");
  }
  resolvePinned();
  booksFolderMissing = !booksFolderExists();

  // Entered while Confirm was still held (typical when launched from the home
  // menu): ignore its release, or we would open whatever sits at row 0.
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  requestUpdate(true);
}

void LibraryListActivity::onExit() {
  pendingRefresh = false;
  index.close();
  Activity::onExit();
}

void LibraryListActivity::loop() {
  // Let the cached shelf paint (and any held-button release settle) before
  // the verify walk takes the card; 400 ms is past the first frame on e-ink.
  if (pendingRefresh && millis() - enteredMs > 400) runPendingRefresh();
  UiTabListActivity::loop();
}

void LibraryListActivity::runPendingRefresh() {
  pendingRefresh = false;
  RenderLock lock(*this);
  // The refresh opens its own index reader and walks the card; the render
  // task must not read our handle around it (same discipline as rebuild).
  index.close();
  library::BuildStats stats;
  bool changed = false;
  const bool ok = library::refreshLibraryIndex(
      library::LIBRARY_BOOKS_ROOT, stats, SETTINGS.libraryUseMetadata != 0, changed,
      [](void* ctx) {
        auto& self = *static_cast<LibraryListActivity*>(ctx);
        GUI.drawPopup(self.renderer, tr(STR_LIBRARY_REBUILDING));
      },
      this);
  if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index after refresh");
  if (!ok) {
    LOG_ERR("LIB", "deferred index refresh failed; keeping previous index");
    return;
  }
  degraded = index.isOpen() && index.ranksDegraded();
  if (changed) {
    LOG_INF("LIB", "deferred refresh: %u unchanged, %u added, %u renamed, %u removed, %u parsed",
            static_cast<unsigned>(stats.unchanged), static_cast<unsigned>(stats.added),
            static_cast<unsigned>(stats.renamed), static_cast<unsigned>(stats.removed),
            static_cast<unsigned>(stats.parsed));
    resetAfterRebuild();
    requestUpdate(true);
  }
}

bool LibraryListActivity::rebuildIndex() {
  library::BuildStats stats;
  const bool ok = library::buildLibraryIndex(library::LIBRARY_BOOKS_ROOT, stats, SETTINGS.libraryUseMetadata != 0);
  if (!ok) {
    LOG_ERR("LIB", "index build failed");
    return false;
  }
  LOG_INF("LIB", "reconciled: %u unchanged, %u added, %u renamed, %u removed, %u enriched (%u dup, %u unreadable)",
          static_cast<unsigned>(stats.unchanged), static_cast<unsigned>(stats.added),
          static_cast<unsigned>(stats.renamed), static_cast<unsigned>(stats.removed),
          static_cast<unsigned>(stats.enriched), static_cast<unsigned>(stats.duplicatesDropped),
          static_cast<unsigned>(stats.unreadableSkipped));
  if (stats.dedupDegraded) LOG_ERR("LIB", "rebuild completed without duplicate detection");
  return true;
}

void LibraryListActivity::swallowHeldReleases() {
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  lockNextBackRelease = mappedInput.isPressed(MappedInputManager::Button::Back);
}

int LibraryListActivity::selectedEntry() const {
  const int entry = ringPos() - 1;
  return entry < 0 ? 0 : entry;
}

// The pinned overlay applies only to the shelf that reads as "what am I up
// to": the unfiltered Recent sort, newest first. A search result is a flat
// list the reader narrowed down on purpose, and the ascending toggle asks for
// oldest-first, which pinned fresh reads would contradict.
int LibraryListActivity::pinnedCount() const {
#ifdef SAMOS_LEGACY_PRODUCT
  if (readingFilter != 0) return 0;
#endif
  if (activeTabIndex != RECENT_TAB || !query.empty() || !isDescending(sortOrder)) return 0;
  return pinnedTotal;
}

void LibraryListActivity::resolvePinned() {
#ifdef SAMOS_LEGACY_PRODUCT
  shelfStart = -1;
#endif
  const auto& books = RECENT_BOOKS.getBooks();
  // The shelf lists /books only, pinned recents included: a book opened
  // from elsewhere on the card does not reappear here through the overlay.
  pinnedTotal = 0;
  for (size_t i = 0; i < books.size() && pinnedTotal < RecentBooksStore::MAX_RECENT_BOOKS; i++) {
    if (!pathInBooksFolder(books[i].path)) continue;
    pinnedStoreIndex[pinnedTotal++] = static_cast<uint8_t>(i);
  }
  for (int i = 0; i < pinnedTotal; i++) pinnedAscRows[i] = 0xFFFF;
  if (pinnedTotal > 0 && index.isOpen()) {
    library::BookIdentity identities[RecentBooksStore::MAX_RECENT_BOOKS];
    for (int i = 0; i < pinnedTotal; i++) {
      const std::string& path = books[pinnedStoreIndex[i]].path;
      identities[i].pathHash = library::clixPathHash(path.data(), path.size());
      // Size is only a lookup prefilter; 0 (stat failed, e.g. the index handle
      // is the card's one open reader) falls back to hash-only matching.
      identities[i].fileSize = 0;
      HalFile file;
      if (Storage.openFileForRead("LIB", path.c_str(), file)) {
        identities[i].fileSize = static_cast<uint32_t>(file.fileSize());
      }
    }
    if (!index.recentRowsFor(identities, pinnedTotal, pinnedAscRows)) {
      // Without the match the overlay would duplicate every pinned book that is
      // also in the index; better to drop the pins than to show doubles.
      LOG_ERR("LIB", "recent-book lookup failed; overlay disabled");
      pinnedTotal = 0;
    }
  }
  refreshOverlap();
}

void LibraryListActivity::refreshOverlap() {
  overlapCount = 0;
  const int total = static_cast<int>(index.bookCount());
  for (int i = 0; i < pinnedTotal; i++) {
    if (pinnedAscRows[i] == 0xFFFF || pinnedAscRows[i] >= total) continue;
    const uint16_t row =
        isDescending(sortOrder) ? static_cast<uint16_t>(total - 1 - pinnedAscRows[i]) : pinnedAscRows[i];
    overlapRows[overlapCount++] = row;
  }
  std::sort(overlapRows, overlapRows + overlapCount);
}

void LibraryListActivity::openSelectedBook() {
  std::string path;
  if (selectedEntry() < pinnedCount()) {
    const auto& books = RECENT_BOOKS.getBooks();
    if (selectedEntry() >= pinnedTotal) return;
    path = books[pinnedStoreIndex[selectedEntry()]].path;
  } else {
    if (!index.isOpen()) return;
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(selectedEntry())));
    if (ordinal == 0xFFFF) return;

    library::ClixRecord record{};
    if (!index.readRecord(ordinal, record) || !index.readPath(record, path)) {
      LOG_ERR("LIB", "cannot resolve path for row %d", selectedEntry());
      return;
    }
  }
  openBookByPath(path);
}

// Shared by row activation and the options menu: the reader screen this opens
// has its own surfaces; a lingering tap flash would gray an unrelated element
// there. The index handle is released first — on hardware only one reader can
// hold a file open at a time, and the reader is about to open files of its own.
void LibraryListActivity::openBookByPath(const std::string& path) {
  app.clearTapFlash();
  index.close();
  onSelectBook(path);
}

void LibraryListActivity::activateIndex(const int index) {
  if (multiSelect) {
    toggleMultiChecked(index);
  } else if (groupsCollapsed) {
    expandGroup(index);
  } else {
    openSelectedBook();
  }
}

// Row long-press prompts delete wherever grouping does not own the gesture:
// an active search is already a flat list the reader narrowed down on purpose
// ("find it, hold it, delete it"). Unfiltered Title/Author lists keep
// collapse-to-groups. The Recent shelf always opens the row options menu.
bool LibraryListActivity::deleteEligible() const { return !groupsCollapsed && (!query.empty() || !groupable()); }

void LibraryListActivity::onRowLongPress(const int index) {
  // SamOS: long-press enters multi-select (or toggles while it is on). The
  // old Recent row menu's delete/rebuild live on the multi toolbar / 更多;
  // remove-from-recents remains on the physical Confirm hold below.
  if (multiSelect) {
    toggleMultiChecked(index);
  } else if (!groupsCollapsed && index >= 0 && index < bookRowCount()) {
    enterMultiSelect(index);
  } else if (isRecentSort(sortOrder)) {
    showRecentBookOptions(index);
  } else if (deleteEligible()) {
    promptDeleteBook(index);
  } else if (!groupsCollapsed && groupable()) {
    collapseGroups(index);
  } else {
    activateIndex(index);
  }
}

// Recent-shelf long-press menu (button hold and touch long-press). The first
// rows may come from RecentBooksStore; the rest are index rows sorted by
// modification time. Only store rows can be removed from recents.
void LibraryListActivity::showRecentBookOptions(const int entry) {
  if (entry < 0 || entry >= listCount()) return;

  std::string path;
  std::string title;
  const bool isStoreRow = entry < pinnedCount();
  if (isStoreRow) {
    const auto& books = RECENT_BOOKS.getBooks();
    if (entry >= pinnedTotal) return;
    path = books[pinnedStoreIndex[entry]].path;
    title = books[pinnedStoreIndex[entry]].title;
  } else {
    if (!index.isOpen()) return;
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
    library::ClixRecord record{};
    std::string author;
    if (ordinal == 0xFFFF || !index.readRecord(ordinal, record) || !index.readPath(record, path) ||
        !rowTextFor(entry, title, author)) {
      LOG_ERR("LIB", "cannot resolve Recent row %d", entry);
      return;
    }
  }

  const char* STORE_OPTIONS[] = {tr(STR_OPEN), tr(STR_REMOVE_FROM_RECENTS), tr(STR_DELETE), tr(STR_LIBRARY_REBUILD)};
  const char* INDEX_OPTIONS[] = {tr(STR_OPEN), tr(STR_DELETE), tr(STR_LIBRARY_REBUILD)};
  app.clearTapFlash();
  optionPopup.show(tr(STR_LIBRARY), title.c_str(), isStoreRow ? STORE_OPTIONS : INDEX_OPTIONS, isStoreRow ? 4 : 3, 0,
                   [this, path, title, isStoreRow](const int choice) {
                     swallowHeldReleases();
                     switch (choice) {
                       case 0:
                         openBookByPath(path);
                         break;
                       case 1:
                         if (isStoreRow) {
                           promptRemoveRecentBook(path, title);
                         } else {
                           promptDeleteBookByPath(path, title);
                         }
                         break;
                       case 2:
                         if (isStoreRow)
                           promptDeleteBookByPath(path, title);
                         else
                           promptRebuildIndex();
                         break;
                       case 3:
                         if (isStoreRow) promptRebuildIndex();
                         break;
                       default:
                         break;
                     }
                   });
  requestUpdate();
}

// Manual index refresh, same card discipline as the onEnter rebuild: the walk
// wants the card to itself, and the render task must not read the index (or
// the filter) around it.
void LibraryListActivity::promptRebuildIndex() {
  RenderLock lock(*this);
  GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
  index.close();
  rebuildIndex();
  if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot open library index");
  resetAfterRebuild();
  requestUpdate(true);
}

void LibraryListActivity::resetAfterRebuild() {
  booksFolderMissing = !booksFolderExists();
  // Sort positions, group starts, and pinned rows all point into the old order.
#ifdef SAMOS_LEGACY_PRODUCT
  shelfStart = -1;  // materialized shelf window also describes the old index
#endif
  applyFilter();
  resolvePinned();
  auto& nav = activeNav();
  const int count = listCount();
  if (count == 0) {
    nav.selected = 0;
  } else if (nav.selected > count) {
    nav.selected = count;
  }
  nav.followOnBuild = true;
}

void LibraryListActivity::promptRemoveRecentBook(const std::string& path, const std::string& title) {
  const bool reopenIndex = index.isOpen();
  index.close();
  auto confirmation =
      makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_REMOVE_FROM_RECENTS), title);
  if (!confirmation) {
    LOG_ERR("LIB", "OOM: recent removal confirmation");
    if (reopenIndex && !index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    return;
  }

  startActivityForResult(std::move(confirmation), [this, path, reopenIndex](const ActivityResult& result) {
    swallowHeldReleases();
    if (reopenIndex && !index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    if (!result.isCancelled && RECENT_BOOKS.removeByPath(path)) {
      resolvePinned();
      closeRouting();
      auto& nav = activeNav();
      const int count = listCount();
      if (count == 0) {
        nav.selected = 0;
      } else if (nav.selected > count) {
        nav.selected = count;
      }
      nav.followOnBuild = true;
    }
  });
}

void LibraryListActivity::promptDeleteBook(const int entry) {
  if (!index.isOpen() || entry < 0 || entry >= bookRowCount()) return;
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  if (ordinal == 0xFFFF) return;

  std::string path;
  library::ClixRecord record{};
  if (!index.readRecord(ordinal, record) || !index.readPath(record, path)) {
    LOG_ERR("LIB", "cannot resolve path for row %d", entry);
    return;
  }
  std::string title;
  std::string author;
  rowTextFor(entry, title, author);
  promptDeleteBookByPath(path, title);
}

void LibraryListActivity::promptDeleteBookByPath(const std::string& path, const std::string& title) {
  // The dialog and the delete both want the card; reopen when we resume.
  index.close();
  auto confirmation = makeUniqueNoThrow<ConfirmationActivity>(
      renderer, mappedInput, tr(STR_DELETE) + std::string("? "), title, ConfirmationActivity::BodyPlacement::Page,
      /*confirmOnly=*/true);  // v3.12: one confirmation, no 取消 option
  if (!confirmation) {
    LOG_ERR("LIB", "OOM: delete confirmation");
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    return;
  }

  startActivityForResult(std::move(confirmation), [this, path](const ActivityResult& result) {
    swallowHeldReleases();
    {
      // Same lock rationale as onEnter: the walk wants the card to itself, and
      // the render task must not read the index (or the filter) around the
      // rebuild.
      RenderLock lock(*this);
      if (!result.isCancelled) {
        LOG_DBG("LIB", "deleting %s", path.c_str());
        clearBookCache(path);
        if (!Storage.remove(path.c_str())) LOG_ERR("LIB", "cannot delete %s", path.c_str());
#ifdef SAMOS_LEGACY_PRODUCT
        SamStorageActivity::invalidateScan();
#endif
        if (RECENT_BOOKS.removeByPath(path)) RECENT_BOOKS.saveToFile();
        GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
        rebuildIndex();
      }
      if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
      if (!result.isCancelled) {
        resetAfterRebuild();
      }
    }
    if (!result.isCancelled) {
      closeRouting();
      requestUpdate(true);
    }
  });
}

// --- SamOS multi-select -----------------------------------------------------

namespace {
// Checked-path cap: each entry pins a heap string, and a shelf can hold
// thousands of books. 512 covers realistic batch work; 全選 stops there and
// says so instead of growing into abort() under heap pressure.
constexpr size_t MULTI_MAX_CHECKED = 512;
}  // namespace

bool LibraryListActivity::isMultiChecked(const std::string& path) const {
  return multiSelect && std::find(multiPaths.begin(), multiPaths.end(), path) != multiPaths.end();
}

void LibraryListActivity::enterMultiSelect(const int entry) {
  if (deleteActive || groupsCollapsed || entry < 0 || entry >= bookRowCount()) return;
  std::string path;
  if (!entryPath(entry, path) || path.empty()) return;
  {
    RenderLock lock(*this);  // row/shelf builders read the checks on the render task
    multiSelect = true;
    multiPaths.clear();
    multiPaths.push_back(std::move(path));
  }
#ifdef SAMOS_LEGACY_PRODUCT
  shelfStart = -1;  // cover labels gain their checkbox prefix
#endif
  app.clearTapFlash();
  requestUpdate(true);
}

void LibraryListActivity::exitMultiSelect() {
  {
    RenderLock lock(*this);
    multiSelect = false;
    multiPaths.clear();
  }
#ifdef SAMOS_LEGACY_PRODUCT
  shelfStart = -1;
#endif
  app.clearTapFlash();
  requestUpdate(true);
}

void LibraryListActivity::toggleMultiChecked(const int entry) {
  if (!multiSelect || entry < 0 || entry >= bookRowCount()) return;
  std::string path;
  if (!entryPath(entry, path) || path.empty()) return;
  bool capped = false;
  {
    RenderLock lock(*this);
    const auto found = std::find(multiPaths.begin(), multiPaths.end(), path);
    if (found != multiPaths.end()) {
      multiPaths.erase(found);
    } else if (multiPaths.size() < MULTI_MAX_CHECKED) {
      multiPaths.push_back(std::move(path));
    } else {
      capped = true;
    }
  }
  if (capped) {
    char body[64];
    snprintf(body, sizeof(body), tr(STR_SAM_MULTI_SELECTED), static_cast<unsigned>(multiPaths.size()));
    showNoticeText(tr(STR_SELECT), body);
    return;
  }
#ifdef SAMOS_LEGACY_PRODUCT
  shelfStart = -1;
#endif
  app.clearTapFlash();
  requestUpdate();
}

void LibraryListActivity::showNoticeText(const std::string& title, const std::string& body) {
  const char* options[] = {tr(STR_OK_BUTTON)};
  optionPopup.show(title.c_str(), body.c_str(), options, 1, 0, [this](int) { swallowHeldReleases(); });
  requestUpdate();
}

void LibraryListActivity::executeMultiAction(const int action) {
  if (!multiSelect || deleteActive) return;
  switch (action) {
    case 0:
      promptNewFolderInBooks();
      return;
    case 1:
      handOffToFileBrowser(false);
      return;
    case 2:
      handOffToFileBrowser(true);
      return;
    case 3:
      promptDeleteChecked();
      return;
    case 4: {
      // Toggle: 全選 (up to the cap) when anything is unchecked, clear when
      // every visible book is already checked.
      const int count = bookRowCount();
      bool allChecked = count > 0;
      for (int entry = 0; entry < count && allChecked; entry++) {
        std::string path;
        if (entryPath(entry, path) && !isMultiChecked(path)) allChecked = false;
      }
      {
        RenderLock lock(*this);
        multiPaths.clear();
        if (!allChecked) {
          for (int entry = 0; entry < count && multiPaths.size() < MULTI_MAX_CHECKED; entry++) {
            std::string path;
            if (entryPath(entry, path) && !path.empty() &&
                std::find(multiPaths.begin(), multiPaths.end(), path) == multiPaths.end()) {
              multiPaths.push_back(std::move(path));
            }
          }
        }
      }
      if (!allChecked && count > static_cast<int>(MULTI_MAX_CHECKED)) {
        char body[64];
        snprintf(body, sizeof(body), tr(STR_SAM_MULTI_SELECTED), static_cast<unsigned>(multiPaths.size()));
        showNoticeText(tr(STR_SAM_MULTI_SELECT_ALL), body);
      }
#ifdef SAMOS_LEGACY_PRODUCT
      shelfStart = -1;
#endif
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

void LibraryListActivity::promptNewFolderInBooks() {
  auto handler = [this](const ActivityResult& result) {
    swallowHeldReleases();
    if (result.isCancelled || !std::holds_alternative<KeyboardResult>(result.data)) return;
    const std::string& name = std::get<KeyboardResult>(result.data).text;
    if (!FsHelpers::isValidPathComponent(name) || FsHelpers::isProtectedPathComponent(name)) {
      showNoticeText(tr(STR_NEW_FOLDER), tr(STR_INVALID_FILE_NAME));
      return;
    }
    Storage.ensureDirectoryExists(library::LIBRARY_BOOKS_ROOT);
    const std::string newPath = std::string(library::LIBRARY_BOOKS_ROOT) + "/" + name;
    if (Storage.exists(newPath.c_str())) {
      showNoticeText(tr(STR_NEW_FOLDER), tr(STR_TARGET_EXISTS));
      return;
    }
    if (!Storage.mkdir(newPath.c_str(), false)) {
      showNoticeText(tr(STR_NEW_FOLDER), tr(STR_FILE_OPERATION_FAILED));
      return;
    }
    booksFolderMissing = false;
    library::markLibraryIndexDirty();
    requestUpdate(true);
  };
  if (!startActivityForResultWith<KeyboardEntryActivity>(std::move(handler), tr(STR_NEW_FOLDER), std::string(), 255,
                                                         InputType::Text)) {
    showNoticeText(tr(STR_NEW_FOLDER), tr(STR_FILE_OPERATION_FAILED));
  }
}

// 複製/移動 reuse the file browser: Copy opens it at /books with the checked
// books on its clipboard (navigate anywhere, 貼上到此處); Move opens it in
// destination-picking mode. Both get its progress/cancel/conflict flow, and
// returning here refreshes the index if anything actually changed.
void LibraryListActivity::handOffToFileBrowser(const bool move) {
  if (multiPaths.empty()) return;
  std::vector<FileBrowserActivity::PendingItem> items;
  for (const std::string& path : multiPaths) {
    FileBrowserActivity::PendingItem item;
    item.path = path;
    const size_t slash = path.rfind('/');
    item.entry = slash == std::string::npos ? path : path.substr(slash + 1);
    item.isDirectory = false;
    items.push_back(std::move(item));
  }
  Storage.ensureDirectoryExists(library::LIBRARY_BOOKS_ROOT);
  FileBrowserActivity::setPendingOperation(
      move ? FileBrowserActivity::PendingKind::Move : FileBrowserActivity::PendingKind::Copy, std::move(items));
  index.close();  // the browser owns the card while it is up
  const bool started = startActivityForResultWith<FileBrowserActivity>(
      [this](const ActivityResult&) {
        swallowHeldReleases();
        exitMultiSelect();
        if (!index.isOpen() && !index.open(library::libraryIndexPath())) {
          LOG_ERR("LIB", "cannot reopen library index after file operation");
        }
        refreshAfterFileOperation();
      },
      std::string(library::LIBRARY_BOOKS_ROOT), FileBrowserActivity::Mode::Books, /*scoped=*/false);
  if (!started) {
    FileBrowserActivity::setPendingOperation(FileBrowserActivity::PendingKind::None, {});
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    showNoticeText((move ? tr(STR_MOVE) : tr(STR_COPY)), tr(STR_FILE_OPERATION_FAILED));
  }
}

void LibraryListActivity::refreshAfterFileOperation() {
  if (!library::isLibraryIndexDirty()) {
    requestUpdate(true);
    return;
  }
  // Same discipline as promptRebuildIndex: popup, card to itself, rebuild.
  promptRebuildIndex();
}

void LibraryListActivity::promptDeleteChecked() {
  if (multiPaths.empty()) return;
  char heading[96];
  snprintf(heading, sizeof(heading), tr(STR_SAM_MULTI_DELETE_CONFIRM),
           static_cast<unsigned>(multiPaths.size()));
  auto confirmation = makeUniqueNoThrow<ConfirmationActivity>(
      renderer, mappedInput, std::string(heading), std::string(), ConfirmationActivity::BodyPlacement::Page,
      /*confirmOnly=*/true);  // v3.12: one confirmation, no 取消 option
  if (!confirmation) {
    LOG_ERR("LIB", "OOM: multi-delete confirmation");
    return;
  }
  startActivityForResult(std::move(confirmation), [this](const ActivityResult& result) {
    swallowHeldReleases();
    if (result.isCancelled) return;
    deleteQueue = multiPaths;
    deleteIndex = 0;
    deleteDoneCount = 0;
    deleteFailedCount = 0;
    multiSelect = false;
    multiPaths.clear();
    index.close();  // deletes + rebuild want the card; reopened in finishDelete
    deleteActive = true;
    requestUpdate(true);
  });
}

void LibraryListActivity::stepDelete() {
  const uint32_t sliceStart = millis();
  do {
    if (deleteIndex >= deleteQueue.size()) {
      finishDelete(false);
      return;
    }
    const std::string& path = deleteQueue[deleteIndex];
    clearBookCache(path);
    if (Storage.remove(path.c_str())) {
      deleteDoneCount++;
      if (RECENT_BOOKS.removeByPath(path)) RECENT_BOOKS.saveToFile();
    } else {
      LOG_ERR("LIB", "multi-delete failed: %s", path.c_str());
      deleteFailedCount++;
    }
    deleteIndex++;
  } while (millis() - sliceStart < 30 && deleteIndex < deleteQueue.size());
  if (deleteIndex >= deleteQueue.size()) {
    finishDelete(false);
    return;
  }
  requestUpdate();
}

void LibraryListActivity::finishDelete(const bool cancelled) {
  deleteActive = false;
  const int done = deleteDoneCount;
  const int failed = deleteFailedCount;
  deleteQueue.clear();
#ifdef SAMOS_LEGACY_PRODUCT
  SamStorageActivity::invalidateScan();
#endif
  {
    RenderLock lock(*this);
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    rebuildIndex();
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index after delete");
    resetAfterRebuild();
  }
  requestUpdate(true);
  // v3.12: a clean delete goes straight back to the shelf — no second OK
  // notice. Cancelled/failed deletes keep their result notice.
  if (!cancelled && failed == 0) return;
  char body[96];
  if (cancelled) {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_CANCELLED), static_cast<unsigned>(done));
  } else if (failed > 0) {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_DONE_FAILED), static_cast<unsigned>(done),
             static_cast<unsigned>(failed));
  } else {
    snprintf(body, sizeof(body), tr(STR_SAM_BATCH_DONE), static_cast<unsigned>(done));
  }
  showNoticeText(tr(STR_DELETE), body);
}

void LibraryListActivity::drawDeleteScreen(UiScreen& screen) {
  (void)screen;
  const int pad = SIDE_PADDING;
  const int barWidth = renderer.getScreenWidth() - pad * 2;
  const int barY = renderer.getScreenHeight() / 3;
  const int total = static_cast<int>(deleteQueue.size());
  const int percent = total == 0 ? 100 : static_cast<int>(deleteIndex * 100 / deleteQueue.size());
  if (deleteIndex < deleteQueue.size()) {
    const std::string& path = deleteQueue[deleteIndex];
    const size_t slash = path.rfind('/');
    const std::string name =
        renderer.truncatedText(UI_10_FONT_ID, slash == std::string::npos ? path.c_str() : path.c_str() + slash + 1,
                               barWidth);
    renderer.drawText(UI_10_FONT_ID, pad, barY - renderer.getLineHeight(UI_10_FONT_ID) - 16, name.c_str());
  }
  renderer.drawRect(pad, barY, barWidth, 18, 2, true);
  if (percent > 0) renderer.fillRect(pad + 2, barY + 2, (barWidth - 4) * percent / 100, 14, true);
  char status[96];
  snprintf(status, sizeof(status), "%s %u/%u", tr(STR_SAM_DELETING),
           static_cast<unsigned>(std::min<size_t>(deleteIndex + 1, deleteQueue.size())),
           static_cast<unsigned>(total));
  renderer.drawText(UI_10_FONT_ID, pad, barY + 30, status);
  renderer.drawText(SMALL_FONT_ID, pad, barY + 30 + renderer.getLineHeight(UI_10_FONT_ID) + 8,
                    tr(STR_COPY_CANCEL_HINT));
  const int cancelW = 220;
  const int cancelH = 56;
  const Rect cancel{(renderer.getScreenWidth() - cancelW) / 2, renderer.getScreenHeight() - 170, cancelW, cancelH};
  renderer.drawRoundedRect(cancel.x, cancel.y, cancel.width, cancel.height, 2, 8, true);
  const char* label = tr(STR_CANCEL);
  const int tw = renderer.getTextWidth(UI_10_FONT_ID, label);
  const int th = renderer.getLineHeight(UI_10_FONT_ID);
  renderer.drawText(UI_10_FONT_ID, cancel.x + (cancel.width - tw) / 2, cancel.y + (cancel.height - th) / 2, label);
}

void LibraryListActivity::openSearch() {
#ifdef SAMOS_LEGACY_PRODUCT
  // No Chinese input method yet, so a search keyboard could not type most titles:
  // every way into Search (the Previous key on the tab strip included) stays shut.
  return;
#endif
  app.clearTapFlash();
  // No key filtering here on purpose. Greying out the letters that lead nowhere
  // was built, tested on device and removed: a letter you can see but cannot
  // reach reads as a broken keyboard, and the eye keeps returning to it.
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_LIBRARY_SEARCH), query, 48,
                                                           InputType::Text);
  if (!keyboard) {
    LOG_ERR("LIB", "OOM: search keyboard");
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    swallowHeldReleases();
    if (result.isCancelled) return;
    query = std::get<KeyboardResult>(result.data).text;
    applyFilter();
    auto& nav = activeNav();
    if (!query.empty() && filteredCount == 0 && !degraded) {
      // Up from the tab bar reopens Search even with no results.
      nav.selected = 0;
    } else {
      // A non-empty result belongs to the list: land on
      // its first surviving row, not on the strip.
      nav.selected = 1;
    }
    nav.top = 0;
    requestUpdate();
  });
}

void LibraryListActivity::stepTab(const int direction) {
  const int next = (activeTab() + (direction > 0 ? 1 : TAB_SLOTS - 1)) % TAB_SLOTS;
  selectTab(next, false);
}

void LibraryListActivity::onTabAction(const int index) {
  app.clearTapFlash();
  selectTab(index, true);
}

void LibraryListActivity::selectTab(const int index, const bool toggleIfActive) {
  if (index < 0 || index >= TAB_SLOTS) return;
  if (toggleIfActive && index == activeTab()) descendingTabs ^= static_cast<uint8_t>(1u << index);
  sortOrder = orderForTab(index, descendingTabs);
  // The filter and the overlap rows hold positions in the old order, so they
  // must be rebuilt.
  applyFilter();
  activeTabIndex = index;
  refreshOverlap();
  // Tab changes happen only while the bar owns focus. A tab's remembered row
  // must not pull focus back into the list after the switch.
  auto& nav = activeNav();
  nav.selected = 0;
  nav.top = 0;
  requestUpdate();
}

void LibraryListActivity::toggleSortDirection() { selectTab(activeTab(), true); }

int LibraryListActivity::tabCount() const { return TAB_SLOTS; }

int LibraryListActivity::activeTab() const { return activeTabIndex; }

const char* LibraryListActivity::tabLabel(const int index) const { return tabLabelFor(index); }

fui::TabIndicator LibraryListActivity::tabIndicator(const int index) const {
  if (index != activeTab()) return fui::TabIndicator::None;
  return isDescending(sortOrder) ? fui::TabIndicator::Down : fui::TabIndicator::Up;
}

int LibraryListActivity::bookRowCount() const {
#ifdef SAMOS_LEGACY_PRODUCT
  if (readingFilter != 0) return filteredCount;
#endif
  if (!query.empty()) return static_cast<int>(filteredCount);
  // Pinned books already in the index are skipped below the pins, not doubled;
  // pinned books the index missed still show, so the difference stays split.
  const int pinned = pinnedCount();
  return static_cast<int>(index.bookCount()) + (pinned > 0 ? pinned - overlapCount : 0);
}

int LibraryListActivity::listCount() const { return groupsCollapsed ? static_cast<int>(groupCount) : bookRowCount(); }

// Entry position on screen to row position in the sort order. Identity while
// unfiltered and unpinned, so the shelf costs nothing when nothing is typed.
// With pins active, entries below pinnedCount() belong to the store and must
// not reach this; the rest walk past the pinned books' own sort rows.
int LibraryListActivity::rowFor(const int entry) const {
  if (!query.empty()
#ifdef SAMOS_LEGACY_PRODUCT
      || readingFilter != 0
#endif
  ) {
    if (entry < 0 || entry >= static_cast<int>(filteredCount) || !filtered) return 0;
    return filtered[entry];
  }
  const int pinned = pinnedCount();
  if (pinned == 0) return entry;
  int row = entry - pinned;
  for (int i = 0; i < overlapCount; i++) {
    if (overlapRows[i] <= row) row++;
  }
  return row;
}

bool LibraryListActivity::groupable() const {
#ifdef SAMOS_LEGACY_PRODUCT
  return false;  // SamOS shelves navigate into books, never fold/unfold groups.
#else
  return !degraded && !isRecentSort(sortOrder) && bookRowCount() > 0;
#endif
}

uint32_t LibraryListActivity::titleInitialFor(const int entry) {
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  library::ClixRecord record{};
  if (ordinal == 0xFFFF || !index.readRecord(ordinal, record)) return 0;
  return library::foldedGroupInitial(std::string_view(record.fold, record.foldLen));
}

bool LibraryListActivity::buildGroupStarts() {
  const int count = bookRowCount();
  if (count <= 0) return false;
  if (groupCapacity < count) {
    auto starts = makeUniqueNoThrow<uint16_t[]>(static_cast<size_t>(count));
    if (!starts) {
      LOG_ERR("LIB", "cannot allocate %u-byte group map", static_cast<unsigned>(count * sizeof(uint16_t)));
      return false;
    }
    groupStarts = std::move(starts);
    groupCapacity = static_cast<uint16_t>(count);
  }

  groupCount = 0;
  uint32_t previousInitial = 0;
  std::string previousAuthor;
  std::string title;
  std::string author;
  previousAuthor.reserve(128);
  title.reserve(128);
  author.reserve(128);
  for (int entry = 0; entry < count; entry++) {
    bool startsGroup = entry == 0;
    if (isAuthorSort(sortOrder)) {
      rowTextFor(entry, title, author);
      startsGroup = startsGroup || author != previousAuthor;
      previousAuthor = author;
    } else {
      const uint32_t initial = titleInitialFor(entry);
      startsGroup = startsGroup || initial != previousInitial;
      previousInitial = initial;
    }
    if (startsGroup) groupStarts[groupCount++] = static_cast<uint16_t>(entry);
  }
  LOG_DBG("LIB", "group map: %u groups, %u bytes", static_cast<unsigned>(groupCount),
          static_cast<unsigned>(groupCapacity * sizeof(uint16_t)));
  return groupCount > 0;
}

int LibraryListActivity::groupForBook(const int bookEntry) const {
  int group = 0;
  while (group + 1 < groupCount && groupStarts[group + 1] <= bookEntry) group++;
  return group;
}

bool LibraryListActivity::collapseGroups(const int bookEntry) {
  if (!groupable() || !buildGroupStarts()) return false;
  expandedNav = activeNav();
  groupsCollapsed = true;
  auto& nav = activeNav();
  nav.reset(groupForBook(bookEntry) + 1);
  requestUpdate();
  return true;
}

void LibraryListActivity::expandGroup(const int groupEntry) {
  if (!groupsCollapsed || groupEntry < 0 || groupEntry >= groupCount) return;
  const int bookEntry = groupStarts[groupEntry];
  groupsCollapsed = false;
  activeNav() = expandedNav;
  auto& nav = activeNav();
  nav.selected = bookEntry + 1;
  nav.top = bookEntry;
  nav.followOnBuild = true;
  requestUpdate();
}

void LibraryListActivity::restoreExpandedList() {
  if (!groupsCollapsed) return;
  groupsCollapsed = false;
  activeNav() = expandedNav;
  requestUpdate();
}

// One pass over the sort order, keeping what matches. No index, no cache: at the
// 4096-book format cap this is 4096 comparisons of at most 96 bytes. The result
// array is allocated once with the exact upper bound and fails back to an
// explicit message rather than letting vector growth abort the firmware.
void LibraryListActivity::applyFilter() {
#ifdef SAMOS_LEGACY_PRODUCT
  shelfStart = -1;
#endif
  groupsCollapsed = false;
  groupCount = 0;
  filtered.reset();
  filteredCount = 0;
  filterFailed = false;
  // The header shows the active query in place of the screen title, so the
  // reader can see what narrowed the list without reopening the keyboard.
  headerSearchTitle = query.empty() ? std::string() : "“" + query + "”";
  if (query.empty()
#ifdef SAMOS_LEGACY_PRODUCT
      && readingFilter == 0
#endif
  )
    return;

  const std::string needle = library::fold(query);
  const int total = static_cast<int>(index.bookCount());
  if (total <= 0) return;

  auto matches = makeUniqueNoThrow<uint16_t[]>(static_cast<size_t>(total));
  if (!matches) {
    LOG_ERR("LIB", "cannot allocate %u-byte search result buffer", static_cast<unsigned>(total * sizeof(uint16_t)));
    filterFailed = true;
    return;
  }

  uint16_t matchCount = 0;
  std::string author;
  for (int row = 0; row < total; row++) {
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(row));
    library::ClixRecord record{};
    if (ordinal == 0xFFFF || !index.readRecord(ordinal, record)) continue;
#ifdef SAMOS_LEGACY_PRODUCT
    if (readingFilter != 0) {
      std::string path;
      if (!index.readPath(record, path)) continue;
      const auto* stats = READING_STATS.findMatchingBookForPath(path);
      const bool started = stats != nullptr;
      const bool reading = started && !stats->completed;
      if ((readingFilter == 1 && !reading) || (readingFilter == 2 && started)) continue;
    }
    if (query.empty()) {
      matches[matchCount++] = static_cast<uint16_t>(row);
      continue;
    }
#endif
    if (library::matchesQuery(std::string_view(record.fold, record.foldLen), needle)) {
      matches[matchCount++] = static_cast<uint16_t>(row);
      continue;
    }
    // The stored fold covers the title only, so the author has to be read and
    // folded here. That is the search most worth having: the reader who knows
    // the author usually also knows where the book is, while "emily" finding
    // Alice Hunter is the case the shelf exists to answer.
    author.clear();
    if (index.readAuthor(record, author) && library::matchesQuery(library::fold(author), needle)) {
      matches[matchCount++] = static_cast<uint16_t>(row);
    }
  }
  filtered = std::move(matches);
  filteredCount = matchCount;
}

// Staged back-out, shared by the Back button and the header's back arrow:
// clear the search, expand collapsed groups, return focus to the tabs, then
// leave for home.
void LibraryListActivity::handleBackAction() {
  if (multiSelect) {
    exitMultiSelect();
    return;
  }
  auto& nav = activeNav();
  if (!query.empty()) {
    query.clear();
    applyFilter();
    nav.selected = 0;
    nav.top = 0;
    requestUpdate();
  } else if (groupsCollapsed) {
    restoreExpandedList();
  } else if (!tabsFocused() && !degraded) {
    // Keep the current list and viewport while returning focus to the tabs.
    nav.selected = 0;
    requestUpdate();
  } else {
    onGoHome();
  }
}

void LibraryListActivity::searchActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->openSearch();
}

void LibraryListActivity::backActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->handleBackAction();
}

void LibraryListActivity::rebuildActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->promptRebuildIndex();
}

// Title and author for one entry, read straight from the index. Only ever
// called for rows about to be drawn, so at most a screenful of strings exists
// at once.
bool LibraryListActivity::rowTextFor(const int entry, std::string& title, std::string& author, std::string* fileName) {
  title.clear();
  author.clear();
  if (fileName) fileName->clear();
  if (entry < pinnedCount()) {
    const auto& books = RECENT_BOOKS.getBooks();
    if (entry < 0 || entry >= pinnedTotal) return false;
    const auto& book = books[pinnedStoreIndex[entry]];
    title = book.title;
    author = book.author;
    if (fileName) *fileName = book.path;
    return true;
  }
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  library::ClixRecord record{};
  if (ordinal != 0xFFFF && index.readRecord(ordinal, record)) {
    // The build already decided both fields — from the book's own metadata when
    // it has any, and with one spelling chosen per author across the library.
    // Re-parsing the name here would throw that away, and only works while the
    // name still looks like "Title - Author".
    if (!index.readAuthor(record, author)) author.clear();
    // The stored title when the book gave one, the filename otherwise.
    if (!index.readTitle(record, title) || title.empty()) index.readName(record, title);
    if (fileName) index.readName(record, *fileName);
  }
  if (title.empty()) title = tr(STR_LIBRARY_UNKNOWN_TITLE);
  return true;
}

bool LibraryListActivity::handleCustomInput() {
  if (deleteActive) {
    const int cancelW = 220;
    const int cancelH = 56;
    const Rect cancel{(renderer.getScreenWidth() - cancelW) / 2, renderer.getScreenHeight() - 170, cancelW,
                      cancelH};
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasTapInRect(cancel.x, cancel.y, cancel.width, cancel.height)) {
      finishDelete(true);
    } else {
      stepDelete();
    }
    return true;
  }
  if (optionPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return true;

  if (lockNextConfirmRelease && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    lockNextConfirmRelease = false;
    return true;
  }
  if (lockNextBackRelease && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    lockNextBackRelease = false;
    return true;
  }

  return false;
}

#ifdef SAMOS_LEGACY_PRODUCT
// The shelf pages four books at a time. The generic list scrolls by the rows the last
// page drew, which on a last page holding one book is one row; the shelf start rounds
// up to its page, so swiping back from there never left the last page. Scrolling stays
// in UiListActivity::loop(), after the touch is routed: taking the swipe earlier left
// the touched book pressed (drawn inverted) because its release never reached the UI.
int LibraryListActivity::swipeScrollRows() {
  // Cover shelf pages four at a time; the list scrolls by its drawn page.
  return InxGridGeometry::layoutFrom(SETTINGS.inxLibraryLayout) == InxItemLayout::List
             ? activeNav().inputPageRows()
             : SHELF_CAPACITY;
}
#endif

bool LibraryListActivity::handleButtons() {
  const int count = listCount();

  // Every hold action fires at the threshold, mid-hold, including the ones
  // that open a dialog (remove-recent, delete). The release that follows is
  // armed as suppressed by wasLongPressed() and consumed globally by
  // ActivityManager::loop() before any activity runs, so it cannot land in
  // the freshly opened confirmation and select its default.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, LONG_PRESS_MS)) {
    if (multiSelect) {
      // Toolbar actions are touch targets; a hold here must not fall
      // through to the row menu or a toggle on release.
      lockNextConfirmRelease = true;
    } else if (tabsFocused()) {
      if (!degraded) toggleSortDirection();
    } else if (!groupsCollapsed && selectedEntry() < bookRowCount() && !isRecentSort(sortOrder)) {
      enterMultiSelect(selectedEntry());
      lockNextConfirmRelease = true;
    } else if (isRecentSort(sortOrder)) {
      showRecentBookOptions(selectedEntry());
    } else if (deleteEligible()) {
      if (count > 0) promptDeleteBook(selectedEntry());
    } else if (!groupsCollapsed && groupable()) {
      collapseGroups(selectedEntry());
    } else {
      activateIndex(selectedEntry());
    }
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    handleBackAction();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (tabsFocused()) {
      stepTab(1);
      return true;
    }
    if (count > 0) activateIndex(selectedEntry());
    return true;
  }

  return false;
}

void LibraryListActivity::navigateButtons() {
  const int count = listCount();
  auto& nav = activeNav();
  if (mappedInput.wasPressed(MappedInputManager::Button::NavNext) ||
      mappedInput.wasPressed(MappedInputManager::Button::NavPrevious)) {
    navigationStartedOnTabs = tabsFocused();
  }
  buttonNavigator.onNextPress([this, count] {
    if (count > 0) moveRingTo(ringPos() == count ? 1 : ringPos() + 1);
  });
  buttonNavigator.onPreviousPress([this, count] {
    if ((!navigationStartedOnTabs || degraded) && count > 0) {
      moveRingTo(ringPos() <= 1 ? count : ringPos() - 1);
    }
  });
  // Search is an activation: defer it so holding Previous can still step tabs.
  buttonNavigator.onPreviousRelease([this] {
    if (navigationStartedOnTabs && tabsFocused() && !degraded) openSearch();
  });
  // A held button steps tabs while the strip has focus (the base behaviour
  // Settings keeps) and page-jumps once the selection is down in the rows,
  // where fast travel through a long shelf is what a hold means.
  buttonNavigator.onNextContinuous([this, count, &nav] {
    if (navigationStartedOnTabs) {
      activeNav().selected = 0;
      stepTab(1);
    } else if (count > 0) {
      moveRingTo(ButtonNavigator::nextPageIndex(selectedEntry(), count, nav.pageRows()) + 1);
    }
  });
  buttonNavigator.onPreviousContinuous([this, count, &nav] {
    if (navigationStartedOnTabs) {
      activeNav().selected = 0;
      stepTab(-1);
    } else if (count > 0) {
      moveRingTo(ButtonNavigator::previousPageIndex(selectedEntry(), count, nav.pageRows()) + 1);
    }
  });
}

void LibraryListActivity::buildRows(UiScreen& screen) {
  auto& nav = activeNav();
  const int count = listCount();
  const bool authorGrouped = isAuthorSort(sortOrder);
  const bool grouped = !isRecentSort(sortOrder);

  fui::ListProps props;
  props.count = static_cast<uint16_t>(count);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 1;
  // SamOS list mode: format/progress value column, regular weight and clear
  // of the scroll track (bold CJK values overlap -- see ReaderToolbarUi).
  props.valueText = screen.theme().smallText;
  props.valueText.bold = false;
  props.valueText.maxLines = 1;
  props.valueInset = 8;
  props.valueMaxWidth = 0;
  props.textGap = 10;
#ifdef SAMOS_LEGACY_PRODUCT
  // Full-width rows (v3.50): the theme's 20 px row padding plus the shelf's
  // side inset truncated titles early. 6 px keeps the badge/value clear of
  // the edges and the scroll track (6 px wide at the band edge, value ends
  // sidePadding+valueInset = 14 px in) while giving the title the rest.
  props.sidePadding = 6;
#endif
  // Breathing room between rows; the dense theme default packs the two-line
  // rows edge-to-edge.
  props.rowGap = std::max<int16_t>(screen.theme().listRowGap, 6);
  props.headerUnderline = false;
  syncTabListViewport(screen, props);

  // Keep one extra entry in the reusable window for a clipped trailing row.
  const size_t cap = static_cast<size_t>(nav.visibleRows > 0 ? nav.visibleRows : 1) + 1;
  if (winTitles.size() < cap) winTitles.resize(cap);
  if (winAuthors.size() < cap) winAuthors.resize(cap);
  if (winValues.size() < cap) winValues.resize(cap);
  if (!groupsCollapsed && winHeaders.size() < cap) winHeaders.resize(cap);
  winItems.clear();
  if (winItems.capacity() < cap) winItems.reserve(cap);

  int rows = 0;
  int headers = 0;
  uint32_t previousInitial = 0;
  std::string rowFile;
  rowFile.reserve(128);
  // Capture this after syncTabListViewport(), which may clamp nav.top.
  const int windowStart = static_cast<int>(props.topIndex);
  for (int entry = windowStart; entry < count && rows < static_cast<int>(cap); entry++) {
    std::string& title = winTitles[static_cast<size_t>(rows)];
    std::string& author = winAuthors[static_cast<size_t>(rows)];
    fui::ListItem item;
    if (groupsCollapsed) {
      const int bookEntry = groupStarts[entry];
      if (authorGrouped) {
        rowTextFor(bookEntry, title, author);
        formatAuthorHeading(author, title);
      } else {
        formatInitialHeading(titleInitialFor(bookEntry), title);
      }
    } else {
      if (!rowTextFor(entry, title, author, &rowFile)) continue;
      if (multiSelect) {
        std::string path;
        const bool checked = entryPath(entry, path) && isMultiChecked(path);
        title = (checked ? "[x] " : "[ ] ") + title;
      }
      uint32_t initial = 0;
      bool startsGroup = false;
      if (authorGrouped) {
        startsGroup = rows == 0 || author != winAuthors[static_cast<size_t>(rows - 1)];
      } else if (grouped) {
        initial = titleInitialFor(entry);
        startsGroup = rows == 0 || initial != previousInitial;
        previousInitial = initial;
      }
      if (startsGroup) {
        std::string& heading = winHeaders[static_cast<size_t>(headers++)];
        if (authorGrouped)
          formatAuthorHeading(author, heading);
        else
          formatInitialHeading(initial, heading);
        item.sectionHeading = heading.c_str();
      }
      if (!authorGrouped && !author.empty()) item.subtitle = author.c_str();
    }

    item.label = title.c_str();
#ifdef SAMOS_LEGACY_PRODUCT
    // Trailing progress only: the format now rides the row's E/T/M/X badge
    // (below), so the value column no longer repeats "EPUB -" and the title
    // keeps that width.
    std::string& value = winValues[static_cast<size_t>(rows)];
    value.clear();
    if (!groupsCollapsed) {
      std::string path;
      if (entryPath(entry, path)) {
        char buf[56];
        const auto* stats = READING_STATS.findMatchingBookForPath(path);
        if (stats)
          snprintf(buf, sizeof(buf), tr(STR_SAM_LEGACY_READ_PROGRESS),
                   static_cast<unsigned>(stats->lastProgressPercent));
        else
          snprintf(buf, sizeof(buf), "%s", tr(STR_SAM_READ_UNREAD));
        value = buf;
        item.value = value.c_str();
        item.icon = formatBadgeFor(path);
      }
    }
#endif
    // Group headings stay bare; every book row gets its file-type icon
    // (SamOS rows already carry the format badge set above).
    if (!item.icon && !groupsCollapsed && !rowFile.empty())
      item.icon = listIconFor(UITheme::getFileIcon(rowFile), 32);
    item.actionValue = static_cast<int16_t>(entry);
    winItems.push_back(item);
    rows++;
  }

  props.items = winItems.data();
  props.itemsWindowFirst = static_cast<uint16_t>(windowStart);
  props.itemsWindowCount = static_cast<uint16_t>(winItems.size());
  screen.list(props);
  const int next = nav.drawnRows;
  const auto body = screen.body();
  LOG_DBG("LIB", "page tab=%d top=%d full=%d loaded=%d body=%d..%d next=%d title=%s", activeTabIndex, windowStart,
          nav.drawnRows, rows, body.y, body.bottom(),
          next < rows ? winItems[static_cast<size_t>(next)].actionValue : -1,
          next < rows ? winItems[static_cast<size_t>(next)].label : "<none>");
  LOG_DBG("LIB", "page first=%d title=%s", rows > 0 ? winItems[0].actionValue : -1,
          rows > 0 ? winItems[0].label : "<none>");
}

void LibraryListActivity::formatInitialHeading(uint32_t initial, std::string& out) {
  out.clear();
  if (initial == 0) {
    out.push_back('#');
    return;
  }
  if (initial >= 'a' && initial <= 'z') initial -= 'a' - 'A';
  utf8AppendCodepoint(initial, out);
}

void LibraryListActivity::formatAuthorHeading(const std::string& author, std::string& out) const {
  out = author.empty() ? std::string(tr(STR_LIBRARY_UNKNOWN_AUTHOR)) : author;
  if (author.empty()) return;
  const size_t lastSpace = out.find_last_of(' ');
  if (lastSpace != std::string::npos && lastSpace + 1 < out.size()) {
    out = out.substr(lastSpace + 1) + ", " + out.substr(0, lastSpace);
  }
}

void LibraryListActivity::buildHeader(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto& theme = screen.theme();
  fui::HeaderProps header;
  header.title = headerTitle();
  header.titleText = theme.titleText;
  header.titleText.align = theme.headerTitleAlign;
  header.sidePadding = theme.headerSidePadding;
  header.minTouchSize = theme.minTouchSize;
  header.styles = theme.popup;
  if (header.styles.normal.border.kind == fui::PaintKind::None && theme.headerUnderline > 0) {
    header.styles.normal.border = fui::Paint::solid(fui::Color::Black);
    header.styles.normal.borderWidth = theme.headerUnderline;
  }
  header.trailingStyles = fui::plainStyles(fui::Paint::solid(fui::Color::Black));
  header.borderEdges = fui::EdgeBottom;
  // Same battery/clock band as every GUI.drawHeader screen; the header
  // heights are unified across themes, so the buttons derive from the band.
  GUI.applyHeaderStatus(renderer, header);
  if (mappedInput.hasTouch()) {
    header.leadingIcon = fui::bitmapFromIcon(icon_header_back_32);
    header.leadingAction = ACTION_BACK;
  }
  if (!degraded) {
    // Keep both touch actions together on the right; button boards reach
    // rebuild through the row options menu.
    header.trailingIcon = fui::bitmapFromIcon(icon_search_32);
    header.trailingAction = ACTION_SEARCH;
    if (mappedInput.hasTouch()) {
      header.trailingAdjacentIcon = fui::bitmapFromIcon(icon_refresh_cw_32);
      header.trailingAdjacentAction = ACTION_REBUILD;
    }
    // Vertical placement comes from applyHeaderStatus: buttons center on the
    // unified band.
  }
  const auto frameRect = screen.frame().screen();
  // Header and tabs share a screen-relative boundary, independent of bezel insets.
  fui::header(screen.frame(),
              fui::Rect{frameRect.x, static_cast<int16_t>(metrics.topPadding), frameRect.width,
                        static_cast<int16_t>(metrics.headerHeight)},
              header);
  // Smaller battery percentage tight against the glyph (BaseTheme
  // overlay, v3.1; the charging bolt is inside the glyph).
  GUI.drawHeaderBatteryPercent(
      renderer, Rect{frameRect.x, metrics.topPadding, frameRect.width, metrics.headerHeight});
}

void LibraryListActivity::buildScreen(UiScreen& screen) {
  if (deleteActive) {
    drawDeleteScreen(screen);
    return;
  }
#ifdef SAMOS_LEGACY_PRODUCT
  buildSamShelf(screen);
  return;
#endif
  const auto& metrics = UITheme::getInstance().getMetrics();
  // The position readout owns the line above the hints; rows must not overlap
  // it.
  const int16_t readoutReserved = static_cast<int16_t>(renderer.getLineHeight(SMALL_FONT_ID) + metrics.verticalSpacing);
  buildHeader(screen);
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight + readoutReserved), 0});

  if (!degraded) buildTabBar(screen);
  if (bookRowCount() == 0) {
    const char* message = tr(STR_LIBRARY_NO_RESULTS);
    if (filterFailed) {
      message = tr(STR_LIBRARY_SEARCH_UNAVAILABLE);
    } else if (query.empty()) {
      message = (booksFolderMissing ? tr(STR_SAM_BOOKS_FOLDER_MISSING) : tr(STR_LIBRARY_EMPTY));
    }
    screen.centeredText(message);
    return;
  }
  buildRows(screen);
}

bool LibraryListActivity::entryPath(int entry, std::string& path) {
  if (entry < 0 || entry >= bookRowCount()) return false;
  if (entry < pinnedCount()) {
    path = RECENT_BOOKS.getBooks()[pinnedStoreIndex[entry]].path;
    return true;
  }
  const auto ordinal = index.ordinalForRow(sortOrder, rowFor(entry));
  library::ClixRecord record{};
  return ordinal != 0xFFFF && index.readRecord(ordinal, record) && index.readPath(record, path);
}

#ifdef SAMOS_LEGACY_PRODUCT
void LibraryListActivity::buildSamShelf(UiScreen& screen) {
  const auto& theme = screen.theme();
  const auto& metrics = UITheme::getInstance().getMetrics();
  drawPageHeader(Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.headerHeight}, tr(STR_LIBRARY));
  const auto bounds = pageContentRect();
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(bounds.y), static_cast<int16_t>(bounds.x),
                  static_cast<int16_t>(renderer.getScreenHeight() - bounds.y - bounds.height),
                  static_cast<int16_t>(renderer.getScreenWidth() - bounds.x - bounds.width)});
  const bool listMode = InxGridGeometry::layoutFrom(SETTINGS.inxLibraryLayout) == InxItemLayout::List;
  // List mode runs nearly edge to edge (v3.50): 6 px a side instead of
  // spaceLg, so titles truncate later; the cover shelf keeps its air.
  const int16_t sideInset = listMode ? static_cast<int16_t>(6) : theme.spaceLg;
  screen.insetContent(fui::Insets{theme.spaceSm, sideInset, theme.spaceSm, sideInset});
  const int gap = std::max<int>(6, theme.spaceSm);
  const int labelHeight = screen.target().lineHeight(theme.smallText.font);
  const int count = bookRowCount();
  SamPageUi::Bold bold(renderer, 1);
  auto titleRect = screen.takeTop(screen.target().lineHeight(theme.titleText.font), gap);
  auto countRect = titleRect;
  countRect.width = titleRect.width / 3;
  countRect.x = titleRect.right() - countRect.width;
  titleRect.width -= countRect.width + gap;
  auto pageTitle = theme.titleText;
  pageTitle.bold = true;
  {
    // Title-size strokes need two pixels of synthetic weight to read as bold.
    SamPageUi::Bold heading(renderer, 2);
    screen.target().text(titleRect, headerTitle(), pageTitle);
  }
  char position[48];
  snprintf(position, sizeof(position), tr(STR_SAM_LIBRARY_COUNT), static_cast<unsigned>(count));
  auto countStyle = theme.smallText;
  countStyle.align = fui::TextAlign::Right;
  screen.target().text(countRect, position, countStyle);
  if (multiSelect) {
    // Multi-select toolbar replaces the filter row: 已選 N 項, then
    // 新增資料夾 / 複製 / 移動 / 刪除 / 全選 / 取消 (two rows of three).
    // Values 2..7 ride ACTION_SHELF_OPTIONS (handler budget is full).
    const int btnH = 44;
    auto band = screen.takeTop(labelHeight + btnH * 2 + gap * 2, gap * 2);
    char hint[64];
    snprintf(hint, sizeof(hint), tr(STR_SAM_MULTI_SELECTED), static_cast<unsigned>(multiPaths.size()));
    auto hintStyle = theme.smallText;
    hintStyle.bold = false;
    screen.target().text(fui::Rect{band.x, band.y, band.width, static_cast<int16_t>(labelHeight)}, hint, hintStyle);
    const char* labels[6] = {tr(STR_NEW_FOLDER), tr(STR_COPY), tr(STR_MOVE),
                             tr(STR_DELETE),     tr(STR_SAM_MULTI_SELECT_ALL), tr(STR_CANCEL)};
    const int btnW = (band.width - gap * 2) / 3;
    for (int i = 0; i < 6; ++i) {
      const fui::Rect btn{static_cast<int16_t>(band.x + (i % 3) * (btnW + gap)),
                          static_cast<int16_t>(band.y + labelHeight + gap + (i / 3) * (btnH + gap)),
                          static_cast<int16_t>(btnW), static_cast<int16_t>(btnH)};
      screen.target().stroke(btn, fui::Paint::solid(fui::Color::Black), 2, 8);
      auto style = theme.smallText;
      style.align = fui::TextAlign::Center;
      style.bold = false;
      screen.target().text(btn, labels[i], style);
      screen.frame().hit(btn, ACTION_SHELF_OPTIONS, static_cast<int16_t>(2 + i), fui::InputTouch);
    }
  } else {
  auto filters = screen.takeTop(labelHeight + gap * 2, gap * 2);
  // Search needs text entry, and the device has no Chinese input yet: offer
  // only the sort/refresh menu, as quiet text at the end of the tab row.
  const int moreWidth = std::max(44, filters.width / 6);
  auto moreRect = filters;
  moreRect.x += filters.width - moreWidth;
  moreRect.width = moreWidth;
  moreRect.height -= gap;
  fui::ButtonProps button;
  button.label = tr(STR_TOOL_MORE);
  button.text = theme.smallText;
  button.text.align = fui::TextAlign::Right;
  button.action = ACTION_SHELF_OPTIONS;
  button.inputMask = fui::InputTouch;
  button.minTouchSize = 0;
  button.styles = fui::plainStyles(fui::Paint::solid(fui::Color::Black));
  fui::button(screen.frame(), moreRect, button);
  // SamOS: obvious 清單/圖示 layout toggle, outlined, left of 更多. Shows the
  // mode it switches TO; the choice persists in inxLibraryLayout (shared
  // with file browsing). Rides ACTION_SHELF_OPTIONS value 1 (handler budget).
  const int toggleWidth = std::max(56, filters.width / 6);
  auto toggleRect = filters;
  toggleRect.x = static_cast<int16_t>(moreRect.x - gap - toggleWidth);
  toggleRect.width = static_cast<int16_t>(toggleWidth);
  toggleRect.height = static_cast<int16_t>(toggleRect.height - gap);
  screen.target().stroke(toggleRect, fui::Paint::solid(fui::Color::Black), 2, 8);
  {
    auto toggleStyle = theme.smallText;
    toggleStyle.align = fui::TextAlign::Center;
    toggleStyle.bold = false;  // bold CJK measures narrow and overlaps
    screen.target().text(toggleRect, I18N.get(listMode ? StrId::STR_LAYOUT_ICONS : StrId::STR_LAYOUT_LIST), toggleStyle);
  }
  screen.frame().hit(toggleRect, ACTION_SHELF_OPTIONS, 1, fui::InputTouch);
  const StrId filterLabels[] = {StrId::STR_SAM_BOOKS_ALL, StrId::STR_SAM_BOOKS_READING,
                                StrId::STR_SAM_BOOKS_UNREAD};
  int widestLabel = 0;
  for (auto id : filterLabels)
    widestLabel = std::max(
        widestLabel,
        static_cast<int>(screen.target().measureText(theme.smallText.font, I18N.get(id), theme.smallText).width));
  const int width = std::min((toggleRect.x - filters.x - gap * 3) / 3, std::max(44, widestLabel + gap * 3));
  const int separatorY = filters.bottom() - 2;
  screen.target().fill(fui::Rect{filters.x, static_cast<int16_t>(separatorY + 1), filters.width, 1},
                       fui::Paint::solid(fui::Color::Black));
  for (int i = 0; i < 3; ++i) {
    auto rect = filters;
    rect.x += i * (width + gap);
    rect.width = width;
    screen.frame().hit(rect, ACTION_READING_FILTER, i, fui::InputTouch);
    auto labelRect = rect;
    labelRect.height = labelHeight;
    labelRect.y += gap / 2;
    auto label = theme.smallText;
    label.bold = readingFilter == i;
    screen.target().text(labelRect, I18N.get(filterLabels[i]), label);
    if (readingFilter == i) {
      const int markWidth = std::min(width, widestLabel + gap);
      screen.target().fill(fui::Rect{rect.x, static_cast<int16_t>(separatorY - 2), static_cast<int16_t>(markWidth), 4},
                           fui::Paint::solid(fui::Color::Black));
    }
  }
  }  // !multiSelect filter row
  if (count == 0) {
    screen.centeredText(
        filterFailed ? tr(STR_LIBRARY_SEARCH_UNAVAILABLE)
                     : (query.empty() && readingFilter == 0
                            ? (booksFolderMissing ? tr(STR_SAM_BOOKS_FOLDER_MISSING) : tr(STR_LIBRARY_EMPTY))
                            : tr(STR_LIBRARY_NO_RESULTS)));
    return;
  }
  if (listMode) {
    // SamOS list display: same title/filter chrome, rows instead of covers
    // (title, author subtitle, format/progress value -- see buildRows).
    buildRows(screen);
    return;
  }
  const bool multiplePages = count > SHELF_CAPACITY;
  const auto positionRect = multiplePages ? screen.takeBottom(labelHeight, gap) : fui::Rect{};
  const auto body = screen.body();
  const int columns = body.width > body.height ? 4 : 2;
  const int rows = SHELF_CAPACITY / columns;
  const int rowHeight = std::max(1, (body.height - gap * (rows - 1)) / rows);
  // 3:4 covers with air around them, like printed spines on a shelf.
  const int coverHeight = std::max(1, std::min(rowHeight - labelHeight * 2 - gap * 3,
                                               (body.width - gap * (columns - 1)) / columns * 64 / 100 * 4 / 3));
  auto& n = activeNav();
  fui::ListProps paging;
  // Feed the existing atomic list-nav requests with four virtual one-pixel rows.
  // No new input owner or second set of manually overlapping touch rectangles.
  n.syncToProps(fui::Rect{0, 0, 1, SHELF_CAPACITY}, 1, 0, count, paging, 1);
  const int start = n.followPending && paging.selectedIndex >= 0
                        ? paging.selectedIndex / SHELF_CAPACITY * SHELF_CAPACITY
                        : std::min((count - 1) / SHELF_CAPACITY * SHELF_CAPACITY,
                                   (paging.topIndex + SHELF_CAPACITY - 1) / SHELF_CAPACITY * SHELF_CAPACITY);
  const int visible = std::min(SHELF_CAPACITY, count - start);
  LOG_DBG("SAM", "shelf bounds=%d,%d,%d,%d body=%d,%d,%d,%d start=%d count=%d visible=%d cover=%d", bounds.x,
          bounds.y, bounds.width, bounds.height, body.x, body.y, body.width, body.height, start, count, visible,
          coverHeight);
  if (start != shelfStart || coverHeight != shelfHeight) {
    shelfCount = visible;
    // Materialize only four bounded index records; no vector of every book/cover.
    for (int i = 0; i < visible; ++i) {
      rowTextFor(start + i, shelfTitles[i], shelfAuthors[i]);
      SamPageUi::stripBookExtension(shelfTitles[i]);
      if (multiSelect) {
        std::string path;
        const bool checked = entryPath(start + i, path) && isMultiChecked(path);
        shelfTitles[i] = (checked ? "[x] " : "[ ] ") + shelfTitles[i];
      }
      if (!entryPath(start + i, shelfPaths[i])) shelfPaths[i].clear();
      const auto& path = shelfPaths[i];
      const char* format = FsHelpers::hasEpubExtension(path)       ? "EPUB"
                           : FsHelpers::hasTxtExtension(path)      ? "TXT"
                           : FsHelpers::hasMarkdownExtension(path) ? "MD"
                           : FsHelpers::hasXtcExtension(path)      ? "XTC"
                                                                   : "";
      const auto* stats = READING_STATS.findMatchingBookForPath(path);
      if (stats)
        snprintf(shelfDetails[i].data(), shelfDetails[i].size(), tr(STR_SAM_BOOK_PROGRESS), format,
                 static_cast<unsigned>(stats->lastProgressPercent));
      else
        snprintf(shelfDetails[i].data(), shelfDetails[i].size(), tr(STR_SAM_BOOK_UNREAD), format);
      shelfCovers[i].clear();
    }
    index.close();
    // Do not loan a framebuffer that already contains the header and controls.
    // Existing thumbnail parsers use fallible temporary scratch, released per
    // book; a failed conversion leaves the cover placeholder usable.
    for (int i = 0; i < visible; ++i) {
      if (!shelfPaths[i].empty()) shelfCovers[i] = BookCoverLoader::ensureThumbnail(shelfPaths[i], coverHeight);
    }
    if (!index.open(library::libraryIndexPath())) {
      LOG_ERR("LIB", "cannot reopen shelf index");
      shelfStart = -1;
      requestUpdate();
      return;
    }
    shelfStart = start;
    shelfHeight = coverHeight;
  }
  for (int i = 0; i < visible; ++i) shelfItems[i] = fui::coverGridItem(shelfTitles[i].c_str(), start + i);
  shelfGrid = {};
  shelfGrid.items = shelfItems.data();
  shelfGrid.count = visible;
  shelfGrid.columns = columns;
  shelfGrid.rowHeight = rowHeight;
  shelfGrid.gap = shelfGrid.rowGap = gap;
  shelfGrid.cellInset = fui::Insets{0, static_cast<int16_t>(gap), 0, static_cast<int16_t>(gap)};
  shelfGrid.coverSize = fui::Size{static_cast<int16_t>(coverHeight * 3 / 4), static_cast<int16_t>(coverHeight)};
  shelfGrid.labelHeight = labelHeight;
  shelfGrid.labelGap = gap;
  shelfGrid.titleText = theme.smallText;
  shelfGrid.titleText.maxLines = 1;
  shelfGrid.cellStyles = theme.listRow;
  shelfGrid.selectedIndex = showMainTabContentSelection() ? paging.selectedIndex - start : -1;
  shelfGrid.selectionIndicator = fui::CoverGridSelectionIndicator::CoverFrame;
  shelfGrid.action = ACTION_ROW;
  shelfGrid.inputMask = fui::InputTouch | fui::InputLongPress;
  shelfGrid.minTouchSize = 0;
  shelfGrid.scrollIndicator = false;
  shelfGrid.coverPainterUserData = this;
  shelfGrid.coverPainter = [](fui::DrawTarget& target, fui::Rect rect, const fui::CoverGridItem& item, uint16_t slot,
                              void* user) {
    auto& self = *static_cast<LibraryListActivity*>(user);
    HalFile file;
    if (!self.shelfCovers[slot].empty() && Storage.openFileForRead("LIB", self.shelfCovers[slot], file)) {
      Bitmap bitmap(file);
      if (bitmap.parseHeaders() == BmpReaderError::Ok &&
          GUI.drawCoverThumbFill(self.renderer, bitmap, Rect{rect.x, rect.y, rect.width, rect.height})) {
        target.stroke(rect, fui::Paint::solid(fui::Color::Black), 1);
        return true;
      }
    }
    // The label under the cover already names the format.
    SamPageUi::generatedCover(target, rect, item.title, self.shelfAuthors[slot].c_str(), nullptr,
                                self.shelfGrid.titleText);
    return true;
  };
  fui::coverGrid(screen.frame(), body, shelfGrid);
  auto detail = theme.smallText;
  detail.align = fui::TextAlign::Center;
  for (int i = 0; i < visible; ++i) {
    const int cellWidth = (body.width - gap * (columns - 1)) / columns;
    const fui::Rect textRect{
        static_cast<int16_t>(body.x + i % columns * (cellWidth + gap)),
        static_cast<int16_t>(body.y + i / columns * (rowHeight + gap) + coverHeight + labelHeight + gap),
        static_cast<int16_t>(cellWidth), static_cast<int16_t>(labelHeight)};
    screen.target().text(textRect, shelfDetails[i].data(), detail);
  }
  n.drawnCount = count;
  n.onListRendered(start, visible, paging.selectedIndex >= start && paging.selectedIndex < start + visible);
  snprintf(position, sizeof(position), tr(STR_SAM_LIBRARY_PAGE), static_cast<unsigned>(start / SHELF_CAPACITY + 1),
           static_cast<unsigned>((count + SHELF_CAPACITY - 1) / SHELF_CAPACITY), static_cast<unsigned>(count));
  auto style = theme.smallText;
  style.align = fui::TextAlign::Right;
  if (multiplePages) screen.target().text(positionRect, position, style);
  GUI.drawSideScrollBar(renderer, Rect{body.x, body.y, body.width, body.height}, count, start, SHELF_CAPACITY);
}
#endif

// "12/69 books" at the bottom right: which book is selected, out of how many.
//
// NOT a page count. How many rows fit varies with the view (author headings
// consume band height), so a page total grows and shrinks as you scroll. The
// book position is stable by construction, and it answers the question the
// reader actually has: how far in am I, and how much is left.
void LibraryListActivity::drawPositionReadout() const {
  const int count = listCount();
  if (count <= 0) return;

  char buf[32];
  const char* positionFormat = groupsCollapsed ? tr(STR_LIBRARY_GROUP_POSITION) : tr(STR_LIBRARY_POSITION);
  snprintf(buf, sizeof(buf), positionFormat, selectedEntry() + 1, count);
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = renderer.getTextWidth(SMALL_FONT_ID, buf);
  const int x = renderer.getScreenWidth() - width - SIDE_PADDING;
  const int y = renderer.getScreenHeight() - metrics.buttonHintsHeight - renderer.getLineHeight(SMALL_FONT_ID);
  renderer.drawText(SMALL_FONT_ID, x, y, buf, true);
}

const char* LibraryListActivity::headerTitle() const {
  if (!headerSearchTitle.empty()) return headerSearchTitle.c_str();
  return degraded ? tr(STR_LIBRARY_TITLE_UNSORTED) : tr(STR_LIBRARY);
}

void LibraryListActivity::drawHoldHelp() const {
  if (mappedInput.hasTouch() || groupsCollapsed) return;
  const char* help = nullptr;
  if (tabsFocused() && !degraded)
    help = tr(STR_LIBRARY_HOLD_SORT);
  else if (!tabsFocused() && isRecentSort(sortOrder) && listCount() > 0)
    help = tr(STR_LIBRARY_HOLD_OPTIONS);  // recent rows: hold opens the row menu
  else if (!tabsFocused() && deleteEligible() && listCount() > 0)
    help = tr(STR_HOLD_OPEN_TO_DELETE);
  else if (!tabsFocused() && groupable())
    help = tr(STR_LIBRARY_HOLD_GROUPS);
  if (!help) return;

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int lineHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const int y = renderer.getScreenHeight() - metrics.buttonHintsHeight - lineHeight;
  GUI.drawHelpText(renderer, Rect{SIDE_PADDING, y, renderer.getScreenWidth() / 2 - SIDE_PADDING, lineHeight}, help);
}

// OptionPopup is a self-contained modal: it owns the whole frame (hints
// included) whenever it is up, mirroring the FileBrowser pattern.
void LibraryListActivity::render(RenderLock&& lock) {
  if (optionPopup.processRender(renderer, mappedInput)) return;
  UiTabListActivity::render(std::move(lock));
}

void LibraryListActivity::drawFooter() {
#ifdef SAMOS_LEGACY_PRODUCT
  const auto productLabels =
      mainTabButtonLabels(tr(STR_BACK), multiSelect ? tr(STR_SELECT) : tr(STR_OPEN), listCount() > 1);
  GUI.drawButtonHints(renderer, productLabels.btn1, productLabels.btn2, productLabels.btn3, productLabels.btn4);
  return;
#endif
  drawPositionReadout();
  drawHoldHelp();

  const bool backGoesHome = tabsFocused() && !groupsCollapsed && query.empty();
  const char* backLabel = backGoesHome ? tr(STR_HOME) : tr(STR_BACK);
  const char* confirmLabel = groupsCollapsed ? tr(STR_SELECT) : tr(STR_OPEN);
#ifdef SAMOS_LEGACY_PRODUCT
  constexpr bool canSearch = false;  // see openSearch()
#else
  const bool canSearch = tabsFocused() && !degraded;
#endif
  const auto labels = mappedInput.mapLabels(backLabel, tabsFocused() ? tr(STR_TOGGLE) : confirmLabel,
                                            canSearch ? tr(STR_SEARCH) : tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
