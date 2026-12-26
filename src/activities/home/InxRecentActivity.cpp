#include "InxRecentActivity.h"

#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "ReadingStatsStore.h"
#include "components/SubpageLayout.h"
#include "components/UITheme.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "components/SamHomeLayout.h"
#endif
#ifdef SAMOS_PRODUCT
#include <HalClock.h>
#include <WiFi.h>

#include "BleInput.h"
#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
#include "activities/RenderLock.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/settings/BluetoothSettingsActivity.h"
#include "activities/apps/xiaozhi/XiaozhiActivity.h"
#include "activities/settings/SamAlarmActivity.h"
#include "components/SamClockDigits.h"
#include "activities/home/SamDailyVocab.h"
#include "components/SamProfile.h"
#include "components/StatusBarSpec.h"
#include "sam/SamAudio.h"
#include "sam/SamLunar.h"
#include "sam/SamUiFont.h"
#endif
#include "components/icons/cover.h"
#include "components/themes/inx/InxTheme.h"
#include "fontIds.h"
#include "util/BookCoverLoader.h"
#include "util/ReadingStatsAnalytics.h"

namespace {
constexpr int kGap = UiHighDpiProfile::enabled ? UiHighDpiProfile::controlGap : 8;
constexpr int kPagePadding = UiHighDpiProfile::enabled ? UiHighDpiProfile::contentPadding : 18;
constexpr int kProgressHeight = 6;

const char* titleOf(const RecentBook& book) { return book.title.empty() ? book.path.c_str() : book.title.c_str(); }

bool drawRecentCover(const GfxRenderer& renderer, const Bitmap& bitmap, const Rect& bounds) {
#ifdef SAMOS_LEGACY_PRODUCT
  const auto fit = SamHomeLayout::fitBitmap(bitmap.getWidth(), bitmap.getHeight(), bounds.width, bounds.height);
  if (fit.width <= 0 || fit.height <= 0) return false;
  return renderer.drawBitmap(bitmap, bounds.x + (bounds.width - fit.width) / 2,
                             bounds.y + (bounds.height - fit.height) / 2, fit.width, fit.height);
#else
  return renderer.drawBitmapCropToFill(bitmap, bounds.x, bounds.y, bounds.width, bounds.height);
#endif
}

void drawMiniProgress(const GfxRenderer& renderer, const Rect rect, const uint8_t percent) {
  renderer.fillRect(rect.x, rect.y, rect.width, rect.height, false);
  renderer.drawRect(rect.x, rect.y, rect.width, rect.height);
  const int innerWidth = std::max(0, rect.width - 2);
  const int fillWidth = innerWidth * std::min<int>(percent, 100) / 100;
  if (fillWidth > 0) renderer.fillRect(rect.x + 1, rect.y + 1, fillWidth, std::max(0, rect.height - 2));
}

uint8_t progressOf(const ReadingBookStats* stats) { return stats ? stats->lastProgressPercent : 0; }

void drawSparseInk(const GfxRenderer& renderer, const Rect rect) {
  for (int y = rect.y; y < rect.y + rect.height; y += 2) {
    for (int x = rect.x; x < rect.x + rect.width; x += 2) renderer.drawPixel(x, y, true);
  }
}

void drawDottedSeparator(const GfxRenderer& renderer, const int x, const int y, const int width) {
  for (int px = x; px < x + width; px += 3) renderer.drawPixel(px, y, true);
}

Rect fitCoverRect(const Rect bounds) {
  const auto size = InxCoverGeometry::fit(bounds.width, bounds.height);
  return Rect{bounds.x + (bounds.width - size.width) / 2, bounds.y + (bounds.height - size.height) / 2, size.width,
              size.height};
}

void drawThickFrame(const GfxRenderer& renderer, const Rect rect, const int thickness = 3) {
  for (int inset = 0; inset < thickness; ++inset) {
    renderer.drawRect(rect.x - inset, rect.y - inset, rect.width + inset * 2, rect.height + inset * 2, true);
  }
}

void drawProgressBadge(const GfxRenderer& renderer, const Rect cover, const uint8_t progress) {
  char label[8];
  snprintf(label, sizeof(label), "%u%%", static_cast<unsigned>(progress));
  const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, label);
  const int textHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const int width = std::max(24, textWidth + 8);
  const int height = textHeight + 4;
  const int x = cover.x + cover.width - width - 2;
  const int y = cover.y + 2;
  renderer.fillRect(x, y, width, height, true);
  renderer.drawText(SMALL_FONT_ID, x + (width - textWidth) / 2, y + 2, label, false, EpdFontFamily::BOLD);
}

void drawMetric(const GfxRenderer& renderer, const int x, const int y, const char* value, const char* label,
                const int width) {
  const std::string shownValue = renderer.truncatedText(UI_12_FONT_ID, value, width, EpdFontFamily::BOLD);
  const std::string shownLabel = renderer.truncatedText(SMALL_FONT_ID, label, width);
  renderer.drawText(UI_12_FONT_ID, x, y, shownValue.c_str(), true, EpdFontFamily::BOLD);
  renderer.drawText(SMALL_FONT_ID, x, y + renderer.getLineHeight(UI_12_FONT_ID) + 4, shownLabel.c_str());
}

void drawBookText(const GfxRenderer& renderer, const RecentBook& book, const int x, const int y, const int width,
                  const bool author) {
  const std::string title = renderer.truncatedText(UI_10_FONT_ID, titleOf(book), width, EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, x, y, title.c_str(), true, EpdFontFamily::BOLD);
  if (author && !book.author.empty()) {
    const std::string subtitle = renderer.truncatedText(SMALL_FONT_ID, book.author.c_str(), width);
    renderer.drawText(SMALL_FONT_ID, x,
                      y + (UiHighDpiProfile::enabled ? renderer.getLineHeight(UI_10_FONT_ID) + 6 : 27),
                      subtitle.c_str());
  }
}
}  // namespace

void InxRecentActivity::selectMainTabContentEdge(const MainTabContentEdge edge) {
#ifdef SAMOS_PRODUCT
  selected = edge == MainTabContentEdge::First ? 0 : kSamFocusCount - 1;
  markSamDirty(SamDirty::Focus);
#else
  selected = MainTabs::contentEdgeIndex(edge, books ? static_cast<int>(books->size()) : 0);
#endif
}

InxRecentLayout InxRecentActivity::layout() const {
  const auto value = static_cast<InxRecentLayout>(SETTINGS.inxRecentLayout);
  return value < InxRecentLayout::Count ? value : InxRecentLayout::Flow;
}

Rect InxRecentActivity::contentRect() const {
  Rect content = pageContentRect();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int topInset = mainTabsAtBottom() && !hasMainTabStatusBar() ? metrics.batteryBarHeight : 0;
  content.y += topInset + metrics.verticalSpacing;
  content.height -= topInset + metrics.verticalSpacing * 2;
  if (!mainTabsAtBottom()) {
    content.height -= std::max(0, InxRecentGeometry::footerReservedHeight - metrics.buttonHintsHeight);
  }
  return content;
}

const ReadingBookStats* InxRecentActivity::statsAt(const int index) const {
  return index >= 0 && index < static_cast<int>(bookStats.size()) ? bookStats[index] : nullptr;
}

void InxRecentActivity::onEnter() {
  Activity::onEnter();
  if (RECENT_BOOKS.pruneMissing()) RECENT_BOOKS.saveToFile();
  books = &RECENT_BOOKS.getBooks();
  bookStats.fill(nullptr);
  for (size_t i = 0; i < std::min(books->size(), bookStats.size()); ++i) {
    const RecentBook& book = (*books)[i];
    bookStats[i] = READING_STATS.findMatchingBookForPath(book.path, book.title, book.author);
  }
  selected = 0;
#ifdef SAMOS_PRODUCT
  // Re-apply the system UI font family/size on every home entry: boot reaches home
  // first, and an SD font load may have rewritten the UI font bindings.
  sam::applyUiFont(renderer);
  selected = 4;  // reading card
  samDirtyMask.store(static_cast<uint8_t>(SamDirty::Full), std::memory_order_relaxed);
  samRenderedFocus = -1;
  samRenderedMinute = -1;
  samWifiState = -1;
  samNotice[0] = '\0';
  samNoticeShown = false;
  samVocab.load();
  samLoadDailyVocab();
  // BLE page-turner start is deferred to samHomeLoop() after the first
  // frame is on the panel (v1.1): starting NimBLE inside onEnter, under
  // RenderLock, must never gate or delay the first present.
  samBleStartPending = SETTINGS.bluetoothEnabled && WiFi.getMode() == WIFI_MODE_NULL;
#endif
  thumbnailHeight = 0;
  targetCoverStates.fill(CoverCacheState::Unchecked);
  fallbackCoverStates.fill(CoverCacheState::Unchecked);
#if defined(SAMOS_LEGACY_PRODUCT) && !defined(SAMOS_PRODUCT)
  if (layout() == InxRecentLayout::Flow) {
    // One optional host per live home; interaction tables/props cannot live on
    // the render stack. Borrow recents and the existing bounded cover cache.
    samHome = makeUniqueNoThrow<SamHomeUi>(renderer);
    if (samHome) {
      samHome->begin(
          *books,
          [](void* owner, int index, const Rect& bounds) {
            auto& activity = *static_cast<InxRecentActivity*>(owner);
            activity.setThumbnailHeight(activity.samHome->coverHeight());
            return activity.drawBookCover(index, bounds);  // The product host owns the title-only fallback.
          },
          this);
    } else {
      LOG_ERR("SAM", "OOM: home host; retaining original home layout");
    }
  }
#endif
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  clearCoverCaches();
#endif
  requestUpdate();
}

#ifdef SAMOS_PRODUCT
void InxRecentActivity::prepareForSleep() {
  if (samVocab.dirty()) {
    samVocab.save();
    samVocab.clearDirty();
  }
}
#endif

void InxRecentActivity::onExit() {
#ifdef SAMOS_PRODUCT
  if (samVocab.dirty()) {
    samVocab.save();
    samVocab.clearDirty();
  }
#endif
#ifdef SAMOS_LEGACY_PRODUCT
  if (samHome) samHome->closeRouting();
  samHome.reset();
#endif
  books = nullptr;
  bookStats.fill(nullptr);
  targetCoverStates.fill(CoverCacheState::Unchecked);
  fallbackCoverStates.fill(CoverCacheState::Unchecked);
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  clearCoverCaches();
#endif
  thumbnailHeight = 0;
  Activity::onExit();
}

void InxRecentActivity::openSelected() {
  if (!books || selected < 0 || selected >= static_cast<int>(books->size())) return;
  onSelectBook((*books)[selected].path);
}

void InxRecentActivity::setThumbnailHeight(const int displayHeight) {
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  const int height = std::max(0, displayHeight);
#else
  const int height = InxCoverGeometry::thumbnailHeightForCropFill(displayHeight);
#endif
  if (thumbnailHeight == height) return;
  thumbnailHeight = height;
  targetCoverStates.fill(CoverCacheState::Unchecked);
  fallbackCoverStates.fill(CoverCacheState::Unchecked);
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  clearCoverCaches();
#endif
}

#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
void InxRecentActivity::clearCoverCaches() {
  std::for_each(targetCoverCaches.begin(), targetCoverCaches.end(), [](auto& cache) { cache = {}; });
  std::for_each(fallbackCoverCaches.begin(), fallbackCoverCaches.end(), [](auto& cache) { cache = {}; });
  cachedCoverBytes = 0;
}

InxRecentActivity::CoverCacheLoadResult InxRecentActivity::tryLoadCoverCache(HalFile& file, CoverRamCache& cache) {
  if (cache.attempted) return CoverCacheLoadResult::Stream;
  cache.attempted = true;

  const size_t fileSize = file.fileSize();
  if (fileSize == 0 || fileSize > MAX_CACHED_COVER_FILE_BYTES || cachedCoverBytes > MAX_COVER_CACHE_BYTES ||
      fileSize > MAX_COVER_CACHE_BYTES - cachedCoverBytes) {
    return CoverCacheLoadResult::Stream;
  }
  if (!memory::psramHasHeadroom(fileSize, fileSize, COVER_CACHE_MAX_ALLOC_RESERVE)) {
    return CoverCacheLoadResult::Stream;
  }

  // A cover is up to 64 KB, so it cannot live on the task stack. Allocate once
  // on first use and retain it for this Activity.
  auto bytes = memory::makePsramByteBufferNoThrow(fileSize);
  if (!bytes) return CoverCacheLoadResult::Stream;
  if (!file.seek(0) || file.read(bytes.get(), fileSize) != static_cast<int>(fileSize)) {
    LOG_ERR("INX", "Short read loading cover into PSRAM (%u bytes)", static_cast<unsigned>(fileSize));
    file.seek(0);
    return CoverCacheLoadResult::Stream;
  }

  Bitmap bitmap(bytes.get(), fileSize);
  if (bitmap.parseHeaders() != BmpReaderError::Ok || bitmap.getWidth() <= 0 || bitmap.getHeight() <= 0) {
    return CoverCacheLoadResult::Invalid;
  }

  cache.bytes = std::move(bytes);
  cache.size = fileSize;
  cachedCoverBytes += fileSize;
  return CoverCacheLoadResult::Loaded;
}
#endif

#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
bool InxRecentActivity::tryDrawBookCover(const std::string& path, const Rect& bounds, CoverCacheState& state,
                                         CoverRamCache& cache) {
#else
bool InxRecentActivity::tryDrawBookCover(const std::string& path, const Rect& bounds, CoverCacheState& state) {
#endif
  switch (state) {
    case CoverCacheState::Unchecked:
      if (!Storage.exists(path.c_str())) {
        state = CoverCacheState::Missing;
        return false;
      }
      state = CoverCacheState::Ready;
      break;
    case CoverCacheState::Ready:
      break;
    case CoverCacheState::Missing:
    case CoverCacheState::Unavailable:
      return false;
  }

#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  const auto drawCached = [this, &bounds, &state, &cache] {
    Bitmap bitmap(cache.bytes.get(), cache.size);
    if (bitmap.parseHeaders() != BmpReaderError::Ok || bitmap.getWidth() <= 0 || bitmap.getHeight() <= 0) {
      cachedCoverBytes -= cache.size;
      cache = {};
      state = CoverCacheState::Missing;
      return false;
    }
    return drawRecentCover(renderer, bitmap, bounds);
  };

  if (cache.bytes) return drawCached();
#endif

  HalFile file;
  if (!Storage.openFileForRead("INX", path, file)) {
    state = CoverCacheState::Missing;
    return false;
  }

#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  switch (tryLoadCoverCache(file, cache)) {
    case CoverCacheLoadResult::Loaded:
      return drawCached();
    case CoverCacheLoadResult::Invalid:
      state = CoverCacheState::Missing;
      return false;
    case CoverCacheLoadResult::Stream:
      break;
  }
#endif

  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok || bitmap.getWidth() <= 0 || bitmap.getHeight() <= 0) {
    state = CoverCacheState::Missing;
    return false;
  }
  return drawRecentCover(renderer, bitmap, bounds);
}

namespace {
// Stored cover template, or the one derived from the book path when the
// recents entry never recorded it (older entries): an empty stored path
// used to mean the home cover was never even attempted.
std::string coverTemplatePath(const RecentBook& book) {
  return book.coverBmpPath.empty() ? BookCoverLoader::thumbTemplatePath(book.path) : book.coverBmpPath;
}
}  // namespace

bool InxRecentActivity::drawBookCover(const int bookIndex, const Rect& bounds) {
  renderer.fillRect(bounds.x, bounds.y, bounds.width, bounds.height, false);
  if (books && bookIndex >= 0 && bookIndex < static_cast<int>(books->size()) &&
      bookIndex < static_cast<int>(RecentBooksStore::MAX_RECENT_BOOKS) && thumbnailHeight > 0) {
    const RecentBook& book = (*books)[bookIndex];
    const std::string templatePath = coverTemplatePath(book);
    if (!templatePath.empty()) {
      std::string path = UITheme::getCoverThumbPath(templatePath, thumbnailHeight);
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
      if (tryDrawBookCover(path, bounds, targetCoverStates[bookIndex], targetCoverCaches[bookIndex])) return true;
#else
      if (tryDrawBookCover(path, bounds, targetCoverStates[bookIndex])) return true;
#endif
      if (templatePath.find("[HEIGHT]") != std::string::npos &&
          thumbnailHeight != InxMetrics::values.homeCoverHeight) {
        path = UITheme::getCoverThumbPath(templatePath, InxMetrics::values.homeCoverHeight);
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
        if (tryDrawBookCover(path, bounds, fallbackCoverStates[bookIndex], fallbackCoverCaches[bookIndex])) return true;
#else
        if (tryDrawBookCover(path, bounds, fallbackCoverStates[bookIndex])) return true;
#endif
      }
    }
  }

  const auto size = InxCoverGeometry::fit(bounds.width, bounds.height);
  const int x = bounds.x + (bounds.width - size.width) / 2;
  const int y = bounds.y + (bounds.height - size.height) / 2;
  renderer.drawRect(x, y, size.width, size.height, 2, true);
  renderer.fillRect(x, y + size.height / 3, size.width, size.height * 2 / 3);
  constexpr int iconSize = 32;
  renderer.drawIcon(CoverIcon, x + (size.width - iconSize) / 2, y + size.height / 6 - iconSize / 2, iconSize);
  return false;
}

bool InxRecentActivity::prepareNextMissingCover() {
  if (!books || thumbnailHeight <= 0) return false;
  const size_t count = std::min(books->size(), RecentBooksStore::MAX_RECENT_BOOKS);
  for (size_t index = 0; index < count; ++index) {
    CoverCacheState& state = targetCoverStates[index];
    switch (state) {
      case CoverCacheState::Unchecked: {
        const RecentBook& book = (*books)[index];
        const std::string templatePath = coverTemplatePath(book);
        if (templatePath.empty()) {
          state = CoverCacheState::Unavailable;
          continue;
        }
        if (book.coverBmpPath.empty()) {
          // Persist the derived template so later visits skip the derivation
          // (and other screens reading recents see a cover path too).
          RECENT_BOOKS.updateBook(book.path, book.title, book.author, templatePath);
        }
        // An empty thumbnail is the legacy failure marker, not a cover:
        // treat it as missing so ensureThumbnail can retry generation.
        HalFile cachedCover;
        state = Storage.openFileForRead("HOME", UITheme::getCoverThumbPath(templatePath, thumbnailHeight),
                                        cachedCover) &&
                        cachedCover.fileSize() > 0
                    ? CoverCacheState::Ready
                    : CoverCacheState::Missing;
        if (state == CoverCacheState::Ready) continue;
        break;
      }
      case CoverCacheState::Ready:
      case CoverCacheState::Unavailable:
        continue;
      case CoverCacheState::Missing:
        break;
    }

    renderer.displayBuffer();
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      state = BookCoverLoader::ensureThumbnail((*books)[index].path, thumbnailHeight).empty()
                  ? CoverCacheState::Unavailable
                  : CoverCacheState::Ready;
    }
    requestUpdate();
    return true;
  }
  return false;
}

#ifdef SAMOS_PRODUCT
// ---- SamOS home (home-mockup.png) -------------------------------------------
// One geometry source for drawing and touch. Refresh policy: every change is
// a single FAST (differential) refresh; focus moves redraw only the old/new
// item rects, the minute tick redraws the status+clock+tile band, and a
// notice redraws its own band. Dirty regions merge in an atomic mask (see
// SamDirty in the header) so a queued full redraw — after a pushed screen
// pops or the framebuffer was lent out for cover generation — is never
// downgraded to a partial one. No FULL/HALF refresh on this screen except
// the first frame after boot.
struct InxRecentActivity::SamLayout {
  Rect status;
  Rect clock;
  Rect tiles[4];
  Rect nickname;
  Rect readingCard;
  Rect vocabCard;
  Rect vocabButtons[3];
  Rect continueButton;
  Rect notice;
};

Rect InxRecentActivity::samContentRect() const {
  // Reclaim the shared status-bar band: SamOS home draws its own status row
  // (cat / Wi-Fi / battery) inside the content, above the dock.
  const MainTabLayout layout = mainTabLayout();
  const int top = layout.statusBar.height > 0 ? layout.statusBar.y : layout.content.y;
  return Rect{layout.content.x, top, layout.content.width, layout.content.y + layout.content.height - top};
}

InxRecentActivity::SamLayout InxRecentActivity::samLayout() const {
  const Rect content = samContentRect();
  constexpr int pad = 20;
  constexpr int gap = 8;
  const int x = content.x + pad;
  const int w = std::max(0, content.width - pad * 2);
  SamLayout layout;
  layout.status = Rect{x, content.y, w, StatusBarSpec::kHeight};  // unified 36 px band; clock row below is unmoved
  const int tileW = 92;
  const int tileH = 62;
  const int tilesX = x + w - tileW * 2 - gap;
  const int clockY = layout.status.y + layout.status.height + 6;
  for (int i = 0; i < 4; ++i) {
    layout.tiles[i] = Rect{tilesX + (i % 2) * (tileW + gap), clockY + (i / 2) * (tileH + gap), tileW, tileH};
  }
  layout.clock = Rect{x, clockY, std::max(0, tilesX - x - 12), tileH * 2 + gap};
  const int nickY = clockY + tileH * 2 + gap + 10;
  layout.nickname = Rect{x, nickY, w, 52};
  const int cardsY = nickY + layout.nickname.height + 8;
  const int cardsH = std::max(0, content.y + content.height - cardsY - 4);
  // The two big cards share all remaining height above the dock (no slack
  // pooled at the bottom): on 480x800 each card is ~229px tall, up from the
  // old fixed 202px. The second card absorbs the odd pixel.
  const int cardH = std::max(0, (cardsH - 12) / 2);
  layout.readingCard = Rect{x, cardsY, w, cardH};
  layout.vocabCard = Rect{x, cardsY + cardH + 12, w, std::max(0, cardsH - cardH - 12)};
  // Right and up (v2.3): right margin 20->10, raised 28px so its centre
  // line aligns with the first progress line (已讀 %) drawn beside it.
  layout.continueButton = Rect{layout.readingCard.x + w - 10 - 132, layout.readingCard.y + cardH - 48 - 44, 132, 44};
  const int btnW = (w - 40 - gap * 2) / 3;
  for (int i = 0; i < 3; ++i) {
    // 40px tall with an 8px bottom margin (v2.4, was 44/12): the 8px
    // reclaimed here goes to the definition block above the buttons.
    // Drawing and hit-testing both read this rect, so they stay in sync.
    layout.vocabButtons[i] = Rect{layout.vocabCard.x + 20 + i * (btnW + gap),
                                  layout.vocabCard.y + layout.vocabCard.height - 8 - 40, btnW, 40};
  }
  layout.notice = Rect{x, content.y + content.height - 44, w, 40};
  return layout;
}

namespace {
void samCard(const GfxRenderer& renderer, const Rect& rect, const bool focused) {
  renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 16, Color::White);
  renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, focused ? 3 : 2, 16, true);
}
void samFilledDot(const GfxRenderer& renderer, const int cx, const int cy, const int radius) {
  renderer.fillRoundedRect(cx - radius, cy - radius, radius * 2, radius * 2, radius, Color::Black);
}
void samCentered(const GfxRenderer& renderer, const int font, const Rect& rect, const char* text,
                 const EpdFontFamily::Style style = EpdFontFamily::REGULAR, const bool black = true) {
  const std::string shown = renderer.truncatedText(font, text, std::max(1, rect.width - 8), style);
  const int tw = renderer.getTextWidth(font, shown.c_str(), style);
  const int th = renderer.getLineHeight(font);
  renderer.drawText(font, rect.x + (rect.width - tw) / 2, rect.y + (rect.height - th) / 2, shown.c_str(), black, style);
}
// 0 = off, 1 = on/connecting, 2..5 = connected with 1..4 signal bars
// (bars = state - 1). Encoding the bar level in the state makes the home
// idle poll repaint the status icon when RSSI crosses a level, not only
// on connect/disconnect. Callers that only care about on/off test == 0.
int samWifiStateNow() {
  if (WiFi.status() == WL_CONNECTED) {
    const int rssi = WiFi.RSSI();
    const int bars = rssi >= -55 ? 4 : rssi >= -65 ? 3 : rssi >= -75 ? 2 : 1;
    return 1 + bars;
  }
  return WiFi.getMode() == WIFI_MODE_NULL ? 0 : 1;
}
}  // namespace

void InxRecentActivity::drawSamStatus(const SamLayout& layout) {
  const Rect& r = layout.status;
  renderer.fillRect(r.x, r.y, r.width, r.height, false);
  // Status icons mean "connected", nothing else (v1.4 report): the Wi-Fi
  // bars appear only while associated (1-4 filled by RSSI; the unfilled
  // remainder stays outlined so the level reads at a glance), and no icon
  // at all while off/connecting/disconnected. The Wi-Fi tile below still
  // shows on/off. Battery stays right.
  const int state = samWifiStateNow();
  const bool wifiConnected = state >= 2;
  constexpr int kBarCount = 4;
  constexpr int kBarWidth = 5;
  constexpr int kBarGap = 3;
  constexpr int kIconHeight = 18;
  // Icon centre on the shared status centre line (band + kCentreOffset,
  // StatusBarSpec.h v3.0), level with the battery cluster opposite:
  // bottom = centre + 9 = r.y + 28 in the 36 px band (was centred on
  // the band at r.y + 27, 1 px above the dropped cluster).
  const int iconBottom = r.y + StatusBarSpec::kCentreOffset + kIconHeight / 2;
  if (wifiConnected) {
    for (int i = 0; i < kBarCount; ++i) {
      const int barHeight = (i + 1) * kIconHeight / kBarCount;
      const int x = r.x + i * (kBarWidth + kBarGap);
      const int y = iconBottom - barHeight;
      if (i < state - 1) {
        renderer.fillRect(x, y, kBarWidth, barHeight, true);
      } else {
        renderer.drawRect(x, y, kBarWidth, barHeight, true);
      }
    }
  }
  // Bluetooth rune beside the Wi-Fi bars, only while a page turner is
  // connected (hidden otherwise; with Wi-Fi down it takes the left edge
  // itself instead of leaving a gap). Drawn with line primitives, not a
  // font glyph, so it cannot degrade to the missing-glyph mark. The home
  // idle poll already repaints this band (ClockBand) when
  // bleinput::isConnected() flips, so connect/disconnect shows without
  // leaving the screen.
  if (bleinput::isConnected()) {
    const int wifiWidth = kBarCount * kBarWidth + (kBarCount - 1) * kBarGap;
    const int btLeft = wifiConnected ? r.x + wifiWidth + 12 : r.x;
    const int btSpine = btLeft + 5;
    const int btRight = btLeft + 13;
    const int btTop = iconBottom - kIconHeight;
    const int btUpper = btTop + kIconHeight / 4;
    const int btLower = btTop + kIconHeight * 3 / 4;
    renderer.drawLine(btSpine, btTop, btSpine, iconBottom, 2, true);        // spine
    renderer.drawLine(btSpine, btTop, btRight, btUpper, 2, true);           // upper triangle top edge
    renderer.drawLine(btRight, btUpper, btLeft, btLower, 2, true);          // diagonal down-left
    renderer.drawLine(btLeft, btUpper, btRight, btLower, 2, true);          // diagonal down-right
    renderer.drawLine(btRight, btLower, btSpine, iconBottom, 2, true);      // lower triangle bottom edge
  }
  // Unified status chrome (StatusBarSpec.h, v2.7): the 28x17 glyph and
  // UI_10 percentage Home pioneered in v2.4 are now the system-wide
  // spec. drawBatteryRight draws the icon at rect.y + 8 (v3.0 cluster
  // drop) and centres the percentage ink on it, hence rect.y = r.y + 3
  // puts the icon at r.y + 11..28 inside the 36 px band, centre line
  // r.y + 19, matching the FUI header and the icons opposite.
  // The outline's cap pixel sits at
  // rect.x + width, so reserve that extra pixel to keep the whole icon
  // inside the row's right edge (20 px from the screen edge).
  // v3.1: alarm time centred in the home status band (moved from
  // after the lunar date below the big clock), ink on the shared
  // centre line, level with the icons/battery.
  if (SETTINGS.samAlarmEnabled) {
    char alarm[32];
    snprintf(alarm, sizeof(alarm), "%s %02u:%02u", tr(STR_SAM_ALARM),
             static_cast<unsigned>(SETTINGS.samAlarmHour), static_cast<unsigned>(SETTINGS.samAlarmMinute));
    const int aw = renderer.getTextWidth(StatusBarSpec::kFontId, alarm);
    renderer.drawText(StatusBarSpec::kFontId, r.x + (r.width - aw) / 2,
                      GUI.statusTextY(renderer, StatusBarSpec::kFontId, alarm, r.y + StatusBarSpec::kCentreOffset),
                      alarm);
  }
  GUI.drawBatteryRight(renderer,
                       Rect{r.x + r.width - StatusBarSpec::kBatteryWidth - 1, r.y + StatusBarSpec::kTextTopOffset,
                            StatusBarSpec::kBatteryWidth, StatusBarSpec::kBatteryHeight},
                       SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS,
                       StatusBarSpec::kFontId);
}

void InxRecentActivity::drawSamClock(const SamLayout& layout) {
  const Rect& r = layout.clock;
  renderer.fillRect(r.x, r.y, r.width, r.height, false);
  std::tm local{};
  char clock[8] = "--:--";
  char date[48] = "";
  if (halClock.localTime(local)) {
    snprintf(clock, sizeof(clock), "%02d:%02d", local.tm_hour, local.tm_min);
    static constexpr StrId weekdays[] = {StrId::STR_SAM_WEEKDAY_SUN, StrId::STR_SAM_WEEKDAY_MON,
                                         StrId::STR_SAM_WEEKDAY_TUE, StrId::STR_SAM_WEEKDAY_WED,
                                         StrId::STR_SAM_WEEKDAY_THU, StrId::STR_SAM_WEEKDAY_FRI,
                                         StrId::STR_SAM_WEEKDAY_SAT};
    snprintf(date, sizeof(date), tr(STR_SAM_HOME_DATE), static_cast<unsigned>(local.tm_mon + 1),
             static_cast<unsigned>(local.tm_mday), I18N.get(weekdays[std::clamp(local.tm_wday, 0, 6)]));
    samRenderedMinute = local.tm_hour * 60 + local.tm_min;
  } else {
    snprintf(date, sizeof(date), "%s", tr(STR_SAM_DATE_UNSET));
    samRenderedMinute = -1;
  }
  constexpr int kClockScale = 50;  // cap height 56, "18:22" about 198 px wide
  SamClockDigits::drawBw(renderer, r.x, r.y + 4, clock, kClockScale);
  const int dateY = r.y + 4 + SamClockDigits::capHeightBw(kClockScale) + 8;
  renderer.drawText(UI_12_FONT_ID, r.x + 2, dateY, date, true, EpdFontFamily::BOLD);
  // Lunar date beside the Gregorian date. The alarm time moved to
  // the status band centre (v3.1) and no longer follows the lunar
  // date here. Tapping the clock opens the alarm.
  char lunar[24] = "";
  if (halClock.localTime(local)) sam::formatLunarDate(local, lunar, sizeof(lunar));
  char sub[64] = "";
  snprintf(sub, sizeof(sub), "%s", lunar);
  if (sub[0]) {
    renderer.drawText(UI_10_FONT_ID, r.x + 2, dateY + renderer.getLineHeight(UI_12_FONT_ID) + 2, sub, true);
  }
}

void InxRecentActivity::drawSamTile(const SamLayout& layout, const int index, const bool focused) {
  // v3.11: rounded-rectangle frame, thin-line icon only (no label), icon
  // centred in the frame. The tile rect itself is unchanged, so the clock
  // on the left, the nickname/phrase row below, and the touch hit rects
  // all keep their layout. Recorder dot and Wi-Fi slash are kept.
  // v3.12: icons enlarged again (radius 20 -> 26, fixed sub-sizes scaled
  // with it). Every icon now spans ~36-40px tall inside the 62px frame,
  // keeping >=10px clear of the frame lines top/bottom and >=14px at the
  // sides (Wi-Fi, the widest) — bigger, but never touching the border.
  const Rect& r = layout.tiles[index];
  renderer.fillRect(r.x, r.y, r.width, r.height, false);
  renderer.fillRoundedRect(r.x, r.y, r.width, r.height, 14, Color::White);
  renderer.drawRoundedRect(r.x, r.y, r.width, r.height, focused ? 3 : 2, 14, true);
  const int cx = r.x + r.width / 2;
  const int cy = r.y + r.height / 2;  // icon centre, frame centre (no label band)
  const int radius = 26;              // icon extent inside the 92x62 frame
  constexpr int kStroke = 2;          // thin line weight for every icon
  switch (index) {
    case 0: {  // Wi-Fi: fan arcs over a dot (x cx+-32, y cy-18..cy+19)
      const int dotY = cy + radius / 2 + 1;
      for (const int arcR : {12, 22, 32}) {
        renderer.drawArc(arcR, cx, dotY, -1, -1, kStroke, true);
        renderer.drawArc(arcR, cx, dotY, 1, -1, kStroke, true);
      }
      samFilledDot(renderer, cx, dotY + 2, 3);
      if (samWifiStateNow() == 0) {
        const int d = radius * 3 / 5;
        renderer.drawLine(cx - d, cy + d, cx + d, cy - d, kStroke, true);
      }
      break;
    }
    case 1: {  // Xiaozhi AI: robot head outline with ears and antenna (y cy-21..cy+19)
      const int headW = radius * 4 / 3;
      const int headH = radius;
      const int headX = cx - headW / 2;
      const int headY = cy - headH / 2 + 6;
      // Antenna: stem plus ball, clear of the frame.
      renderer.drawLine(cx, headY, cx, headY - radius / 3, kStroke, true);
      samFilledDot(renderer, cx, headY - radius / 3 - 3, 3);
      // Ears: outline tabs on both sides of the head.
      renderer.drawRoundedRect(headX - 7, cy - 4, 7, radius * 2 / 3, kStroke, 3, true);
      renderer.drawRoundedRect(headX + headW, cy - 4, 7, radius * 2 / 3, kStroke, 3, true);
      renderer.drawRoundedRect(headX, headY, headW, headH, kStroke, 8, true);
      samFilledDot(renderer, cx - headW / 4, cy + 3, 3);
      samFilledDot(renderer, cx + headW / 4, cy + 3, 3);
      // Mouth: small lower arc.
      renderer.drawArc(7, cx, cy + headH / 4, -1, 1, kStroke, true);
      renderer.drawArc(7, cx, cy + headH / 4, 1, 1, kStroke, true);
      break;
    }
    case 2: {  // Music: eighth note outline (y cy-19..cy+17)
      const int headCx = cx - radius / 4;
      const int headCy = cy + radius * 2 / 5;
      renderer.drawRoundedRect(headCx - 10, headCy - 7, 20, 14, kStroke, 7, true);
      const int stemX = headCx + 8;
      const int stemTop = cy - radius * 3 / 4;
      renderer.drawLine(stemX, stemTop, stemX, headCy, kStroke, true);
      const int flagXs[] = {stemX, stemX + radius * 3 / 5, stemX + radius * 3 / 5, stemX};
      const int flagYs[] = {stemTop, stemTop + 5, stemTop + radius * 3 / 5, stemTop + radius * 2 / 5};
      for (int i = 0; i < 4; ++i) {
        renderer.drawLine(flagXs[i], flagYs[i], flagXs[(i + 1) % 4], flagYs[(i + 1) % 4], kStroke, true);
      }
      break;
    }
    default: {  // Recorder: microphone outline in its cradle (y cy-18..cy+18)
      renderer.drawRoundedRect(cx - 8, cy - 18, 16, 28, kStroke, 8, true);
      renderer.drawLine(cx - 4, cy - 9, cx + 4, cy - 9, kStroke, true);
      const int cradleR = 17;
      renderer.drawArc(cradleR, cx, cy - 5, -1, 1, kStroke, true);
      renderer.drawArc(cradleR, cx, cy - 5, 1, 1, kStroke, true);
      const int stemY = cy - 5 + cradleR;
      renderer.drawLine(cx, stemY, cx, stemY + 6, kStroke, true);
      renderer.drawLine(cx - 13, stemY + 6, cx + 13, stemY + 6, kStroke, true);
      if (sam::SamAudio::instance().isRecording()) {
        samFilledDot(renderer, r.x + r.width - 11, r.y + 11, 4);
      }
      break;
    }
  }
}

void InxRecentActivity::drawSamNickname(const SamLayout& layout) {
  const Rect& r = layout.nickname;
  renderer.fillRect(r.x, r.y, r.width, r.height, false);
  const bool nicknameSet = SETTINGS.samNickname[0] != '\0';
  const char* name = nicknameSet ? SamProfile::nickname() : tr(STR_SAM_NICKNAME_UNSET);
  // Nickname centred in the blank box right of the lunar date. Drawn
  // with the 16pt SamOS CJK face (v2.4): NOTOSANS_18 under the INX theme
  // swaps its data to the 12pt CJK subset, so Chinese nicknames never
  // actually grew in v2.3. SAM_XZ is a single regular face (no bold).
  // The box widens leftwards to 148px — four 16pt CJK glyphs at ~33px
  // each — while its right edge stays at the old 58% mark and always
  // keeps 12px clear of the right-aligned home phrase, so a long
  // nickname truncates inside the box and never squeezes the phrase.
  const char* phrase = SamProfile::homePhrase();
  const std::string shownPhrase = renderer.truncatedText(UI_10_FONT_ID, phrase, r.width * 42 / 100);
  const int pw = renderer.getTextWidth(UI_10_FONT_ID, shownPhrase.c_str());
  constexpr int kNicknameBoxW = 148;
  const int boxRight = r.x + std::min(r.width * 58 / 100, r.width - pw - 12);
  const int boxX = std::max(r.x, boxRight - kNicknameBoxW);
  const int boxW = std::max(0, boxRight - boxX);
  const std::string shown = renderer.truncatedText(sam::SAM_XZ_FONT_ID, name, boxW);
  const int nameW = renderer.getTextWidth(sam::SAM_XZ_FONT_ID, shown.c_str());
  renderer.drawText(sam::SAM_XZ_FONT_ID, boxX + std::max(0, (boxW - nameW) / 2),
                    r.y + std::max(0, (r.height - renderer.getLineHeight(sam::SAM_XZ_FONT_ID)) / 2), shown.c_str(),
                    true);
  renderer.drawText(UI_10_FONT_ID, r.x + r.width - pw,
                    r.y + (r.height - renderer.getLineHeight(UI_10_FONT_ID)) / 2, shownPhrase.c_str());
}

void InxRecentActivity::drawSamReadingCard(const SamLayout& layout, const bool focused) {
  const Rect& r = layout.readingCard;
  samCard(renderer, r, focused);
  const int pad = 20;
  renderer.drawText(UI_12_FONT_ID, r.x + pad, r.y + 14, tr(STR_SAM_CURRENT_READING), true, EpdFontFamily::BOLD);
  const int coverH = std::max(0, r.height - 14 - renderer.getLineHeight(UI_12_FONT_ID) - 28);
  const int coverW = coverH * 3 / 4;
  const Rect cover{r.x + pad, r.y + r.height - 16 - coverH, coverW, coverH};
  const int textX = cover.x + coverW + 20;
  const int textW = std::max(0, r.x + r.width - pad - textX);
  if (!books || books->empty()) {
    renderer.drawRect(cover.x, cover.y, cover.width, cover.height, 2, true);
    samCentered(renderer, UI_12_FONT_ID, Rect{textX, cover.y, textW, coverH / 2}, tr(STR_SAM_NO_BOOK));
    const Rect& btn = layout.continueButton;
    renderer.fillRoundedRect(btn.x, btn.y, btn.width, btn.height, btn.height / 2, Color::Black);
    samCentered(renderer, UI_12_FONT_ID, btn, tr(STR_SAM_GO_LIBRARY), EpdFontFamily::BOLD, false);
    return;
  }
  const RecentBook& book = (*books)[0];
  setThumbnailHeight(coverH);
  if (!drawBookCover(0, cover)) {
    // Generated cover: title text on paper inside the frame.
    renderer.fillRect(cover.x + 2, cover.y + 2, cover.width - 4, cover.height - 4, false);
    const std::string title = renderer.truncatedText(SMALL_FONT_ID, titleOf(book), cover.width - 16, EpdFontFamily::BOLD);
    const int tw = renderer.getTextWidth(SMALL_FONT_ID, title.c_str(), EpdFontFamily::BOLD);
    renderer.drawText(SMALL_FONT_ID, cover.x + (cover.width - tw) / 2, cover.y + cover.height / 3, title.c_str(), true,
                      EpdFontFamily::BOLD);
  }
  renderer.drawRoundedRect(cover.x, cover.y, cover.width, cover.height, 2, 8, true);
  // Long titles shrink a step at a time before truncating (mockup rule).
  const int titleFonts[] = {UI_12_FONT_ID, UI_10_FONT_ID, SMALL_FONT_ID};
  int titleFont = SMALL_FONT_ID;
  for (const int font : titleFonts) {
    titleFont = font;
    if (renderer.getTextWidth(font, titleOf(book), EpdFontFamily::BOLD) <= textW) break;
  }
  const std::string title = renderer.truncatedText(titleFont, titleOf(book), textW, EpdFontFamily::BOLD);
  int ty = cover.y + 2;
  renderer.drawText(titleFont, textX, ty, title.c_str(), true, EpdFontFamily::BOLD);
  ty += renderer.getLineHeight(titleFont) + 6;
  if (!book.author.empty()) {
    const std::string author = renderer.truncatedText(UI_12_FONT_ID, book.author.c_str(), textW);
    renderer.drawText(UI_12_FONT_ID, textX, ty, author.c_str());
    ty += renderer.getLineHeight(UI_12_FONT_ID) + 12;
  }
  const ReadingBookStats* stats = statsAt(0);
  const int percent = stats ? stats->lastProgressPercent : 0;
  const unsigned minutes = stats ? static_cast<unsigned>(stats->totalReadingMs / 60000) : 0;
  const int barY = std::max(ty, layout.continueButton.y - 40);
  const int barH = 12;
  renderer.fillRoundedRect(textX, barY, textW, barH, barH / 2, Color::White);
  renderer.drawRoundedRect(textX, barY, textW, barH, 1, barH / 2, true);
  const int fillW = textW * std::clamp(percent, 0, 100) / 100;
  if (fillW > 0) renderer.fillRoundedRect(textX, barY, fillW, barH, barH / 2, Color::Black);
  char progress[64];
  snprintf(progress, sizeof(progress), tr(STR_SAM_READ_PROGRESS), static_cast<unsigned>(percent), minutes);
  // Auto-shrink instead of truncating (v1.6 report): step the font down
  // until the whole "已讀 % · 累計 N 分鐘" line fits left of the continue
  // button; never an ellipsis. The three UI ids stay in descending size
  // order under every system-font-size binding (SamUiFont). If even the
  // smallest size is too wide (very large minute counts / extra-large
  // system font), split at the separator into two small lines centred on
  // the button band rather than clipping either half.
  const int progressWidth = std::max(1, layout.continueButton.x - textX - 12);
  const int progressFonts[] = {UI_12_FONT_ID, UI_10_FONT_ID, SMALL_FONT_ID};
  int progressFont = SMALL_FONT_ID;
  bool progressFits = false;
  for (const int font : progressFonts) {
    progressFont = font;
    if (renderer.getTextWidth(font, progress) <= progressWidth) {
      progressFits = true;
      break;
    }
  }
  if (progressFits) {
    const int lineHeight = renderer.getLineHeight(progressFont);
    renderer.drawText(progressFont, textX,
                      layout.continueButton.y + std::max(0, (layout.continueButton.height - lineHeight) / 2),
                      progress);
  } else {
    std::string first = progress;
    std::string second;
    const size_t separator = first.find(" \xC2\xB7 ");  // " · " (zh-TW)
    const size_t dash = separator == std::string::npos ? first.find(" - ") : separator;
    if (dash != std::string::npos) {
      second = first.substr(dash + (separator == std::string::npos ? 3 : 4));
      first.resize(dash);
    }
    const int lineHeight = renderer.getLineHeight(SMALL_FONT_ID);
    // First line (已讀 %) level with the continue button (v2.3); the
    // minutes line follows below it, clear of the progress bar above.
    const int blockY = std::max(barY + barH + 4,
                                layout.continueButton.y + (layout.continueButton.height - lineHeight) / 2);
    renderer.drawText(SMALL_FONT_ID, textX, blockY, first.c_str());
    if (!second.empty()) renderer.drawText(SMALL_FONT_ID, textX, blockY + lineHeight + 2, second.c_str());
  }
  const Rect& btn = layout.continueButton;
  renderer.fillRoundedRect(btn.x, btn.y, btn.width, btn.height, btn.height / 2, Color::Black);
  samCentered(renderer, UI_12_FONT_ID, btn, tr(STR_SAM_CONTINUE_READ), EpdFontFamily::BOLD, false);
}

namespace {
// Daily-word anchor beside the vocabulary book itself, so swapping the
// SD card swaps the sequence with the words. Format: "<day> <index>\n"
// (day = local days since 1970-01-01, SamDailyVocab.h). A missing or
// unreadable anchor starts at the first word; a vocab file that shrank
// wraps the stored index back into range.
constexpr const char* kDailyVocabPath = "/samos/vocab_daily.txt";

int64_t samTodayNumber() {
  std::tm local{};
  if (!halClock.localTime(local)) return -1;
  return samDailyVocab::daysFromCivil(local.tm_year + 1900, static_cast<unsigned>(local.tm_mon + 1),
                                      static_cast<unsigned>(local.tm_mday));
}
}  // namespace

void InxRecentActivity::samSaveDailyVocab() const {
  if (samVocabDay < 0 || samVocabIndex < 0) return;
  char text[40];
  snprintf(text, sizeof(text), "%lld %d\n", static_cast<long long>(samVocabDay), samVocabIndex);
  if (!Storage.writeFile(kDailyVocabPath, text)) LOG_ERR("SAMOS", "cannot save daily vocab anchor");
}

void InxRecentActivity::samLoadDailyVocab() {
  const int count = static_cast<int>(samVocab.entries().size());
  samVocabIndex = count > 0 ? 0 : -1;
  samVocabDay = samTodayNumber();
  char buffer[48] = {};
  const size_t read = Storage.readFileToBuffer(kDailyVocabPath, buffer, sizeof(buffer) - 1, sizeof(buffer) - 1);
  long long storedDay = -1;
  int storedIndex = -1;
  if (read > 0 && sscanf(buffer, "%lld %d", &storedDay, &storedIndex) == 2 && storedIndex >= 0 && count > 0) {
    // One word per elapsed day, in file order, wrapping. A clock moved
    // backwards keeps the stored word and day, so correcting it forwards
    // again does not advance twice.
    const int64_t elapsed = samVocabDay > storedDay ? samVocabDay - storedDay : 0;
    samVocabIndex = samDailyVocab::advanceIndex(storedIndex, count, elapsed);
    if (samVocabDay < storedDay) samVocabDay = storedDay;
  }
  samSaveDailyVocab();
}

bool InxRecentActivity::samRefreshDailyVocab() {
  const int64_t today = samTodayNumber();
  if (today < 0 || samVocabDay < 0 || today <= samVocabDay) return false;
  const int count = static_cast<int>(samVocab.entries().size());
  if (count > 0 && samVocabIndex >= 0) {
    samVocabIndex = samDailyVocab::advanceIndex(samVocabIndex, count, today - samVocabDay);
  }
  samVocabDay = today;
  samSaveDailyVocab();
  return true;
}

void InxRecentActivity::drawSamVocabCard(const SamLayout& layout, const bool focused) {
  const Rect& r = layout.vocabCard;
  samCard(renderer, r, focused);
  const int pad = 20;
  // 每日一字 (v2.9): header at +6 and the word block top-pinned under it
  // (was centred, head UI_12 / reading+definition UI_10, leaving ~20px
  // of slack pooled above the headword). The block runs to 8px above
  // the buttons; the card rect and the 40px buttons in samLayout() are
  // unchanged, so the home layout does not move.
  renderer.drawText(UI_12_FONT_ID, r.x + pad, r.y + 6, tr(STR_SAM_VOCAB_REVIEW), true, EpdFontFamily::BOLD);
  // Daily-word position in the vocab file, e.g. "1082/2817" (v2.7),
  // right-aligned on the header line where the speaker icon used to sit.
  {
    const int total = static_cast<int>(samVocab.entries().size());
    const int shown = samVocabIndex >= 0 && samVocabIndex < total ? samVocabIndex + 1 : 0;
    char indexText[24];
    snprintf(indexText, sizeof(indexText), "%d/%d", shown, total);
    const int indexWidth = renderer.getTextWidth(UI_10_FONT_ID, indexText);
    renderer.drawText(UI_10_FONT_ID, r.x + r.width - pad - indexWidth,
                      r.y + 6 + std::max(0, (renderer.getLineHeight(UI_12_FONT_ID) -
                                              renderer.getLineHeight(UI_10_FONT_ID)) /
                                                 2),
                      indexText);
  }
  // Content area starts flush with the header's bottom edge and lines
  // stack by fixed steps sized to the glyph ink — fractional rects
  // shorter than the glyphs made head/reading/definition overlap.
  const int blockTop = r.y + 6 + renderer.getLineHeight(UI_12_FONT_ID);
  const int blockBottom = layout.vocabButtons[0].y - 8;
  const int blockH = std::max(0, blockBottom - blockTop);
  // Enlarged four lines (v2.9): headword in the 16pt SamOS CJK face
  // (SAM_XZ, same charset as the UI faces, regular only — no bold),
  // reading + up to two definition lines in UI_12 (was UI_10). At the
  // extra-large system size UI_12 rebinds to 16pt (line height 45) and
  // four lines no longer fit above the buttons, so the reading /
  // definition drop to UI_10 there — which that size rebinds to 14pt,
  // still larger than the old UI_10. Steps are capped near the ink
  // height (16pt ink ~33px, 12pt ~24px) and floored so the small
  // system size keeps the same airy stack: default size is
  // 42 + 32*3 = 138px inside the ~138px block (440x~229 card, header
  // 6+29, buttons top at height-48, block bottom 8px above them, so
  // the last line's descenders stay clear of the buttons).
  const int headFont = sam::SAM_XZ_FONT_ID;
  const int lineFont = renderer.getLineHeight(UI_12_FONT_ID) > 36 ? UI_10_FONT_ID : UI_12_FONT_ID;
  const int headStep = std::min(renderer.getLineHeight(headFont), 42);
  const int lineStep = std::clamp(renderer.getLineHeight(lineFont) + 3, 30, 34);
  const bool hasWord = samVocabIndex >= 0 && samVocabIndex < static_cast<int>(samVocab.entries().size());
  const auto centeredLine = [&](const int font, const int y, const char* text,
                                const EpdFontFamily::Style style = EpdFontFamily::REGULAR) {
    const std::string shown = renderer.truncatedText(font, text, r.width - pad * 2, style);
    const int tw = renderer.getTextWidth(font, shown.c_str(), style);
    renderer.drawText(font, r.x + (r.width - tw) / 2, y, shown.c_str(), true, style);
  };
  if (hasWord) {
    const auto& entry = samVocab.entries()[static_cast<size_t>(samVocabIndex)];
    int headH = headStep;
    int readH = entry.reading.empty() ? 0 : lineStep;
    int defH = lineStep;
    // Definition wraps to at most two lines (manual UTF-8 wrap: the
    // renderer's wrappedText treats a spaceless CJK run as one word).
    std::string definition = entry.definition;
    const size_t newline = definition.find('\n');
    if (newline != std::string::npos) definition.resize(newline);
    std::string defLines[2];
    {
      const int maxW = r.width - pad * 2;
      size_t i = 0;
      int line = 0;
      while (i < definition.size() && line < 2) {
        size_t j = i;
        size_t lastFit = i;
        while (j < definition.size()) {
          size_t next = j + 1;
          while (next < definition.size() && (static_cast<unsigned char>(definition[next]) & 0xC0) == 0x80) ++next;
          if (renderer.getTextWidth(lineFont, definition.substr(i, next - i).c_str()) > maxW) break;
          lastFit = next;
          j = next;
        }
        if (lastFit == i) lastFit = std::min(definition.size(), i + 1);
        defLines[line++] = definition.substr(i, lastFit - i);
        i = lastFit;
      }
      if (i < definition.size() && line == 2) {
        defLines[1] = renderer.truncatedText(lineFont, (defLines[1] + definition.substr(i)).c_str(), maxW);
      }
    }
    const int defCount = defLines[1].empty() ? 1 : 2;
    int totalH = headH + readH + defH * defCount;
    if (totalH > blockH && totalH > 0) {
      // Short-card safeguard: shrink every step proportionally so the
      // stack still ends above the buttons instead of running under
      // them (the 8px gap below the block absorbs the last line's ink
      // overhang). Lines may touch at this extreme, never hide.
      headH = std::max(1, headH * blockH / totalH);
      readH = readH > 0 ? std::max(1, readH * blockH / totalH) : 0;
      defH = std::max(1, defH * blockH / totalH);
      totalH = headH + readH + defH * defCount;
      while (totalH > blockH && defH > 1) {
        --defH;
        totalH -= defCount;
      }
    }
    // Top-pinned (v2.9, was centred): the stack starts right under the
    // header whatever the line count, and the shrink above guarantees
    // it still ends at or above blockBottom, clear of the buttons.
    int y = blockTop + std::min(2, std::max(0, blockH - totalH));
    centeredLine(headFont, y, entry.head.c_str());
    y += headH;
    if (readH > 0) {
      centeredLine(lineFont, y, entry.reading.c_str());
      y += readH;
    }
    for (int i = 0; i < defCount; ++i) {
      centeredLine(lineFont, y, defLines[i].c_str());
      y += defH;
    }
  } else {
    const int headH = headStep;
    const int y = blockTop + std::min(12, std::max(0, blockH - headH - lineStep));
    centeredLine(headFont, y, tr(STR_SAM_VOCAB_EMPTY));
    centeredLine(lineFont, y + headH, tr(STR_SAM_VOCAB_EMPTY_HINT));
  }
  const char* labels[3] = {tr(STR_SAM_PREV_WORD), tr(STR_SAM_PRONOUNCE), tr(STR_SAM_NEXT_WORD)};
  const bool pronounceEnabled =
      hasWord && sam::SamDict::isEnglishWord(samVocab.entries()[static_cast<size_t>(samVocabIndex)].head);
  for (int i = 0; i < 3; ++i) {
    const Rect& btn = layout.vocabButtons[i];
    // Pronunciation clips exist for English entries only; the button
    // still answers a tap with a notice (samPlayVocabPronunciation).
    const bool enabled = i == 1 ? pronounceEnabled : hasWord;
    renderer.fillRoundedRect(btn.x, btn.y, btn.width, btn.height, btn.height / 2, Color::White);
    renderer.drawRoundedRect(btn.x, btn.y, btn.width, btn.height, enabled && focused ? 3 : 2, btn.height / 2, true);
    samCentered(renderer, UI_12_FONT_ID, btn, labels[i], enabled ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    if (!enabled) {
      // Dither the disabled buttons so they read as unavailable in 1-bit.
      for (int py = btn.y + 3; py < btn.y + btn.height - 3; py += 3)
        for (int px = btn.x + 6 + (py % 6 == 0 ? 0 : 2); px < btn.x + btn.width - 6; px += 4)
          renderer.drawPixel(px, py, false);
    }
  }
}

void InxRecentActivity::samCycleVocab(const int delta) {
  const int count = static_cast<int>(samVocab.entries().size());
  if (count == 0 || samVocabIndex < 0) return;
  samVocab.markReviewed(static_cast<size_t>(samVocabIndex), sam::nowUnix());
  samVocabIndex = samDailyVocab::advanceIndex(samVocabIndex, count, delta);
  // Browsing re-anchors the daily word: tomorrow continues from here.
  if (samVocabDay < 0) samVocabDay = samTodayNumber();
  samSaveDailyVocab();
  selected = 5;
  markSamDirty(SamDirty::VocabCard);
  requestUpdate();
}

void InxRecentActivity::samPlayVocabPronunciation() {
  if (samVocabIndex < 0 || samVocabIndex >= static_cast<int>(samVocab.entries().size())) return;
  const std::string& head = samVocab.entries()[static_cast<size_t>(samVocabIndex)].head;
  if (!sam::SamDict::isEnglishWord(head)) {
    samShowNotice(tr(STR_SAM_DICT_NO_PRON_WORD));
    return;
  }
  // Same mechanism as DictionaryActivity::playPronunciation: ignore repeat
  // taps while the clip plays, stop first so extractToTemp never rewrites
  // the temp MP3 under a decoder, one-shot Recording kind (never advances
  // the music playlist), minVolume 40 so it is audible at music volume 0.
  auto& audio = sam::SamAudio::instance();
  if (audio.state() == sam::PlayState::Playing && audio.kind() == sam::PlayKind::Recording &&
      audio.currentName() == "pron_tmp") {
    return;
  }
  if (audio.state() != sam::PlayState::Idle) audio.stopPlayback();
  const std::string path = sam::SamPron::extractToTemp(head);
  if (path.empty()) {
    // Data-side failure, same distinction as DictionaryActivity.
    if (!sam::SamPron::packAvailable()) {
      samShowNotice(tr(STR_SAM_DICT_NO_PRON_PACK));
    } else if (!sam::SamPron::has(head)) {
      samShowNotice(tr(STR_SAM_DICT_NO_PRON_WORD));
    } else {
      samShowNotice(tr(STR_SAM_DICT_PRON_FAILED));
    }
  } else if (!audio.playPath(path, sam::PlayKind::Recording, -1, 40)) {
    // One retry after a full stop: a just-stopped clip can leave the
    // speaker claim mid-teardown and fail the first start (v2.3).
    audio.stopPlayback();
    if (!audio.playPath(path, sam::PlayKind::Recording, -1, 40)) {
      samShowNotice(tr(STR_SAM_DICT_PRON_FAILED));
    }
  }
}

void InxRecentActivity::drawSamNotice(const SamLayout& layout) {
  const Rect& r = layout.notice;
  if (samNotice[0] == '\0') {
    // Restore the card area the notice covered.
    drawSamVocabCard(layout, showMainTabContentSelection() && selected == 5);
    return;
  }
  renderer.fillRoundedRect(r.x, r.y, r.width, r.height, 12, Color::Black);
  samCentered(renderer, UI_10_FONT_ID, r, samNotice, EpdFontFamily::BOLD, false);
}

void InxRecentActivity::drawSamFocusItem(const SamLayout& layout, const int index, const bool focused) {
  if (index < 4) {
    drawSamTile(layout, index, focused);
  } else if (index == 4) {
    drawSamReadingCard(layout, focused);
  } else if (index == 5) {
    drawSamVocabCard(layout, focused);
  } else {
    const Rect& r = layout.clock;
    renderer.fillRect(r.x - 8, r.y - 6, r.width + 16, r.height + 12, false);  // erase any focus frame
    drawSamClock(layout);
    if (focused) renderer.drawRoundedRect(r.x - 6, r.y - 4, r.width + 12, r.height + 8, 3, 16, true);
  }
  if (samNoticeShown) drawSamNotice(layout);
}

void InxRecentActivity::renderSamHome() {
  const SamLayout layout = samLayout();
  const bool showFocus = showMainTabContentSelection();
  const int focus = std::clamp(selected, 0, kSamFocusCount - 1);
  // Consume every queued region at once. Marks landing during this render
  // stay in the mask for the render their requestUpdate() queues, and a
  // queued Full can never be downgraded by a partial mark that arrives
  // while it waits (see SamDirty in the header).
  const uint8_t dirty = samDirtyMask.exchange(0, std::memory_order_relaxed);
  const auto has = [dirty](const SamDirty bit) { return (dirty & static_cast<uint8_t>(bit)) != 0; };

  if (!has(SamDirty::Full) && samRenderedFocus >= 0) {
    // Partial redraws assume the framebuffer still holds the last home
    // frame; that is only sound because every path that replaces it (pushed
    // screen pop, cover-generation loan) queues the sticky Full bit.
    if (has(SamDirty::ClockBand)) {
      drawSamStatus(layout);
      drawSamClock(layout);
      if (showFocus && focus == 6) {
        const Rect& r = layout.clock;
        renderer.drawRoundedRect(r.x - 6, r.y - 4, r.width + 12, r.height + 8, 3, 16, true);
      }
      drawSamTile(layout, 0, showFocus && focus == 0);
      drawSamTile(layout, 1, showFocus && focus == 1);
    }
    if (has(SamDirty::VocabCard)) {
      if (samRenderedFocus != focus) drawSamFocusItem(layout, samRenderedFocus, false);
      drawSamVocabCard(layout, showFocus && focus == 5);
    }
    // A bare requestUpdate() (main-tab focus moving between dock and
    // content) marks no region but flips the focus ring's visibility.
    if (has(SamDirty::Focus) || samRenderedFocus != focus || samRenderedShowFocus != showFocus) {
      if (samRenderedFocus != focus) drawSamFocusItem(layout, samRenderedFocus, false);
      drawSamFocusItem(layout, focus, showFocus);
    }
    if (has(SamDirty::Notice)) drawSamNotice(layout);
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    renderer.clearScreen();
    GUI.drawMainTabBar(renderer, mainTabLayout().tabBar, MainTab::Recent);
    drawSamStatus(layout);
    drawSamClock(layout);
    if (showFocus && focus == 6) {
      const Rect& r = layout.clock;
      renderer.drawRoundedRect(r.x - 6, r.y - 4, r.width + 12, r.height + 8, 3, 16, true);
    }
    for (int i = 0; i < 4; ++i) drawSamTile(layout, i, showFocus && focus == i);
    drawSamNickname(layout);
    drawSamReadingCard(layout, showFocus && focus == 4);
    drawSamVocabCard(layout, showFocus && focus == 5);
    if (samNoticeShown) drawSamNotice(layout);
    // First home frame after boot uses FULL (v1.1): FAST-only boot path
    // left the pre-flash image on the panel in v1. Later full redraws
    // (returning from apps) keep the fast differential refresh.
    const bool firstFrame = samRenderedFocus < 0;
    if (firstFrame) LOG_INF("SAMOS", "home first frame present (FULL)");
    renderer.displayBuffer(firstFrame ? HalDisplay::FULL_REFRESH : HalDisplay::FAST_REFRESH);
    if (firstFrame) LOG_INF("SAMOS", "home first frame presented");
    // Only the reading card's cover is shown; do not generate the rest.
    if (books && !books->empty() && targetCoverStates[0] == CoverCacheState::Missing && prepareNextMissingCover()) {
      // The loan left the framebuffer all white (returnBuildStorage memsets
      // it), so the next frame must redraw everything, not just the cover:
      // the sticky Full bit survives any poll/focus mark landing meanwhile.
      markSamDirty(SamDirty::Full);
      samRenderedFocus = focus;
      samRenderedShowFocus = showFocus;
      // Snapshot like the tail below, or the idle poll reads the stale
      // Wi-Fi/BLE state as a change and queues a redundant ClockBand.
      samWifiState = samWifiStateNow();
      samBleConnected = bleinput::isConnected();
      samBleEnabled = SETTINGS.bluetoothEnabled != 0;
      return;
    }
  }
  samRenderedFocus = focus;
  samRenderedShowFocus = showFocus;
  samWifiState = samWifiStateNow();
  samBleConnected = bleinput::isConnected();
  samBleEnabled = SETTINGS.bluetoothEnabled != 0;
}

void InxRecentActivity::samShowNotice(const char* text) {
  snprintf(samNotice, sizeof(samNotice), "%s", text);
  samNoticeUntil = millis() + 2500;
  samNoticeShown = true;
  markSamDirty(SamDirty::Notice);
  requestUpdate();
}

void InxRecentActivity::samToggleWifi() {
  if (samWifiStateNow() != 0) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
    if (SETTINGS.bluetoothEnabled) {
      RenderLock lock;
      bleinput::ensureStarted(renderer, bleinput::StartContext::Explicit);
    }
    markSamDirty(SamDirty::ClockBand);
    requestUpdate();
    return;
  }
  // Turning Wi-Fi on goes through the scan screen with auto-connect: it
  // tries the last network first, then scans and joins the strongest saved
  // network it finds, and only shows the list when no saved network is in
  // range (where a new one can be picked). The old direct WiFi.begin() of
  // the last SSID never scanned, so a different saved network in range was
  // never joined, and with no last SSID it just reported "no network".
  startActivityForResultWith<WifiSelectionActivity>(
      [this](const ActivityResult&) {
        markSamDirty(SamDirty::Full);
        requestUpdate();
      },
      /*autoConnect=*/true);
}

void InxRecentActivity::samActivate(const int focus) {
  selected = focus;
  switch (focus) {
    case 0:
      samToggleWifi();
      break;
    case 1:
      activityManager.replaceActivityWith<XiaozhiActivity>();
      break;
    case 2:
      activityManager.goToMusic(/*autoPlay=*/true);  // home tile plays immediately
      break;
    case 3:
      activityManager.goToRecorder(/*autoRecord=*/true);  // home tile records immediately
      break;
    case 5:
      // 每日一字 card (v2.9): no dictionary link — Confirm on the card
      // does nothing; only its 上一個/發音/下一個 buttons act.
      break;
    case 6:
      startActivityForResultWith<SamAlarmActivity>([this](const ActivityResult&) {
        markSamDirty(SamDirty::ClockBand);
        requestUpdate();
      });
      break;
    case 4:
      if (books && !books->empty())
        onSelectBook((*books)[0].path);
      else
        activityManager.goToLibrary();
      break;
    default:
      break;
  }
}

void InxRecentActivity::samHomeLoop() {
  if (samBleStartPending && samRenderedFocus >= 0) {
    samBleStartPending = false;
    RenderLock lock;
    bleinput::ensureStarted(renderer, bleinput::StartContext::Explicit);
    markSamDirty(SamDirty::ClockBand);
    requestUpdate();
    return;
  }
  const SamLayout layout = samLayout();
  int tx = 0;
  int ty = 0;
  if (mappedInput.wasScreenTapped(tx, ty)) {
    const auto hit = [tx, ty](const Rect& r) {
      return tx >= r.x && tx < r.x + r.width && ty >= r.y && ty < r.y + r.height;
    };
    if (hit(layout.clock)) {
      samActivate(6);  // tap the time -> alarm settings
      return;
    }
    for (int i = 0; i < 4; ++i) {
      if (hit(layout.tiles[i])) {
        samActivate(i);
        return;
      }
    }
    if (hit(layout.readingCard)) {
      samActivate(4);
      return;
    }
    if (hit(layout.vocabButtons[0])) {
      samCycleVocab(-1);
      return;
    }
    if (hit(layout.vocabButtons[1])) {
      samPlayVocabPronunciation();
      return;
    }
    if (hit(layout.vocabButtons[2])) {
      samCycleVocab(+1);
      return;
    }
    // Card body tap intentionally does nothing (v2.9): 每日一字 does
    // not link to the dictionary; only the three buttons above act.
  }

  const int focus = std::clamp(selected, 0, kSamFocusCount - 1);
  int next = -1;
  // Index 6 is the clock (alarm): Up from the top tiles reaches it, Down
  // from it lands on the reading card, Left/Right steps to the Wi-Fi tile.
  static constexpr int kLeftRight[kSamFocusCount] = {1, 0, 3, 2, 4, 5, 0};
  static constexpr int kDown[kSamFocusCount] = {2, 3, 4, 5, 5, 6, 4};
  static constexpr int kUp[kSamFocusCount] = {6, 6, 0, 1, 2, 4, 5};
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    samActivate(focus);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left) ||
      mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    next = kLeftRight[focus];
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Down) ||
             mappedInput.wasReleased(MappedInputManager::Button::NavNext)) {
    next = kDown[focus];
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
             mappedInput.wasReleased(MappedInputManager::Button::NavPrevious)) {
    next = kUp[focus];
  }
  if (next >= 0 && next != focus) {
    selected = next;
    markSamDirty(SamDirty::Focus);
    requestUpdate();
    return;
  }

  // Idle polls: each fires at most one FAST refresh, only on a real change.
  if (samNoticeShown && static_cast<long>(millis() - samNoticeUntil) >= 0) {
    samNotice[0] = '\0';
    samNoticeShown = false;
    markSamDirty(SamDirty::Notice);
    requestUpdate();
    return;
  }
  std::tm local{};
  if (halClock.localTime(local) && samRenderedMinute >= 0 &&
      local.tm_hour * 60 + local.tm_min != samRenderedMinute) {
    markSamDirty(SamDirty::ClockBand);
    if (samRefreshDailyVocab()) markSamDirty(SamDirty::VocabCard);
    requestUpdate();
    return;
  }
  if (samWifiState >= 0 &&
      (samWifiStateNow() != samWifiState || bleinput::isConnected() != samBleConnected ||
       (SETTINGS.bluetoothEnabled != 0) != samBleEnabled)) {
    markSamDirty(SamDirty::ClockBand);
    requestUpdate();
  }
}
#endif

int InxRecentActivity::indexFromPoint(const int x, const int y) const {
  return InxRecentGeometry::indexFromPoint(contentRect(), x, y, selected, books ? static_cast<int>(books->size()) : 0,
                                           layout());
}

void InxRecentActivity::loop() {
#ifdef SAMOS_PRODUCT
  samHomeLoop();
  return;
#endif
#ifdef SAMOS_LEGACY_PRODUCT
  if (samHome) {
    const int action = samHome->selectedAction(mappedInput);
    if (action == SamHomeUi::LIBRARY) {
      activityManager.goToLibrary();
      return;
    }
    if (action == SamHomeUi::STATISTICS) {
      activityManager.goToSamReadingStats();
      return;
    }
    if (books && action >= 0 && action < static_cast<int>(books->size())) {
      selected = action;
      openSelected();
      return;
    }
  }
#endif
  if (!books || books->empty()) return;

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    openSelected();
    return;
  }

  int x = 0;
  int y = 0;
#ifdef SAMOS_LEGACY_PRODUCT
  if (samHome) {
    // Already routed above, including the profile on an empty home.
  } else
#endif
  {
    if (mappedInput.wasScreenTouchDown(x, y)) {
      const int touched = indexFromPoint(x, y);
      if (touched >= 0 && touched != selected) {
        selected = touched;
        requestUpdate();
      }
      return;
    }
    if (mappedInput.wasScreenTapped(x, y)) {
      const int touched = indexFromPoint(x, y);
      if (touched >= 0) {
        selected = touched;
        openSelected();
      }
      return;
    }
  }

  const int count = static_cast<int>(books->size());
  const auto swipe = mappedInput.wasSwipe();
#ifdef SAMOS_LEGACY_PRODUCT
  if (samHome && swipe != MappedInputManager::SwipeDir::None) {
    // A page holds SamHomeLayout::PAGE_BOOKS books; moving the selection by one book
    // changed the page only every third swipe, so most swipes did nothing visible.
    const int page = SamHomeLayout::PAGE_BOOKS;
    const int pages = (count + page - 1) / page;
    const int current = SamHomeLayout::pageStart(selected) / page;
    const bool forward = swipe == MappedInputManager::SwipeDir::Left || swipe == MappedInputManager::SwipeDir::Up;
    selected = ((current + (forward ? 1 : pages - 1)) % pages) * page;
    requestUpdate();
    return;
  }
#endif
  if (mappedInput.wasReleased(MappedInputManager::Button::NavNext) || swipe == MappedInputManager::SwipeDir::Up ||
      swipe == MappedInputManager::SwipeDir::Left) {
    selected = (selected + 1) % count;
    requestUpdate();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::NavPrevious) || swipe == MappedInputManager::SwipeDir::Down ||
      swipe == MappedInputManager::SwipeDir::Right) {
    selected = (selected + count - 1) % count;
    requestUpdate();
    return;
  }
}

void InxRecentActivity::drawFlow(const Rect& content) {
  const bool showSelection = showMainTabContentSelection();
  const int count = static_cast<int>(books->size());
  const RecentBook& book = (*books)[selected];
  const int carouselHeight = std::max(1, content.height * 50 / 100);
  const Rect carousel{content.x, content.y + 5, content.width, carouselHeight};
  drawSparseInk(renderer, carousel);

  const auto centerSize = InxCoverGeometry::fit(carousel.width, std::max(1, carousel.height * 94 / 100));
  const Rect center{carousel.x + (carousel.width - centerSize.width) / 2,
                    carousel.y + (carousel.height - centerSize.height) / 2, centerSize.width, centerSize.height};
  setThumbnailHeight(center.height);
  const auto sideSize = InxCoverGeometry::fit(carousel.width, std::max(1, center.height * 90 / 100));
  const int sideTop = center.y + (center.height - sideSize.height) / 2;
  const int sideGap = std::max(kGap, content.width * 4 / 100);
  // The render scope clips side covers and all following text to the content area.
  if (selected > 0) {
    drawBookCover(selected - 1, Rect{center.x - sideSize.width - sideGap, sideTop, sideSize.width, sideSize.height});
  }
  if (selected + 1 < count) {
    drawBookCover(selected + 1, Rect{center.x + center.width + sideGap, sideTop, sideSize.width, sideSize.height});
  }
  drawBookCover(selected, center);
  if (showSelection) drawThickFrame(renderer, center);

  const int dividerY = carousel.y + carousel.height + 10;
  renderer.drawLine(content.x, dividerY, content.x + content.width - 1, dividerY, true);
  const int textY = dividerY + 15;
  const int textX = content.x + kPagePadding;
  drawBookText(renderer, book, textX, textY, content.width - kPagePadding * 2, true);

  const ReadingBookStats* stats = statsAt(selected);
  const uint8_t progress = progressOf(stats);
  const int progressY = textY + (UiHighDpiProfile::enabled ? renderer.getLineHeight(UI_10_FONT_ID) +
                                                                 renderer.getLineHeight(SMALL_FONT_ID) + 24
                                                           : 58);
  const int progressWidth = std::max(24, (content.width - kPagePadding * 2) / 2);
  drawMiniProgress(renderer, Rect{textX, progressY, progressWidth, kProgressHeight}, progress);
  char percent[8];
  snprintf(percent, sizeof(percent), "%u%%", static_cast<unsigned>(progress));
  renderer.drawText(SMALL_FONT_ID, textX + progressWidth + 12,
                    progressY - (renderer.getLineHeight(SMALL_FONT_ID) - kProgressHeight) / 2, percent);

  const int metricsTop = progressY + (UiHighDpiProfile::enabled ? 48 : 34);
  const int metricWidth = (content.width - kPagePadding * 2 - kGap) / 2;
  const int metricHeight = std::max(1, (content.y + content.height - metricsTop) / 2);
  const std::string total = stats ? ReadingStatsAnalytics::formatDurationHm(stats->totalReadingMs) : "0m";
  const std::string last = stats ? ReadingStatsAnalytics::formatDurationHm(stats->lastSessionMs) : "0m";
  char sessions[16];
  char chapter[8];
  snprintf(sessions, sizeof(sessions), "%u", stats ? static_cast<unsigned>(stats->sessions) : 0U);
  snprintf(chapter, sizeof(chapter), "%u%%", stats ? static_cast<unsigned>(stats->chapterProgressPercent) : 0U);
  drawMetric(renderer, textX, metricsTop, total.c_str(), tr(STR_TOTAL_TIME), metricWidth);
  drawMetric(renderer, textX + metricWidth + kGap, metricsTop, sessions, tr(STR_SESSIONS), metricWidth);
  drawMetric(renderer, textX, metricsTop + metricHeight, last.c_str(), tr(STR_LAST_SESSION), metricWidth);
  drawMetric(renderer, textX + metricWidth + kGap, metricsTop + metricHeight, chapter, tr(STR_CHAPTER_PROGRESS),
             metricWidth);
}

void InxRecentActivity::drawGrid(const Rect& content) {
  const bool showSelection = showMainTabContentSelection();
  const int start = InxRecentGeometry::pageStart(selected, static_cast<int>(books->size()), layout());
  const int cellWidth = content.width / 2;
  const int cellHeight = content.height / 2;
  for (int slot = 0; slot < 4 && start + slot < static_cast<int>(books->size()); ++slot) {
    const int index = start + slot;
    const int column = slot % 2;
    const int row = slot / 2;
    const Rect cell{content.x + column * cellWidth + kGap / 2, content.y + row * cellHeight + kGap / 2,
                    cellWidth - kGap, cellHeight - kGap};
    if (showSelection && index == selected) drawSparseInk(renderer, cell);
    const Rect cover = fitCoverRect(Rect{cell.x + kGap, cell.y + kGap, cell.width - kGap * 2, cell.height - kGap * 2});
    if (slot == 0) setThumbnailHeight(cover.height);
    drawBookCover(index, cover);
    if (showSelection && index == selected) drawThickFrame(renderer, cover);
    const int barWidth = std::max(24, cover.width - 30);
    const int barX = cover.x + (cover.width - barWidth) / 2;
    const int barY = cover.y + cover.height - 18;
    renderer.fillRect(barX - 2, barY - 2, barWidth + 4, kProgressHeight + 4, false);
    drawMiniProgress(renderer, Rect{barX, barY, barWidth, kProgressHeight}, progressOf(statsAt(index)));
  }
}

void InxRecentActivity::drawList(const Rect& content) {
  const bool showSelection = showMainTabContentSelection();
  const int start = InxRecentGeometry::pageStart(selected, static_cast<int>(books->size()), layout());
  const int rowHeight = content.height / 5;
  for (int slot = 0; slot < 5 && start + slot < static_cast<int>(books->size()); ++slot) {
    const int index = start + slot;
    const Rect row{content.x, content.y + slot * rowHeight, content.width, rowHeight};
    if (showSelection && index == selected) drawSparseInk(renderer, row);
    const Rect cover = fitCoverRect(Rect{row.x + kPagePadding, row.y + 5, 88, row.height - 10});
    if (slot == 0) setThumbnailHeight(cover.height);
    drawBookCover(index, cover);
    const int textX = cover.x + cover.width + 14;
    const int textWidth = row.x + row.width - kPagePadding - textX;
    drawBookText(renderer, (*books)[index], textX, row.y + 14, textWidth, true);
    drawMiniProgress(renderer,
                     Rect{textX, row.y + row.height - 15, std::max(24, textWidth * 80 / 100), kProgressHeight},
                     progressOf(statsAt(index)));
    if (slot + 1 < 5 && start + slot + 1 < static_cast<int>(books->size())) {
      drawDottedSeparator(renderer, row.x + kGap, row.y + row.height - 1, row.width - kGap * 2);
    }
  }
}

void InxRecentActivity::drawIcons(const Rect& content) {
  const bool showSelection = showMainTabContentSelection();
  const int start = InxRecentGeometry::pageStart(selected, static_cast<int>(books->size()), layout());
  const int cellWidth = content.width / 3;
  const int cellHeight = content.height / 3;
  for (int slot = 0; slot < 9 && start + slot < static_cast<int>(books->size()); ++slot) {
    const int index = start + slot;
    const int column = slot % 3;
    const int row = slot / 3;
    const Rect cell{content.x + column * cellWidth + 5, content.y + row * cellHeight + 5, cellWidth - 10,
                    cellHeight - 10};
    const Rect cover = fitCoverRect(Rect{cell.x + 4, cell.y + 4, cell.width - 8, cell.height - 8});
    if (slot == 0) setThumbnailHeight(cover.height);
    drawBookCover(index, cover);
    drawProgressBadge(renderer, cover, progressOf(statsAt(index)));
    if (showSelection && index == selected)
      drawThickFrame(renderer, Rect{cover.x - 2, cover.y - 2, cover.width + 4, cover.height + 4});
  }
}

void InxRecentActivity::drawCover(const Rect& content) {
  const bool showSelection = showMainTabContentSelection();
  constexpr int progressGap = 10;
  const int progressBlockHeight = progressGap + 8;
  const int targetWidth = std::max(1, content.width * 78 / 100);
  const Rect cover = fitCoverRect(Rect{content.x + (content.width - targetWidth) / 2, content.y + 6, targetWidth,
                                       std::max(1, content.height - progressBlockHeight - 12)});
  setThumbnailHeight(cover.height);
  drawBookCover(selected, cover);
  if (showSelection) drawThickFrame(renderer, cover);
  const int barWidth = std::max(24, cover.width * 80 / 100);
  drawMiniProgress(renderer,
                   Rect{cover.x + (cover.width - barWidth) / 2, cover.y + cover.height + progressGap, barWidth, 8},
                   progressOf(statsAt(selected)));
}

void InxRecentActivity::render(RenderLock&&) {
#ifdef SAMOS_PRODUCT
  renderSamHome();
  return;
#endif
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = renderer.getScreenWidth();
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, false, false);
  drawPageHeader(Rect{0, metrics.topPadding, width, metrics.headerHeight}, tr(STR_MENU_RECENT_BOOKS));
  const Rect content = contentRect();

  if (content.width > 0 && content.height > 0) {
    const GfxRenderer::ClipScope clip(renderer, content.x, content.y, content.width, content.height);
#ifdef SAMOS_LEGACY_PRODUCT
    if (samHome) {
      const int start = SamHomeLayout::pageStart(selected);
      const int inset = UiHighDpiProfile::contentPadding;
      const Rect bounds{content.x + inset, content.y, std::max(1, content.width - inset * 2), content.height};
      samHome->configure(bounds, selected, showMainTabContentSelection(), progressOf(statsAt(start)));
      samHome->renderUi();
    } else
#endif
        if (!books || books->empty()) {
      UITheme::drawCenteredWrappedText(renderer, content, UI_12_FONT_ID, tr(STR_NO_RECENT_BOOKS), 2);
    } else {
      switch (layout()) {
        case InxRecentLayout::Flow:
#ifdef SAMOS_LEGACY_PRODUCT
          if (samHome) {
            const int start = SamHomeLayout::pageStart(selected);
            const int inset = UiHighDpiProfile::contentPadding;
            const Rect bounds{content.x + inset, content.y, std::max(1, content.width - inset * 2), content.height};
            samHome->configure(bounds, selected, showMainTabContentSelection(), progressOf(statsAt(start)));
            samHome->renderUi();
          } else
#endif
            drawFlow(content);
          break;
        case InxRecentLayout::Grid:
          drawGrid(content);
          break;
        case InxRecentLayout::List:
          drawList(content);
          break;
        case InxRecentLayout::Icons:
          drawIcons(content);
          break;
        case InxRecentLayout::Cover:
          drawCover(content);
          break;
        case InxRecentLayout::Count:
          break;
      }
    }
  }

  const auto labels = mainTabButtonLabels(SETTINGS.standbyShortcutEnabled ? tr(STR_STANDBY_TITLE) : "", tr(STR_OPEN),
                                          books && books->size() > 1, false);
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  if (usesMainTabBar() && mappedInput.hasTouch() && !mainTabsAtBottom()) {
    int top, right, bottom, left;
    renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
    const int footerTop = renderer.getScreenHeight() - InxRecentGeometry::footerReservedHeight;
    GUI.drawMainTabStatusBar(renderer, Rect{left, footerTop, std::max(0, width - left - right),
                                            std::max(0, renderer.getScreenHeight() - bottom - footerTop)});
  } else if (!hasMainTabStatusBar()) {
    Rect battery = InxRecentGeometry::batteryRect(safeArea);
    if (mainTabsAtBottom()) battery.y = safeArea.y + metrics.topPadding + 5;
    GUI.drawBatteryRight(renderer, battery,
                         SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS);
  }
  if (prepareNextMissingCover()) return;
  renderer.displayBuffer();
}
