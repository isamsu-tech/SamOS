#include "EpubReaderActivity.h"
#include "activities/util/FrontlightPanelActivity.h"

#include <Epub/Page.h>
#include <Epub/blocks/TextBlock.h>
#include <Epub/css/CssParser.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SdCardFontCache.h>
#include <TrustedTime.h>
#include <Txt.h>
#include <WiFi.h>
#include <esp_system.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <limits>

#include "AchievementsStore.h"
#include "BleInput.h"
#include "BookmarkEntry.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DictionaryWordSelectActivity.h"
#include "EpubReaderBookmarksActivity.h"
#include "EpubReaderChapterSelectionActivity.h"
#include "EpubReaderFootnoteSelectActivity.h"
#include "EpubReaderFootnotesActivity.h"
#include "EpubReaderPercentSelectionActivity.h"
#include "EpubReaderUtils.h"
#ifdef SAMOS_PRODUCT
#include "ZhConvert.h"
#include "sam/SamData.h"
#endif
#ifndef SAMOS_PRODUCT
#include "KOReaderCredentialStore.h"
#include "KOReaderSyncActivity.h"
#endif
#include "MappedInputManager.h"
#include "ProgressMapper.h"
#include "QrDisplayActivity.h"
#include "ReaderActivity.h"
#include "ReaderFontSizes.h"
#include "ReaderToolbarUi.h"
#include "ReaderUtils.h"
#include "ReadingStatsStore.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "SilentRestart.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/settings/TextSettingsActivity.h"
#ifdef SAMOS_PRODUCT
#include "activities/settings/SamTouchZoneActivity.h"
#include "activities/settings/SamWebDavSyncActivity.h"
#include "activities/settings/StatusBarSettingsActivity.h"
#endif
#include "activities/util/IntervalSelectionActivity.h"
#ifdef SAMOS_PRODUCT
#include "activities/util/SamNumberPadActivity.h"
#endif
#include "components/FontPreloadView.h"
#include "util/BookCacheUtils.h"
#include "util/BookmarkFile.h"
#include "util/ReadingBackground.h"
#include "util/ReadingGuideLine.h"
#ifdef ENABLE_CHINESE_VERSION
#if !defined(SAMOS_PRODUCT)
#include <WeReadStore.h>

#include "activities/apps/weread/WeReadProgressSyncActivity.h"
#endif
#include "activities/settings/FontDownloadActivity.h"
#endif
#include "components/StatusBarSpec.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/AchievementPopupUtils.h"
#include "util/BookmarkUtil.h"
#include "util/ButtonNavigator.h"
#include "util/ScreenshotUtil.h"
#include "util/TimeUtils.h"

namespace {
constexpr uint8_t MAX_PAGE_TURN_RATE = 30;
// The X4 Pro and X4 Classic carry the X4's panel but sit outside isXteinkDevice()
// (that helper also gates power management). Overlay refresh choices are per-panel:
// this family runs the grayscale anti-aliasing pass, so chrome painted over a
// fresh page needs the HALF ghost-cleanup and closing re-renders the page.
// EEGO A4 runs the same grayscale AA pass on its UC8279C 4-gray panel, so its
// overlay paints need the identical full-waveform treatment: a FAST differential
// after the AA waveform leaves the covered page ghosting through the chrome.
bool xteinkClassPanel() {
  return gpio.isXteinkDevice() || BoardConfig::isX4Pro() || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_EEGO_A4;
}

constexpr int PAGE_TURN_RATES[] = {1, 1, 3, 6, 12};

// Body-text weight (SamOS 字重): a curve over the 0..15 glyph coverage. Index 2 is the
// font as drawn; the others are gamma 2.0 / 1.4 (lighter edges, thinner strokes), 0.45
// (darker edges) and 0.65 on a one-pixel spread (readerTextWeightSpread). Layout never changes.
uint8_t readerTextWeight() {
#ifdef SAMOS_LEGACY_PRODUCT
  return SETTINGS.samTextWeight;
#else
  return 2;
#endif
}

const uint8_t* readerTextWeightCurve(const uint8_t weight) {
  static constexpr uint8_t kCurves[5][16] = {
      {0, 0, 0, 1, 1, 2, 2, 3, 4, 5, 7, 8, 10, 11, 13, 15},
      {0, 0, 1, 2, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 14, 15},
      {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
      {0, 4, 6, 7, 8, 9, 10, 11, 11, 12, 12, 13, 14, 14, 15, 15},
      {0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 12, 13, 14, 14, 15},
  };
  return weight < std::size(kCurves) && weight != 2 ? kCurves[weight] : nullptr;
}

// Edges alone stop short of a heavy stroke (a stroke's core is already full ink), so the
// heaviest step also grows every stroke by a pixel (ink +54% over the font as drawn, against
// +19% for the edges alone). A half-pixel spread read as a shadow, not as weight.
uint8_t readerTextWeightSpread(const uint8_t weight) { return weight == 4 ? 2 : 0; }
constexpr size_t initialBookmarkCacheCapacity = 16;
constexpr float bookmarkProgressEpsilon = 0.0001f;

int clampPercent(int percent) {
  if (percent < 0) {
    return 0;
  }
  if (percent > 100) {
    return 100;
  }
  return percent;
}

constexpr char READ_FOLDER[] = "/read";

// Lift the reader status bar off the panel's bottom edge. Passed as
// drawStatusBar()'s paddingBottom (which raises text, icons and the
// progress bar together) and reserved in renderBook()'s content margin by
// the same amount, so the lifted bar never covers the last text line.
//
// SamOS v3.0 exact-fit (StatusBarSpec::readerBottomLiftPx): the flat 8 px
// floor that made the lane a unified 36 px band left the status ink
// bottom 9 px above the viewable bottom inset at the default/medium UI
// size (extent 24) and 4 px at large (29) -- blank the reader could use.
// The lift is now the minimum that keeps the ink bottom 2 px above the
// inset: 1 px small/medium, 6 px large, 14 px extra-large (extent 37,
// unchanged -- that face needs the full 42 px band and must not clip).
// renderBook() reserves the same lift, so the content viewport grows by
// exactly the lift reduction (7 px medium, 2 px large, 0 extra-large)
// and the bar's text/icons move down by the same amount, relative
// alignment (battery glyph/%/bolt) untouched.
int readerStatusBarLiftPx(const GfxRenderer& renderer) {
#ifdef SAMOS_PRODUCT
  // v3.2: lift from the measured status ink bottom (digit/glyph/
  // title), not the font extent -- see StatusBarSpec.h. A progress
  // bar in the lane keeps the >= 1 floor so it is not pushed off
  // the bottom edge by the negative medium lift.
  const int lift = StatusBarSpec::readerBottomLiftPx(BaseTheme::readerStatusInk(renderer).bottom);
  return SETTINGS.statusBarSpec().showsProgressBar() && lift < 1 ? 1 : lift;
#else
  (void)renderer;
  return 8;
#endif
}

#ifdef SAMOS_PRODUCT
// v3.1 reader-bottom reclaim (user real-device report on v3.0: bottom
// blank still too much; status-bar top flush with the status text top,
// fit one more body line). The v3.0 reservation kept the last body
// line's ink bottom 1 px above the nominal lane top, but the lane's
// top rows are empty: status text origin sits kTextTopOffset (3 px)
// into the lane and the highest status ink starts 4 px below that
// origin (chapter-title Han ink top, default UI face; digits and the
// charging bolt start at +5, battery glyph/bluetooth at +6, bookmark
// at +7 -- measured from the built-in glyph tables). Reserving only
// down to that ink top therefore returns 3 + 4 + 1 = 8 px of viewport
// height at every UI size, with the body ink bottom (exclusive) flush
// against the status ink top row: adjacent, never overlapping, and
// the descender guard in renderBook() is unchanged, so the last line
// is not clipped. Alternate UI faces (serif/Iansui) put title ink 1 px
// higher (+3), but body Han ink bottoms out at lineTop+32 against the
// guard's extent-37 bound, i.e. at least 5 px inside the bound, so
// real ink still clears it. The status bar itself does not move: its
// text/icons keep the v3.0 exact-fit lift (ink bottom 2 px above the
// viewable inset); only the content reservation shrinks. At the
// default geometry (480x800, screenMargin 5, built-in 12 pt, 60% line
// spacing, line height 32) the viewport goes 760 -> 768 px, exactly
// one more line (23 -> 24).
constexpr int kReaderStatusInkTopOffsetPx = 4;
constexpr int kReaderBottomReclaimPx = StatusBarSpec::kTextTopOffset + kReaderStatusInkTopOffsetPx + 1;
static_assert(kReaderBottomReclaimPx == 8, "reader bottom reclaim derivation changed");
#endif

bool isInReadFolder(const std::string& path) {
  constexpr size_t n = sizeof(READ_FOLDER) - 1;
  return path.size() > n && path.compare(0, n, READ_FOLDER) == 0 && path[n] == '/';
}

struct ProgressRange {
  float start;
  float end;
};

ProgressRange getPageProgressRange(const std::shared_ptr<Epub>& epub, const int spineIndex, const int page,
                                   const int pageCount) {
  if (pageCount <= 1) {
    return {epub->calculateProgress(spineIndex, 0.0f), epub->calculateProgress(spineIndex, 1.0f)};
  }

  const float step = 1.0f / static_cast<float>(pageCount - 1);
  const float anchor = std::clamp(static_cast<float>(page) * step, 0.0f, 1.0f);
  const float start = std::max(0.0f, anchor - (step * 0.5f));
  const float end = std::min(1.0f, anchor + (step * 0.5f));
  return {epub->calculateProgress(spineIndex, start), epub->calculateProgress(spineIndex, end)};
}

bool bookmarkMatchesProgress(const BookmarkEntry& bookmark, const int spineIndex, const int page, const int pageCount,
                             const ProgressRange& pageRange) {
  if (bookmark.computedSpineIndex == spineIndex && bookmark.computedChapterPageCount == pageCount &&
      bookmark.computedChapterProgress == page) {
    return true;
  }

  const float bookmarkProgress = std::clamp(bookmark.percentage, 0.0f, 1.0f);
  return bookmarkProgress + bookmarkProgressEpsilon >= pageRange.start &&
         bookmarkProgress - bookmarkProgressEpsilon <= pageRange.end;
}

std::string buildReadFolderDestination(const std::string& srcPath) {
  const size_t lastSlash = srcPath.rfind('/');
  const std::string filename = (lastSlash != std::string::npos) ? srcPath.substr(lastSlash + 1) : srcPath;

  Storage.mkdir(READ_FOLDER);
  std::string dstPath = std::string(READ_FOLDER) + "/" + filename;
  if (!Storage.exists(dstPath.c_str())) {
    return dstPath;
  }

  const size_t dotPos = filename.rfind('.');
  const std::string base = (dotPos != std::string::npos) ? filename.substr(0, dotPos) : filename;
  const std::string ext = (dotPos != std::string::npos) ? filename.substr(dotPos) : "";
  int suffix = 2;
  do {
    dstPath = std::string(READ_FOLDER) + "/" + base + " (" + std::to_string(suffix) + ")" + ext;
    suffix++;
  } while (Storage.exists(dstPath.c_str()) && suffix < 100);
  return dstPath;
}

void moveFinishedBookToReadFolder(const std::string& srcPath, const std::string& dstPath) {
  LOG_INF("ERS", "Moving finished epub: %s -> %s", srcPath.c_str(), dstPath.c_str());
  if (!Storage.rename(srcPath.c_str(), dstPath.c_str())) {
    LOG_ERR("ERS", "Failed to move finished book to '/Read' folder");
    return;
  }

  // Protected-book sidecars travel with the book; a protected book separated
  // from its key no longer opens, so a failed move rolls everything back.
  static constexpr const char* SIDECARS[] = {".key", ".rights"};
  for (size_t i = 0; i < std::size(SIDECARS); i++) {
    const std::string from = srcPath + SIDECARS[i];
    if (!Storage.exists(from.c_str())) continue;
    const std::string to = dstPath + SIDECARS[i];
    if (Storage.rename(from.c_str(), to.c_str())) continue;
    LOG_ERR("ERS", "Failed to move sidecar %s -> %s", from.c_str(), to.c_str());
    for (size_t j = 0; j < i; j++) {
      Storage.rename((dstPath + SIDECARS[j]).c_str(), (srcPath + SIDECARS[j]).c_str());
    }
    if (!Storage.rename(dstPath.c_str(), srcPath.c_str())) {
      LOG_ERR("ERS", "Failed to restore epub after sidecar move failure: %s -> %s", dstPath.c_str(), srcPath.c_str());
    }
    return;
  }

  const bool artifactsOk = relocateBookArtifacts(srcPath, dstPath);
  const bool referencesOk = relocateBookReferences(srcPath, dstPath);
  if (!artifactsOk || !referencesOk) {
    LOG_ERR("ERS", "Finished-book data migration incomplete: %s -> %s", srcPath.c_str(), dstPath.c_str());
  }
}

int getChapterTocIndex(const Epub& epub, const int spineIndex, std::optional<uint32_t> visibleOffset,
                       uint8_t* chapterProgress = nullptr) {
  // Chapter-spine TXT (v3.6): the spine IS the chapter, so its TOC index
  // is authoritative and the visible offset is spine-local -- feeding it
  // to the whole-book txt-map lookup would resolve the wrong chapter.
  // Single-spine TXT/MD keeps the offset lookup.
  if (Txt::isTxtOrMd(epub.getPath()) && visibleOffset && epub.getSpineItemsCount() <= 1) {
    const int index = Txt::tocIndexForPosition(epub.getPath(), epub.getCachePath(), *visibleOffset, chapterProgress);
    if (index >= 0 && index < epub.getTocItemsCount()) return index;
  }
  return epub.getTocIndexForSpineIndex(spineIndex);
}

uint8_t getStatsChapterProgressPercent(const int currentPage, const int pageCount) {
  if (pageCount <= 0) return 0;
  return static_cast<uint8_t>(clampPercent(
      static_cast<int>((static_cast<float>(currentPage + 1) / static_cast<float>(pageCount)) * 100.0f + 0.5f)));
}

}  // namespace

void EpubReaderActivity::clearPendingWatermarkTurns() {
  pendingWatermarkTurns_ = 0;
  pendingWatermarkSpine_ = -1;
  pendingWatermarkPage_ = -1;
  pendingWatermarkAtMs_ = 0;
  pendingWatermarkSinceMs_ = 0;
}

bool EpubReaderActivity::readerInputEdgePending() const {
  if (pendingManualTurn != 0) return true;
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) return true;
  if (mappedInput.homeButtonAction() != HomeButtonAction::Ignore) return true;
  int touchX = 0;
  int touchY = 0;
  if (mappedInput.wasScreenTapped(touchX, touchY)) return true;
  return mappedInput.wasSwipe() != MappedInputManager::SwipeDir::None;
}

bool EpubReaderActivity::readerInputPending() const {
  if (pendingManualTurn != 0) return true;
  // Press/release edges cover the physical page keys and BLE page turner
  // keys (MappedInputManager folds BLE edges into wasAny*). A completed
  // tap/swipe is already latched in this frame's snapshot, so yielding
  // here lets loop() handle it this tick instead of after a build slice.
  if (mappedInput.wasAnyPressed() || mappedInput.wasAnyReleased()) return true;
  if (mappedInput.homeButtonAction() != HomeButtonAction::Ignore) return true;
  int touchX = 0;
  int touchY = 0;
  if (mappedInput.isScreenTouchHeld(touchX, touchY) || mappedInput.wasScreenTapped(touchX, touchY) ||
      mappedInput.wasScreenTouchDown(touchX, touchY)) {
    return true;
  }
  if (mappedInput.wasSwipe() != MappedInputManager::SwipeDir::None) return true;
  // A held key (long-press chapter skip / orientation, Back, Confirm,
  // Power) must keep sampling at loop rate so its threshold fires on time;
  // a build slice between polls would quantize it. Tilt is deliberately
  // not polled here: wasTilted*() consumes the event detectPageTurn()
  // needs, so a tilt turn is only delayed by one slice, never eaten.
  for (int i = 0; i < static_cast<int>(MappedInputManager::Button::Count); ++i) {
    if (mappedInput.isHeld(static_cast<MappedInputManager::Button>(i))) return true;
  }
  return false;
}

bool EpubReaderActivity::needsPartialRebuild() const {
  // v2.5: the v2.4 jump-landing prebuild (margin = full 48-page window)
  // started the catch-up -- which re-lays every watermark page from the
  // top before pageCount can grow -- as soon as a jump landed within 48
  // pages of the watermark, however large that watermark was. On a TXT
  // book (one spine, watermark in the thousands) a small chapter/% jump
  // thus kicked off an O(watermark) background re-layout competing with
  // rendering, and the turn at the watermark waited on it: strictly
  // worse than v2.3's 15-page margin. Keep the early start only when the
  // watermark is itself within the window, so the catch-up cost is
  // bounded by BUILD_LOOKAHEAD_PAGES pages; otherwise use the v2.3
  // margin. A reader who does reach the watermark is covered by the
  // queued-turn foreground escalation in consumePendingWatermarkTurn().
  // v2.6 rollback: v2.5 still kept the 48-page early start for small
  // watermarks; even bounded, starting a catch-up re-layout immediately
  // after every jump landing competes with the first renders/turns on
  // the new chapter. Back to the plain v2.3 margin in all cases -- the
  // extension build starts 15 pages out, never earlier.
  const int margin = PARTIAL_REBUILD_START_MARGIN;
  // An unresolved progress restore must keep extending toward its target
  // even when the fallback landing page is far from the watermark.
  const bool restoreNeedsBuild = unresolvedRestore_ && restoreTargetPage_ >= 0 && section &&
                                 static_cast<int>(section->pageCount) <= restoreTargetPage_ + margin;
  // buildAutoRetryBlocked_: repeated build failures exhausted auto-retry;
  // only a manual turn / new jump re-arms it (v2.7), so a deterministic
  // failure cannot spin the background build (and SD) forever.
  return section && !section->isBuilding() && section->isPartial() && failedBuildSpine_ != currentSpineIndex &&
         !buildAutoRetryBlocked_ &&
         (restoreNeedsBuild || section->currentPage + margin >= static_cast<int>(section->pageCount));
}

bool EpubReaderActivity::deferBluetoothStart() const {
  // Preparation blocks a new host, not an existing reader/menu connection.
  return !section || section->isBuilding() || section->pageCount == 0 || needsPartialRebuild();
}

void EpubReaderActivity::prepareChapterBuild() {
  // C3 and PSRAM hosts retain existing links; parser memory guards still apply.
#if FREEINK_CAP_BLE_HID_HOST && !CROSSPOINT_BLE_HOST_PSRAM && !CONFIG_IDF_TARGET_ESP32C3
  bleinput::stop();
#endif
#if CONFIG_IDF_TARGET_ESP32C3 && FREEINK_CAP_BLE_HID_HOST
  // Reclaim arenas before parser allocations interleave with them; retain the
  // selected font and coverage index for both layout and subsequent reading.
  if (auto* cache = renderer.getFontCacheManager()) cache->releaseSdFontCaches();
#endif
}

bool EpubReaderActivity::updateChapterBuild() {
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) return true;
  if (!section) return true;
  // Input edges beat background indexing: a press/release/tap/swipe this
  // frame skips the slice, so loop() handles it this tick instead of
  // after up to a slice plus one page chunk of layout. Held state must
  // NOT yield (v2.4 used readerInputPending(), which includes any held
  // key / held touch): a reader holding a finger or key down while
  // waiting at the watermark starved the very build that would produce
  // the next page, indefinitely. Edges last one frame, so this yield
  // cannot starve the build; a held long-press threshold is quantized
  // by at most one slice, as before v2.4.
  if (readerInputEdgePending()) {
    lastReaderInputMs_ = millis();  // idle prebuild clock (below)
    return true;
  }

  // Idle prebuild eligibility (see EpubReaderActivity.h): the reader has
  // been sitting on a rendered page with no input, so extending the parser
  // past the lookahead window cannot compete with a turn or a render. Any
  // input edge (above), held key/touch, overlay, or fresh render resets
  // the clock; an unresolved deferred jump already builds uncapped and
  // keeps its existing failure handling, so it is excluded here.
  bool idlePrebuild = false;
  unsigned long idleMs = 0;
#if defined(SAMOS_PRODUCT) && FREEINK_DEVICE_METALIO_EINK4
  if (overlay == Overlay::None && !unresolvedRestore_ && lastRenderCompleteMs != 0 &&
      idlePrebuildBlockedSpine_ != currentSpineIndex && !buildAutoRetryBlocked_ &&
      failedBuildSpine_ != currentSpineIndex && !readerInputPending()) {
    const unsigned long idleSince = std::max(lastRenderCompleteMs, lastReaderInputMs_);
    idleMs = millis() - idleSince;
    idlePrebuild = idleMs >= IDLE_PREBUILD_AFTER_MS;
  }
#endif

  // Jump-landing prebuild is done once a full lookahead window is readable
  // (or there is nothing partial left to extend); the usual
  // near-watermark margin governs from there.
  if (prebuildAfterJump_ &&
      (static_cast<int>(section->pageCount) >= section->currentPage + BUILD_LOOKAHEAD_PAGES ||
       (!section->isPartial() && !section->isBuilding()))) {
    prebuildAfterJump_ = false;
  }

  if (needsPartialRebuild() && buildViewportWidth > 0) {
    const ReaderRenderSpec buildSpec = effectiveRenderSpec(buildViewportWidth, buildViewportHeight);
    prepareChapterBuild();
    if (!section->startBuild(buildSpec)) {
      if (!handleBuildFailure("deferred partial start", section->buildError())) requestUpdate();
      return false;
    }
    LOG_DBG("ERS", "Reader near partial watermark (%d/%d), resuming extension build", section->currentPage,
            section->pageCount);
  }
  // Idle catch-up start: a partial with no live parser (reopen, or return
  // from another chapter) would otherwise re-lay its whole watermark
  // prefix in the foreground on the first jump past it. After a long idle
  // with comfortable heap, start that catch-up in the background instead;
  // slices below run only while idle continues, and a jump meanwhile just
  // continues the same live parser. Optional work must never disturb the
  // page being read: a start failure blocks idle work for this spine
  // silently rather than going through handleBuildFailure().
  if (idlePrebuild && idleMs >= IDLE_PREBUILD_CATCHUP_AFTER_MS && !section->isBuilding() && section->isPartial() &&
      static_cast<int>(section->pageCount) < section->currentPage + IDLE_PREBUILD_MAX_AHEAD_PAGES &&
      buildViewportWidth > 0 && ESP.getFreeHeap() >= 64 * 1024 && ESP.getMaxAllocHeap() >= 24 * 1024) {
    const ReaderRenderSpec buildSpec = effectiveRenderSpec(buildViewportWidth, buildViewportHeight);
    prepareChapterBuild();
    if (!section->startBuild(buildSpec)) {
      LOG_ERR("ERS", "Idle prebuild catch-up start failed spine=%d error=%u; idle prebuild off for this spine",
              currentSpineIndex, static_cast<unsigned>(section->buildError()));
      idlePrebuildBlockedSpine_ = currentSpineIndex;
      return true;
    }
    LOG_DBG("ERS", "Idle prebuild catch-up started spine=%d page=%d watermark=%d", currentSpineIndex,
            section->currentPage, section->pageCount);
  }
  if (!section->isBuilding()) return true;

  bool suspendForBluetooth = false;
#if CONFIG_IDF_TARGET_ESP32C3 && FREEINK_CAP_BLE_HID_HOST
  suspendForBluetooth = SETTINGS.bluetoothEnabled;
#endif
  // A paused parser still owns its heap. Build beyond the restart margin, then
  // persist a partial cache and release the parser to bound its lifetime.
  const int buildWindow = BUILD_LOOKAHEAD_PAGES + (suspendForBluetooth ? PARTIAL_REBUILD_START_MARGIN : 0);
  const bool pendingReposition = cachedVisibleTextOffset.has_value() || cachedChapterTotalPageCount != 0;
  // Background building is capped at the lookahead window for every build
  // kind -- fresh chapter, partial extension, and the tail of a percent
  // jump alike. isPartial()/finishPercentBuildInBackground_ used to keep
  // the slice running to the end of the spine, so landing near a partial
  // watermark in a large book set the background re-laying the whole
  // remaining chapter (competing with input and rendering the whole
  // time) when only the next window of pages can ever be turned to.
  // During a partial catch-up builtPageCount() trails the pinned
  // pageCount watermark, so max() is the watermark: near it, the target
  // currentPage + window is past the watermark and the catch-up keeps
  // running until the rebuild passes it, then pageCount grows with the
  // build and the slice stops one window ahead of the reader. The parser
  // then stays paused (alive, not slicing) and resumes as the reader
  // advances -- the same state a fresh chapter build already sat in at
  // the window edge; leaving the chapter suspends it as a partial.
  // Sole exception: on the C3 Bluetooth-suspend path a pending deferred
  // reposition still builds to completion, because applyDeferredReposition
  // can only remap the saved offset once the build finalizes and that
  // path suspends (releases) the parser at the window edge instead of
  // pausing it, so there is no later resume to finish the remap.
  const auto buildWanted = [&]() {
    if (suspendForBluetooth && pendingReposition) return true;
    const int builtOrReadable =
        std::max(static_cast<int>(section->pageCount), static_cast<int>(section->builtPageCount()));
    if (builtOrReadable < section->currentPage + buildWindow) return true;
    // Idle prebuild: past the window only while the reader is idle (see
    // above), building toward spine completion so a later chapter/percent
    // jump finds its target already laid out. v3.5: counted in
    // backgroundBuildWanted() so slices run back-to-back at full clock;
    // auto-sleep is not deferred (activity time is input-driven). v3.6:
    // capped IDLE_PREBUILD_MAX_AHEAD_PAGES ahead (see header) so a giant
    // spine does not keep the whole session competing with layout.
    if (idlePrebuild && builtOrReadable < section->currentPage + IDLE_PREBUILD_MAX_AHEAD_PAGES) return true;
    // Unresolved restore: the 48-page window around the fallback page
    // must not cap the build short of the saved position.
    return unresolvedRestore_ && restoreTargetPage_ >= 0 &&
           builtOrReadable <= restoreTargetPage_ + PARTIAL_REBUILD_START_MARGIN;
  };
  if (buildWanted() && buildTickHeapGate()) {
    // Time-sliced, one page per chunk: the old fixed 2-pages-per-tick pace
    // (with a 10 ms loop delay whenever the heap gate paused the build)
    // could not stay ahead of ordinary page turns in a large chapter, so
    // the reader kept hitting the watermark and indexing in the
    // foreground. A slice bounds how long input sampling waits, whatever
    // a page costs to lay out; cheap pages simply build more per tick.
    // During a partial catch-up pageCount stays pinned at the old
    // watermark while the rebuild re-lays those pages; buildWanted()'s
    // max(pageCount, builtPageCount) keeps the slice running until the
    // rebuild passes the watermark and reaches the window edge.
    // A deferred explicit jump is a reader waiting at the fallback page
    // for a target they asked for: give its build a longer slice (input
    // edges still preempt between slices) so the landing is not paced by
    // the ordinary lookahead duty cycle.
    const bool waitingForJump = unresolvedRestore_ && deferredExplicitJump_;
    // Idle-only work (past the window, no deferred target): a longer slice
    // raises the duty cycle against the loop's power-saving delay, while an
    // input edge still preempts at the next tick (<= one slice of latency).
    const int builtOrReadableNow =
        std::max(static_cast<int>(section->pageCount), static_cast<int>(section->builtPageCount()));
    const bool idleOnly = idlePrebuild && !unresolvedRestore_ &&
                          builtOrReadableNow >= section->currentPage + buildWindow;
    const unsigned long deadlineMs =
        millis() + (waitingForJump ? BACKGROUND_BUILD_TICK_MS * 3
                    : idleOnly     ? IDLE_PREBUILD_TICK_MS
                                   : BACKGROUND_BUILD_TICK_MS);
    const int pagesThisTick = waitingForJump ? BACKGROUND_BUILD_PAGES_PER_TICK * 4
                              : idleOnly     ? IDLE_PREBUILD_PAGES_PER_TICK
                                             : BACKGROUND_BUILD_PAGES_PER_TICK;
    int builtThisTick = 0;
    while (section->isBuilding() && buildWanted()) {
      if (!section->buildSomeMore(1)) {
        // Optional idle work failing must not disturb the page being read
        // (handleBuildFailure clears links/footnotes and re-renders): the
        // build already suspended as a partial inside buildSomeMore, so
        // just turn idle work off for this spine. Only when nothing
        // readable remains does the ordinary failure path run.
        if (idleOnly && section->pageCount > 0 && section->currentPage < static_cast<int>(section->pageCount)) {
          LOG_ERR("ERS", "Idle prebuild failed spine=%d error=%u at %d/%d; idle prebuild off for this spine",
                  currentSpineIndex, static_cast<unsigned>(section->buildError()), section->currentPage,
                  section->pageCount);
          idlePrebuildBlockedSpine_ = currentSpineIndex;
          return true;
        }
        if (!handleBuildFailure("background build", section->buildError())) requestUpdate();
        return false;
      }
      ++builtThisTick;
      if (section->isBuildComplete()) {
        LOG_DBG("PERF", "Spine build complete spine=%d pages=%d idle=%d", currentSpineIndex, section->pageCount,
                idleOnly);
        finishPercentBuildInBackground_ = false;
        prebuildAfterJump_ = false;
        if (applyDeferredReposition()) requestUpdate();
        break;
      }
      if (builtThisTick >= pagesThisTick || millis() >= deadlineMs) break;
    }
  }

  // Land a pending progress restore / deferred jump as soon as its page is
  // reachable; gated on built/readable progress so the offset LUT scan in
  // applyDeferredReposition() does not run on every loop tick. An offset
  // target the build has already laid out lands immediately, whatever the
  // seeded goal page was; while it is still unmapped, ratchet the goal
  // past the build instead of scanning the LUT to learn that.
  const bool restoreOffsetReached = cachedVisibleTextOffset.has_value() &&
                                    section->buildReachedVisibleTextOffset(*cachedVisibleTextOffset);
  if (unresolvedRestore_ &&
      (section->isBuildComplete() || restoreOffsetReached ||
       static_cast<int>(section->pageCount) > restoreTargetPage_ ||
       static_cast<int>(section->builtPageCount()) > restoreTargetPage_)) {
    if (cachedVisibleTextOffset.has_value() && !section->isBuildComplete() && !restoreOffsetReached &&
        section->isBuilding()) {
      const int builtOrReadable =
          std::max(static_cast<int>(section->pageCount), static_cast<int>(section->builtPageCount()));
      if (builtOrReadable > restoreTargetPage_) {
        restoreTargetPage_ = builtOrReadable + PARTIAL_REBUILD_START_MARGIN;
      }
    } else if (applyDeferredReposition()) {
      requestUpdate();
    }
  }

  if (section->isBuilding() && !buildWanted()) {
    // Window edge reached: the percent-jump tail / jump prebuild no longer
    // needs to run ahead of the reader. Clearing the flags keeps them from
    // reading as "build the rest" if the reader later jumps within the
    // spine; the window term alone resumes slicing as pages turn.
    finishPercentBuildInBackground_ = false;
    if (static_cast<int>(section->pageCount) >= section->currentPage + BUILD_LOOKAHEAD_PAGES) {
      prebuildAfterJump_ = false;
    }
  }

  if (suspendForBluetooth && section->isBuilding() && !pendingReposition &&
      static_cast<int>(section->pageCount) >= section->currentPage + buildWindow) {
    finishPercentBuildInBackground_ = false;
    section->suspendBuild();
    if (section->buildError() != Section::BuildError::None) {
      if (!handleBuildFailure("partial suspend", section->buildError())) requestUpdate();
      return false;
    }
  }
  return true;
}

EpubReaderActivity::~EpubReaderActivity() {
  ImageBlock::setExtractor(nullptr, nullptr);
  settleOverlayRefresh();
  discardOverlayPage();
  section.reset();
  if (pendingReadFolderMove && epub) {
    const std::string srcPath = epub->getPath();
    const std::string dstPath = buildReadFolderDestination(srcPath);
    epub.reset();
    moveFinishedBookToReadFolder(srcPath, dstPath);
  } else {
    epub.reset();
  }
}

void EpubReaderActivity::onExit() {
  clearPendingWatermarkTurns();
  prebuildAfterJump_ = false;
  if (footnoteDepth > 0 && epub) {
    const SavedPosition& origin = savedPositions[0];
    saveProgress(origin.spineIndex, origin.pageNumber, 0);
  }

  READING_STATS.endSession();
  ACHIEVEMENTS.recordSessionEnded(READING_STATS.getLastSessionSnapshot());
#if SAM_READER_PAGE_CACHE
  // Four frames of PSRAM per slot; the reader is the only owner and gives
  // them back here.
  freePageCache();
#endif
  showPendingAchievementPopups(renderer);
  ReaderActivity::onExit();
#if FREEINK_DEVICE_EEGO_A4
  // EEGO uses a single-pass grayscale page; force a clean first frame after exit.
  renderer.requestNextFullRefresh();
#elif FREEINK_DEVICE_READPICO && defined(SAMOS_LEGACY_PRODUCT)
  // The last page is 16-level; a fast B/W frame over it leaves its gray text behind,
  // and the UI's later refreshes only drive what they change, so the residue stayed and
  // built up. The first UI frame is a full GC16 clean.
  renderer.requestNextFullRefresh();
#endif
}

bool EpubReaderActivity::loadBook() {
  auto loadedEpub = makeUniqueNoThrow<Epub>(bookPath, "/.crosspoint");
  if (!loadedEpub) {
    LOG_ERR("ERS", "Failed to allocate EPUB object");
    return false;
  }

  const bool uncached = !Storage.exists((loadedEpub->getCachePath() + "/book.bin").c_str());
  // A cached book without its style cache parses every stylesheet once
  // (seconds for books with hundreds of them): same progress treatment.
  const bool cssRebuild =
#ifdef SAMOS_LEGACY_PRODUCT
      !uncached && SETTINGS.embeddedStyle != 0 &&
      !Storage.exists((loadedEpub->getCachePath() + "/css_rules.cache").c_str());
#else
      false;
#endif
  const bool indexingExpected = uncached || cssRebuild;
  if (uncached) {
#if FREEINK_CAP_BLE_HID_HOST && !CROSSPOINT_BLE_HOST_PSRAM && !CONFIG_IDF_TARGET_ESP32C3
    bleinput::stop();
#endif
    disableFastInitialRefresh();
  }
  if (indexingExpected) {
    char popupText[48];
    snprintf(popupText, sizeof(popupText), "%s %d%%", tr(STR_INDEXING), 0);
    const Rect popupRect = GUI.drawPopup(renderer, popupText, false);  // fillPopupProgress flushes once
    GUI.fillPopupProgress(renderer, popupRect, 0);
  }

  // First-open indexing runs synchronously on this (main) task, so the
  // progress callback is also the input poll: Back or a touch cancels
  // (latched), mirroring the percent-jump build's cancel. The framebuffer
  // loan is in-place storage lending, so ending it to redraw the popup
  // and re-lending is cheap and cannot fragment; callbacks only fire
  // between stages/files/scan chunks, never while a build-scratch
  // borrower (inflate) is active. The 500 ms grace ignores the tail of
  // the tap that opened the book.
  struct LoadProgressState {
    EpubReaderActivity* self;
    std::optional<GfxRenderer::FrameBufferLoan>* loan;
    unsigned long startMs;
    unsigned long lastDrawMs = 0;
    int lastPercent = 0;
    bool cancelled = false;
  };
  std::optional<GfxRenderer::FrameBufferLoan> loan;
  LoadProgressState progressState{this, &loan, millis()};
  const EpubLoadProgress loadProgress{
      &progressState, [](void* context, const int percent) {
        auto& state = *static_cast<LoadProgressState*>(context);
        if (state.cancelled) return false;
        auto& self = *state.self;
        self.mappedInput.update(/*deferHomeButtonAction=*/true);
        int touchX = 0;
        int touchY = 0;
        if (millis() - state.startMs > FOREGROUND_BUILD_CANCEL_GRACE_MS &&
            (self.mappedInput.wasReleased(MappedInputManager::Button::Back) ||
             self.mappedInput.wasScreenTapped(touchX, touchY) ||
             self.mappedInput.wasScreenTouchDown(touchX, touchY))) {
          gpio.suppressTouchContact();  // the lift must not tap whatever is under it
          state.cancelled = true;
          LOG_DBG("ERS", "First-open indexing cancelled by user at %d%%", percent);
          return false;
        }
        if (percent < 100 &&
            ((percent >= state.lastPercent + 2 && millis() - state.lastDrawMs >= BUILD_POPUP_MIN_INTERVAL_MS) ||
             millis() - state.lastDrawMs >= 1500)) {
          // Same throttle as the jump builds, and drawPopup without its
          // own flush: fillPopupProgress flushes once (this path used to
          // refresh the panel twice per progress step).
          state.lastPercent = percent;
          state.lastDrawMs = millis();
          const bool hadLoan = state.loan->has_value();
          if (hadLoan) state.loan->reset();
          if (self.renderer.hasFrameBuffer()) {
            char popupText[48];
            snprintf(popupText, sizeof(popupText), "%s %d%%", tr(STR_INDEXING), percent);
            const Rect popupRect = GUI.drawPopup(self.renderer, popupText, false);
            GUI.fillPopupProgress(self.renderer, popupRect, percent);
          }
          if (hadLoan) state.loan->emplace(self.renderer);
        }
        return true;
      }};

  bool loaded;
  {
    if (uncached) loan.emplace(renderer);
    loaded = loadedEpub->load(true, SETTINGS.embeddedStyle == 0, indexingExpected ? loadProgress : EpubLoadProgress{});
    loan.reset();
  }
  if (!loaded) {
    if (loadedEpub->loadCancelled()) {
      // User cancelled indexing: no dialog, just back out. No book.bin
      // was committed (or only the CSS cache is missing), so reopening
      // retries cleanly.
      LOG_DBG("ERS", "Book open cancelled during indexing: %s", bookPath.c_str());
      return false;
    }
    // Surfaced by handleLoadFailure() as a dialog; loadedEpub dies with this
    // scope, so carry the reason out in a member.
    loadProtectionError = loadedEpub->getProtectionError();
    LOG_ERR("ERS", "Failed to load EPUB%s%s", loadProtectionError.empty() ? "" : ": ", loadProtectionError.c_str());
    return false;
  }
  epub = std::move(loadedEpub);
  // v3.5 measurement: same-book open timing vs stock (first open indexes,
  // later opens hit book.bin/CSS/section caches).
  LOG_DBG("PERF", "Book load spine=%d toc=%d uncached=%d in %lums", epub->getSpineItemsCount(),
          epub->getTocItemsCount(), uncached, millis() - progressState.startMs);

  ImageBlock::clearSessionRenderFailures();
  ImageBlock::setExtractor(epub.get(), [](void* ctx, const char* src, const char* dest, CancelCheck cancellation) {
    return static_cast<Epub*>(ctx)->extractItemToFile(src, dest, cancellation);
  });

  epub->setupCacheDir();

#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
  wereadBookId_[0] = '\0';
  if (WeReadStore::findBookIdForPath(epub->getPath(), wereadBookId_, sizeof(wereadBookId_)) &&
      strncmp(wereadBookId_, "MP_WXS_", 7) == 0) {
    wereadBookId_[0] = '\0';
  }
  if (wereadBookId_[0]) {
    const uint32_t timestamp = TimeUtils::getCurrentValidTimestamp();
    if (timestamp != 0) {
      switch (WeReadStore::promoteShelfBook(wereadBookId_, timestamp)) {
        case WeReadStore::ShelfSortResult::Ok:
          break;
        case WeReadStore::ShelfSortResult::Degraded:
          LOG_DBG("WR", "Large shelf: recent book promotion deferred until sync");
          break;
        case WeReadStore::ShelfSortResult::StorageError:
          LOG_ERR("WR", "Failed to promote recently opened shelf book");
          break;
      }
    }
  }
#endif
  bool hasSavedProgress = false;

  HalFile f;
  if (Storage.openFileForRead("ERS", epub->getCachePath() + "/progress.bin", f)) {
    uint8_t data[10];
    int dataSize = f.read(data, sizeof(data));
    if (dataSize == 4 || dataSize == 6 || dataSize == 10) {
      hasSavedProgress = true;
      currentSpineIndex = data[0] + (data[1] << 8);
      nextPageNumber = data[2] + (data[3] << 8);
      if (nextPageNumber == UINT16_MAX) {
        LOG_DBG("ERS", "Ignoring stale last-page sentinel from progress cache");
        nextPageNumber = 0;
      }
      cachedSpineIndex = currentSpineIndex;
      LOG_DBG("ERS", "Loaded cache: %d, %d", currentSpineIndex, nextPageNumber);
    }
    if (dataSize == 6) {
      cachedChapterTotalPageCount = data[4] + (data[5] << 8);
    } else if (dataSize == 10) {
      cachedChapterTotalPageCount = data[4] + (data[5] << 8);
      cachedVisibleTextOffset = static_cast<uint32_t>(data[6]) | (static_cast<uint32_t>(data[7]) << 8) |
                                (static_cast<uint32_t>(data[8]) << 16) | (static_cast<uint32_t>(data[9]) << 24);
    }
  }

#ifdef SAMOS_LEGACY_PRODUCT
  uint32_t markdownOffset = 0;
  const auto markdownProgress = Txt::restoreMarkdownProgress(bookPath, epub->getCachePath(), markdownOffset);
  if (markdownProgress == txt_progress::LegacyResult::Failed) {
    legacyProgressPending = true;
    loadProtectionError = "markdown progress migration failed";
    return false;
  }
  if (markdownProgress == txt_progress::LegacyResult::Restored) {
    currentSpineIndex = cachedSpineIndex = nextPageNumber = 0;
    cachedChapterTotalPageCount = 0;
    cachedVisibleTextOffset = pendingOffsetJump = markdownOffset;
    hasSavedProgress = true;
    legacyProgressPending = markdownProgressPending_ = true;
  }
#endif

  if (!hasSavedProgress && Txt::isTxtOrMd(bookPath)) {
    uint32_t visibleOffset = 0;
    switch (Txt::restoreLegacyProgress(bookPath, epub->getCachePath(), visibleOffset)) {
      case txt_progress::LegacyResult::Absent:
        break;
      case txt_progress::LegacyResult::Restored:
        currentSpineIndex = cachedSpineIndex = 0;
        nextPageNumber = 0;
        cachedVisibleTextOffset = pendingOffsetJump = visibleOffset;
        legacyProgressPending = true;
        break;
      case txt_progress::LegacyResult::Failed:
        legacyProgressPending = true;
        loadProtectionError = "txt progress migration failed";
        return false;
    }
  }

  if (currentSpineIndex == 0) {
    int textSpineIndex = epub->getSpineIndexForTextReference();
    if (textSpineIndex != 0) {
      currentSpineIndex = textSpineIndex;
      cachedVisibleTextOffset.reset();
      LOG_DBG("ERS", "Opened for first time, navigating to text reference at index %d", textSpineIndex);
    }
  }

#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
  if (wereadBookId_[0]) {
    float initialProgress = 0.0f;
    const bool loaded = WeReadStore::loadInitialProgress(wereadBookId_, initialProgress);
    if (hasSavedProgress || !loaded || initialProgress <= 0.0f) {
      WeReadStore::clearInitialProgress(wereadBookId_);
    } else if (jumpToFraction(initialProgress)) {
      clearInitialProgressAfterSave_ = true;
    } else {
      WeReadStore::clearInitialProgress(wereadBookId_);
    }
  }
#endif

  READING_STATS.beginSession(
      epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getCoverBmpPath(),
      clampPercent(static_cast<int>(epub->calculateProgress(currentSpineIndex, 0.0f) * 100.0f + 0.5f)),
      statsChapterTitle(currentSpineIndex, cachedVisibleTextOffset, nullptr), 0);

  loadLinkStack();
  loadCachedBookmarks();
  return true;
}

ChapterPosition EpubReaderActivity::chapterPosition() const {
  if (section) return {section->currentPage, section->estimatedTotalPages()};
  return {nextPageNumber, cachedChapterTotalPageCount};
}

int EpubReaderActivity::bookPercentFor(const ChapterPosition& position) const {
  if (!epub || epub->getBookSize() == 0 || !position.hasTotal()) return 0;
  // The page index can run past the chapter's estimated total while it is still
  // building, so the fraction is clamped before the cast.
  const float fraction = epub->calculateProgress(currentSpineIndex, position.chapterFraction());
  return static_cast<int>(std::clamp(fraction, 0.0f, 1.0f) * 100.0f + 0.5f);
}

void EpubReaderActivity::openReaderMenu() {
  pendingManualTurn = 0;
  clearPendingWatermarkTurns();  // leaving the page for the menu drops queued turns
  if (usesToolbarMenu()) {
    // Reached from a child activity's result handler (footnotes, bookmarks,
    // go-to-percent... cancelled back to the menu), so the framebuffer holds
    // that screen, not the page: re-render the page and let renderBook() put
    // the toolbar on top. The in-reader fast path is openOverlay().
    overlay = Overlay::Toolbar;
    focusedTool = 0;
    panelHoldJumped = false;
    panelCursorShown = !mappedInput.hasTouch();
    if (!toolbarUi) toolbarUi = makeUniqueNoThrow<ReaderToolbarUi>(renderer);
    if (!toolbarUi) {
      LOG_ERR("ERS", "OOM allocating reader toolbar");
      overlay = Overlay::None;
      return;
    }
    toolbarUi->begin();
    discardOverlayPage();
    requestUpdate();
    return;
  }
  const ChapterPosition position = chapterPosition();
  const int currentPage = position.displayPage();
  const int totalPages = position.totalPages;
  const int bookProgressPercent = bookPercentFor(position);
  startActivityForResultWith<EpubReaderMenuActivity>(
      [this](const ActivityResult& result) {
        READING_STATS.resumeSession();
        const auto& menu = std::get<MenuResult>(result.data);
        if (SETTINGS.orientation != menu.orientation) {
          applyOrientation(menu.orientation);
        }
#ifdef SAMOS_PRODUCT
        // Direction may have changed inside the menu; re-paginate before
        // the return render transposes a horizontal layout (or vice versa).
        applyVerticalChangeIfNeeded();
#endif
        toggleAutoPageTurn(menu.pageTurnRate);
#if FREEINK_DEVICE_EEGO_A4
        // EEGO's single-pass grayscale page must clear the menu first.
        pagesUntilFullRefresh = 1;
        forcedRefreshPending = true;
#endif
        if (!result.isCancelled) {
          onReaderMenuConfirm(static_cast<EpubReaderMenuActivity::MenuAction>(menu.action));
        }
      },
      epub->getTitle(), currentPage, totalPages, bookProgressPercent, SETTINGS.orientation,
      !currentPageFootnotes.empty(), !cachedBookmarks.empty());
}

ReaderRenderSpec EpubReaderActivity::effectiveRenderSpec(const uint16_t width, const uint16_t height) const {
#ifdef SAMOS_PRODUCT
  // Vertical text lays out transposed: the column length is the content
  // height and columns stack across the content width. Everything else
  // (font, spacing, alignment, indent) keeps its meaning along the column.
  if (readerVertical()) {
    auto spec = SETTINGS.readerRenderSpec(height, width);
    spec.collectTouchLinks = mappedInput.hasTouch();
    if (stylesDisabledForSession_) spec.embeddedStyle = false;
    spec.verticalText = true;
    return spec;
  }
#endif
  auto spec = SETTINGS.readerRenderSpec(width, height);
  spec.collectTouchLinks = mappedInput.hasTouch();
  if (stylesDisabledForSession_) spec.embeddedStyle = false;
  return spec;
}

#ifdef SAMOS_PRODUCT
bool EpubReaderActivity::readerVertical() const { return SETTINGS.samReaderVertical != 0; }

bool EpubReaderActivity::applyVerticalChangeIfNeeded() {
  if (appliedVertical_ == readerVertical()) return false;
  clearPendingWatermarkTurns();  // re-pagination invalidates the queued page
  appliedVertical_ = readerVertical();
  if (!section) return false;  // next section build picks the direction up
  RenderLock lock(*this);
  rememberCurrentContentOffset();
  cachedSpineIndex = currentSpineIndex;
  cachedChapterTotalPageCount = section->pageCount;
  nextPageNumber = section->currentPage;
#if SAM_READER_PAGE_CACHE
  for (int slot = 0; slot < kPageCacheSlots; ++slot) {
    prefetchedPage_[slot].reset();
    prefetchedValid_[slot] = false;
  }
#endif
  section.reset();  // re-paginate transposed; offset jump restores position
  LOG_INF("ERS", "Reading direction -> %s", appliedVertical_ ? "vertical" : "horizontal");
  return true;
}
#endif

#ifdef SAMOS_LEGACY_PRODUCT
namespace {
// Readers cannot send serial logs, so a failed chapter leaves one line on the card they
// can copy off: firmware, book, chapter, stage, cause and the heap at that moment.
constexpr char kSamErrorLogPath[] = "/samos-log.txt";
constexpr size_t kSamErrorLogMaxBytes = 32 * 1024;

void appendSamErrorLog(const std::string& bookPath, const int spine, const char* stage, const unsigned error) {
  char line[96];
  const int head = snprintf(
      line, sizeof(line), "%s up=%lus spine=%d stage=%s error=%u free=%u min=%u max=%u book=", CROSSPOINT_VERSION,
      static_cast<unsigned long>(millis() / 1000), spine, stage, error, static_cast<unsigned>(ESP.getFreeHeap()),
      static_cast<unsigned>(ESP.getMinFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
  if (head <= 0) return;
  std::string entry(line, std::min(static_cast<size_t>(head), sizeof(line) - 1));
  entry += bookPath;
  entry += '\n';
  HalFile file = Storage.open(kSamErrorLogPath, O_WRONLY | O_CREAT | O_APPEND);
  if (file && file.isOpen() && file.fileSize() > kSamErrorLogMaxBytes) {
    file.close();  // keep the card tidy: start over rather than grow without bound
    Storage.remove(kSamErrorLogPath);
    file = Storage.open(kSamErrorLogPath, O_WRONLY | O_CREAT | O_APPEND);
  }
  if (!file || !file.isOpen()) return;
  file.write(reinterpret_cast<const uint8_t*>(entry.data()), entry.size());
  file.flush();
  file.close();
}
}  // namespace
#endif

bool EpubReaderActivity::handleBuildFailure(const char* stage, const Section::BuildError error) {
  clearPendingWatermarkTurns();  // the page a queued turn waited for will not be built
  prebuildAfterJump_ = false;
  if (failedBuildSpine_ == currentSpineIndex) return false;
  bool retry = false;
#ifndef BOARD_HAS_PSRAM
  retry = error == Section::BuildError::OutOfMemory && !stylesDisabledForSession_ && SETTINGS.embeddedStyle != 0;
#endif
  if (retry) {
    // A page number is not a content position after CSS changes. Explicit
    // anchor/percentage/offset requests retain precedence over the displayed page.
    if (pendingPageJump == std::numeric_limits<uint16_t>::max()) {
      pendingPercentJump = true;
      pendingSpineProgress = 1.0f;
    }
    if (pendingAnchor.empty() && !pendingPercentJump && !pendingOffsetJump) {
      if (renderedSpineIndex_ == currentSpineIndex && currentPageVisibleOffset) {
        pendingOffsetJump = currentPageVisibleOffset;
      } else if (cachedSpineIndex == currentSpineIndex && cachedVisibleTextOffset) {
        pendingOffsetJump = cachedVisibleTextOffset;
      }
    }
    pendingPageJump.reset();
    clearDeferredReposition();
    nextPageNumber = 0;
    stylesDisabledForSession_ = true;
  }
  // v2.7: a failed build with readable pages is not a dead end. The old
  // path abandoned the section (deleting the partial), discarded the jump
  // target, and left the "索引失敗" screen where the next-page press did
  // nothing. Instead: retain the target as a deferred jump, keep the
  // section on its fallback page, shed rebuildable caches, and let the
  // background extension retry a bounded number of times; after that,
  // auto-retry blocks until a manual turn / new jump (manual retry via
  // the watermark escalation). Returning true re-renders the fallback.
  if (!retry && section && section->pageCount > 0) {
    if (pendingPercentJump) {
      const int estimatedTotal =
          std::max(static_cast<int>(section->pageCount), static_cast<int>(section->estimatedTotalPages()));
      cachedVisibleTextOffset.reset();
      cachedChapterTotalPageCount = estimatedTotal;
      deferredExactPage_ = false;
      unresolvedAnchor_.clear();
      restoreTargetPage_ = std::max(static_cast<int>(section->pageCount),
                                    static_cast<int>(pendingSpineProgress * estimatedTotal));
      unresolvedRestore_ = true;
    } else if (!pendingAnchor.empty()) {
      cachedVisibleTextOffset.reset();
      cachedChapterTotalPageCount =
          std::max(static_cast<int>(section->pageCount), static_cast<int>(section->estimatedTotalPages()));
      deferredExactPage_ = false;
      unresolvedAnchor_ = pendingAnchor;
      restoreTargetPage_ = static_cast<int>(section->pageCount) + PARTIAL_REBUILD_START_MARGIN;
      unresolvedRestore_ = true;
    } else if (pendingOffsetJump.has_value()) {
      cachedVisibleTextOffset = pendingOffsetJump;
      cachedChapterTotalPageCount = 0;
      deferredExactPage_ = false;
      unresolvedAnchor_.clear();
      restoreTargetPage_ = std::max(static_cast<int>(section->pageCount), nextPageNumber);
      unresolvedRestore_ = true;
    } else if (pendingPageJump.has_value()) {
      cachedVisibleTextOffset.reset();
      cachedChapterTotalPageCount =
          std::max(static_cast<int>(section->pageCount), static_cast<int>(section->estimatedTotalPages()));
      unresolvedAnchor_.clear();
      if (*pendingPageJump == std::numeric_limits<uint16_t>::max()) {
        // Last-page sentinel: retain as a ratio target at the spine end.
        deferredExactPage_ = false;
        restoreTargetPage_ = std::max(0, cachedChapterTotalPageCount - 1);
      } else {
        deferredExactPage_ = true;
        restoreTargetPage_ = *pendingPageJump;
      }
      unresolvedRestore_ = true;
    }
    // An already-deferred target (background extension failure) is kept
    // verbatim; no target at all (ordinary lookahead failure) simply
    // keeps the readable section and blocks auto-retry below.
    if (unresolvedRestore_) {
      cachedSpineIndex = currentSpineIndex;
      deferredExplicitJump_ = deferredExplicitJump_ || explicitJumpInFlight_;
    }
    explicitJumpInFlight_ = false;
    pendingPercentJump = false;
    percentJumpHasOrigin_ = false;
    pendingAnchor.clear();
    pendingOffsetJump.reset();
    pendingPageJump.reset();
    if (section->isBuilding()) section->suspendBuild();
    if (section->pageCount == 0) {
      // Persisting the partial failed too (SD error): nothing readable to
      // fall back to, so take the ordinary error path.
      disarmForegroundBuild();
      buildPopupPending = false;
      finishPercentBuildInBackground_ = false;
      failedBuildSpine_ = currentSpineIndex;
      failedBuildError_ = error;
      automaticPageTurnActive = false;
      LOG_ERR("ERS", "Build failed with no readable fallback: spine=%d stage=%s error=%u", currentSpineIndex, stage,
              static_cast<unsigned>(error));
      return false;
    }
    section->currentPage =
        std::clamp(section->currentPage, 0, static_cast<int>(section->pageCount) - 1);
    if (auto* css = epub->getCssParser()) css->clear();
    discardOverlayPage();
    currentPageLinks.clear();
    currentPageFootnotes.resize(0);
    if (auto* cache = renderer.getFontCacheManager()) cache->releaseSdFontCaches();
    buildHeapPaused = false;
    buildPopupPending = false;
    disarmForegroundBuild();
    finishPercentBuildInBackground_ = false;
    failedBuildSpine_ = -1;
    failedBuildError_ = error;
    ++buildFailureRetries_;
    if (buildFailureRetries_ > MAX_BUILD_FAILURE_AUTO_RETRIES) buildAutoRetryBlocked_ = true;
#ifdef SAMOS_LEGACY_PRODUCT
    appendSamErrorLog(epub->getPath(), currentSpineIndex, stage, static_cast<unsigned>(error));
#endif
    LOG_ERR("ERS",
            "Build failed but deferred: spine=%d stage=%s error=%u fallback=%d/%d target=%d retry=%d blocked=%d "
            "(free=%u, maxAlloc=%u)",
            currentSpineIndex, stage, static_cast<unsigned>(error), section->currentPage, section->pageCount,
            unresolvedRestore_ ? restoreTargetPage_ : -1, buildFailureRetries_, buildAutoRetryBlocked_,
            static_cast<unsigned>(ESP.getFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
    requestUpdate();
    return true;
  }
  if (section) section->abandonBuild();
  section.reset();
  if (auto* css = epub->getCssParser()) css->clear();
  discardOverlayPage();
  currentPageLinks.clear();
  currentPageFootnotes.resize(0);
  if (auto* cache = renderer.getFontCacheManager()) cache->releaseSdFontCaches();
  buildHeapPaused = false;
  buildPopupPending = false;
  disarmForegroundBuild();
  finishPercentBuildInBackground_ = false;
  if (!retry) {
    // A failed percent jump must not stay pending and re-trigger an
    // indexing build on whatever spine is opened next.
    pendingPercentJump = false;
    percentJumpHasOrigin_ = false;
  }
  failedBuildSpine_ = retry ? -1 : currentSpineIndex;
  failedBuildError_ = error;
#ifdef SAMOS_LEGACY_PRODUCT
  appendSamErrorLog(epub->getPath(), currentSpineIndex, stage, static_cast<unsigned>(error));
#endif
  LOG_ERR("ERS", "Build failed: spine=%d stage=%s error=%u retryWithoutCss=%d (free=%u, min=%u, maxAlloc=%u)",
          currentSpineIndex, stage, static_cast<unsigned>(error), retry, static_cast<unsigned>(ESP.getFreeHeap()),
          static_cast<unsigned>(ESP.getMinFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
  if (retry) {
    requestUpdate();
  } else {
    automaticPageTurnActive = false;
  }
  return retry;
}

bool EpubReaderActivity::buildTickHeapGate() {
  size_t freeHeap = ESP.getFreeHeap();
  size_t maxBlock = ESP.getMaxAllocHeap();
  bool paused = freeHeap < BACKGROUND_BUILD_MIN_FREE_HEAP || maxBlock < BACKGROUND_BUILD_MIN_MAX_ALLOC;
  if (paused && !buildHeapShedDone_ && !renderer.getTtfFonts().empty()) {
    // Shed rebuildable SD-font caches before giving up on the background
    // build: a gate that stays paused leaves the watermark where it is,
    // and the next page turns then index synchronously in the foreground
    // (which ignores this gate) under a static popup. TTF only, mirroring
    // the foreground build: releasing builtin/cpfont caches drops the
    // persistent advance table and forces SD metric re-reads. Once per
    // pause episode, so a still-paused gate does not thrash the caches on
    // every loop tick.
    if (auto* cache = renderer.getFontCacheManager()) cache->releaseSdFontCaches();
    buildHeapShedDone_ = true;
    freeHeap = ESP.getFreeHeap();
    maxBlock = ESP.getMaxAllocHeap();
    paused = freeHeap < BACKGROUND_BUILD_MIN_FREE_HEAP || maxBlock < BACKGROUND_BUILD_MIN_MAX_ALLOC;
    LOG_DBG("ERS", "Background build heap gate after font shed: paused=%d free=%u maxAlloc=%u", paused,
            static_cast<unsigned>(freeHeap), static_cast<unsigned>(maxBlock));
  }
  if (!paused) buildHeapShedDone_ = false;
  if (paused != buildHeapPaused) {
    LOG_DBG("ERS", "Background build heap gate %s (free=%u maxAlloc=%u)", paused ? "paused" : "resumed",
            static_cast<unsigned>(freeHeap), static_cast<unsigned>(maxBlock));
  }
  buildHeapPaused = paused;
#ifndef BOARD_HAS_PSRAM
  if (buildHeapPaused && !stylesDisabledForSession_ && SETTINGS.embeddedStyle != 0) return true;
#endif
  return !buildHeapPaused;
}

void EpubReaderActivity::showBuildPopup(GfxRenderer& renderer, int& pagesUntilFullRefresh) {
  if (!buildPopupPending || !renderer.hasFrameBuffer()) return;
  GUI.drawPopup(renderer, tr(STR_INDEXING));
  pagesUntilFullRefresh = 1;
  buildPopupPending = false;
}

void EpubReaderActivity::armForegroundBuild() {
  foregroundBuildCancel_.store(false, std::memory_order_relaxed);
  foregroundBuildStartMs_.store(millis(), std::memory_order_relaxed);
  foregroundBuildActive_.store(true, std::memory_order_relaxed);
}

void EpubReaderActivity::disarmForegroundBuild() {
  foregroundBuildActive_.store(false, std::memory_order_relaxed);
}

EpubReaderActivity::ForegroundBuildResult EpubReaderActivity::runForegroundBuild(
    const char* stage, const int targetPage, const std::optional<uint32_t>& offsetJump, const bool popupAlreadyShown) {
  // An anchor already covered by the on-disk partial/finalized map needs no
  // build at all; inside the loop only the in-RAM build anchors are polled,
  // so each chunk does not re-open and re-scan the anchor map on SD.
  const bool anchorJump = !pendingAnchor.empty();
  const auto targetReached = [&]() {
    if (section->isBuildComplete()) return true;
    if (anchorJump) return section->findAnchorDuringBuild(pendingAnchor).has_value();
    if (offsetJump.has_value()) return section->buildReachedVisibleTextOffset(*offsetJump);
    return static_cast<int>(section->pageCount) > targetPage;
  };
  if ((anchorJump && section->findAnchor(pendingAnchor).has_value()) || targetReached()) {
    disarmForegroundBuild();  // caller may have armed before startBuild
    return ForegroundBuildResult::Reached;
  }

  // Cancellation is armed before startBuild (zip inflation included) by the
  // caller; arm here only if it was not, so a cancel already latched during
  // inflation is not cleared. The grace period ignores the tail of the
  // contact/press that turned the page or opened the chapter.
  if (!foregroundBuildActive_.load(std::memory_order_relaxed)) armForegroundBuild();
  const unsigned long buildStartMs = foregroundBuildStartMs_.load(std::memory_order_relaxed);
  unsigned long lastProgressMs = millis();
  unsigned long lastPopupMs = millis();
  uint32_t lastBytes = section->buildBytesConsumed();
  // builtPageCount, not pageCount: during a partial catch-up pageCount is
  // pinned at the old watermark while the rebuild re-lays those pages.
  uint16_t lastPages = section->builtPageCount();
  int lastPopupPercent = -1;
  bool popupShown = popupAlreadyShown;
  bool stoppedEarly = false;
  bool cancelled = false;
  const auto drawProgress = [&]() {
    if (!renderer.hasFrameBuffer()) return;
    const int percent = section->buildProgressPercent();
    char popupText[48];
    snprintf(popupText, sizeof(popupText), "%s %d%%", tr(STR_INDEXING), percent);
    const Rect popupRect = GUI.drawPopup(renderer, popupText, false);  // fillPopupProgress flushes once
    GUI.fillPopupProgress(renderer, popupRect, percent);
    pagesUntilFullRefresh = 1;
    popupShown = true;
    lastPopupPercent = percent;
    lastPopupMs = millis();
  };
  if (popupShown) drawProgress();

  while (!targetReached()) {
    const unsigned long now = millis();
    if (foregroundBuildCancel_.load(std::memory_order_relaxed)) {
      if (now - buildStartMs < FOREGROUND_BUILD_CANCEL_GRACE_MS) {
        foregroundBuildCancel_.store(false, std::memory_order_relaxed);
      } else {
        LOG_DBG("ERS", "Foreground build (%s) cancelled at page %d/%d (%u/%u bytes)", stage, section->currentPage,
                section->pageCount, static_cast<unsigned>(section->buildBytesConsumed()),
                static_cast<unsigned>(section->buildTotalBytes()));
        stoppedEarly = true;
        cancelled = true;
        break;
      }
    }
    // Foreground budget (v3.6, see header): once something readable
    // exists, stop holding the popup and let the caller show it while the
    // background build finishes to the retained target. With nothing
    // built yet there is no fallback page, so only the stall guard below
    // bounds the wait for the first page.
    if (now - buildStartMs >= FOREGROUND_BUILD_BUDGET_MS && section->pageCount > 0) {
      LOG_DBG("ERS", "Foreground build (%s) budget reached: page %d/%d bytes %u/%u in %lums; deferring", stage,
              section->currentPage, section->pageCount, static_cast<unsigned>(section->buildBytesConsumed()),
              static_cast<unsigned>(section->buildTotalBytes()), now - buildStartMs);
      stoppedEarly = true;
      break;
    }
    if (now - lastProgressMs >= FOREGROUND_BUILD_STALL_MS) {
      LOG_ERR("ERS", "Foreground build (%s) stalled: page %d/%d bytes %u/%u in %lums", stage, section->currentPage,
              section->pageCount, static_cast<unsigned>(section->buildBytesConsumed()),
              static_cast<unsigned>(section->buildTotalBytes()), now - buildStartMs);
      stoppedEarly = true;
      break;
    }
    // One page per chunk: the old 8-page chunk overshot the page the
    // reader actually asked for, so a turn past the watermark (or a
    // chapter open) waited for up to 7 unrequested pages under a static
    // popup, with no progress, cancel or timeout.
    if (!section->buildSomeMore(1)) {
      disarmForegroundBuild();
      return ForegroundBuildResult::Failed;
    }
    if (section->buildBytesConsumed() != lastBytes || section->builtPageCount() != lastPages) {
      lastBytes = section->buildBytesConsumed();
      lastPages = section->builtPageCount();
      lastProgressMs = millis();
    }
    // A slow chunk that laid out its page is progress, however long it
    // took (image-heavy or glyph-cache-cold pages): lastProgressMs above
    // already recorded it. The old per-chunk stall stopped the build here
    // even though the watermark had just advanced, discarding a large
    // jump one slow page at a time. A truly hung chunk never returns to
    // this check anyway; the no-progress stall above bounds the rest.
    if (!popupShown && millis() - buildStartMs >= BUILD_POPUP_DEADLINE_MS) {
      drawProgress();
    } else if (popupShown && renderer.hasFrameBuffer() &&
               ((section->buildProgressPercent() >= lastPopupPercent + 2 &&
                 millis() - lastPopupMs >= BUILD_POPUP_MIN_INTERVAL_MS) ||
                millis() - lastPopupMs >= 2000)) {
      // Each progress redraw is a blocking e-ink FAST_REFRESH. The old
      // "+2% OR 2 s" rule refreshed up to 50 times on a fast build that
      // crossed the whole spine in seconds -- the popup, not the layout,
      // became the bottleneck. Require both a visible step and a minimum
      // interval (the 2 s term still guarantees liveness on slow builds);
      // cancel/stall checks above are per-chunk and unaffected.
      drawProgress();
    }
  }
  disarmForegroundBuild();
  buildPopupPending = false;
  LOG_DBG("ERS", "Foreground build (%s) %s: page %d/%d bytes %u/%u in %lums", stage,
          stoppedEarly ? "stopped early" : "reached target", section->currentPage, section->pageCount,
          static_cast<unsigned>(section->buildBytesConsumed()), static_cast<unsigned>(section->buildTotalBytes()),
          millis() - buildStartMs);
  if (cancelled) return ForegroundBuildResult::Cancelled;
  return stoppedEarly ? ForegroundBuildResult::StoppedEarly : ForegroundBuildResult::Reached;
}

void EpubReaderActivity::openDictionaryWordSelect() {
  clearPendingWatermarkTurns();  // leaving the page for word selection drops queued turns
  if (SETTINGS.dictionaryName[0] == '\0') {
    showDictionaryMessage = true;
    dictionaryMessageTime = millis();
    requestUpdate();
    return;
  }
  if (!section) return;
  auto page = section->loadPage(section->currentPage);
  if (!page) return;

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;
  orientedMarginRight += SETTINGS.screenMargin;
  const int contentWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const int cellWidth =
      renderer.getLineHeight(SETTINGS.getReaderFontId(), SETTINGS.getReaderLineCompression());
#ifdef SAMOS_PRODUCT
  const bool vertical = readerVertical();
#else
  constexpr bool vertical = false;
#endif

  startActivityForResultWith<DictionaryWordSelectActivity>(
      [this](const ActivityResult&) {
        READING_STATS.resumeSession();
        requestUpdate();
      },
      std::move(page), orientedMarginLeft, orientedMarginTop, vertical, contentWidth, cellWidth);
}

#ifdef ENABLE_CHINESE_VERSION
bool EpubReaderActivity::maybeOfferCompleteChineseFont() {
  if (SETTINGS.sdFontFamilyName[0] != '\0') {
    pendingMissingChineseCodepoint_.store(0, std::memory_order_relaxed);
    return false;
  }

  const uint32_t codepoint = pendingMissingChineseCodepoint_.exchange(0, std::memory_order_relaxed);
  if (codepoint == 0 || FontDownloadActivity::wasChineseFontPromptShownThisBoot()) return false;

  LOG_INF("FONT", "Missing built-in Chinese glyph U+%04X; offering automatic NotoSansSC install",
          static_cast<unsigned>(codepoint));
  auto downloader =
      makeUniqueNoThrow<FontDownloadActivity>(renderer, mappedInput, FontDownloadActivity::Purpose::ReaderAutoInstall);
  if (!downloader) {
    LOG_ERR("FONT", "OOM allocating FontDownloadActivity (%zu bytes)", sizeof(FontDownloadActivity));
    return false;
  }
  startActivityForResult(std::move(downloader), [this](const ActivityResult&) {
    READING_STATS.resumeSession();
    requestUpdate();
  });
  return true;
}
#endif
void EpubReaderActivity::openFootnoteSelect(const bool reopenMenuOnCancel) {
  clearPendingWatermarkTurns();
  if (!section || currentPageFootnotes.empty()) return;
  if (currentPageFootnotes.size() == 1) {
    navigateToHref(currentPageFootnotes[0].href, true);
    return;
  }

  auto page = section->loadPage(section->currentPage);
  if (!page) return;

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;
  orientedMarginRight += SETTINGS.screenMargin;
  const int contentWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const int cellWidth =
      renderer.getLineHeight(SETTINGS.getReaderFontId(), SETTINGS.getReaderLineCompression());
#ifdef SAMOS_PRODUCT
  const bool vertical = readerVertical();
#else
  constexpr bool vertical = false;
#endif
  auto selector = makeUniqueNoThrow<EpubReaderFootnoteSelectActivity>(
      renderer, mappedInput, std::move(page), orientedMarginLeft, orientedMarginTop, vertical, contentWidth,
      cellWidth);
  if (!selector) {
    LOG_ERR("ERA", "OOM: EpubReaderFootnoteSelectActivity");
    return;
  }
  startActivityForResult(std::move(selector), [this, reopenMenuOnCancel](const ActivityResult& result) {
    READING_STATS.resumeSession();
    if (result.isCancelled) {
      if (reopenMenuOnCancel) {
        openReaderMenu();
      } else {
        requestUpdate();
      }
      return;
    }
    const auto& footnoteResult = std::get<FootnoteResult>(result.data);
    navigateToHref(footnoteResult.href, true);
    requestUpdate();
  });
}

void EpubReaderActivity::loop() {
  if (pendingLineSpacingEditor >= 0 && !overlayPopup.isActive()) {
    const int mode = pendingLineSpacingEditor;
    pendingLineSpacingEditor = -1;
    openLineSpacingEditor(mode);
    return;
  }
  if (samAutoPageTurnRequested()) { samAutoPageTurnRequested() = false; toggleAutoPageTurn(pageTurnRate); }
  if (loadFailurePopup.isActive()) {
    loadFailurePopup.handleInput(mappedInput, [this] { requestUpdate(); });
    return;
  }
  if (!epub) {
    finish();
    return;
  }

  // A foreground build (percent jump, chapter open, or a page turn that
  // outran the watermark) is indexing on the render task. Back or a touch
  // cancels it (the builder polls the flag between chunks); every other
  // input is swallowed so page turns/menus cannot mutate the section the
  // builder is laying out.
  if (foregroundBuildActive_.load(std::memory_order_relaxed)) {
    // Nothing queued before/during the build may fire the moment it lands:
    // a queued manual turn (or the auto-turn timer) would turn straight
    // back past the watermark and re-enter indexing -- the cancel chain.
    pendingManualTurn = 0;
    lastPageTurnTime = millis();
    int touchX = 0;
    int touchY = 0;
    const bool backPressed = mappedInput.wasPressed(MappedInputManager::Button::Back);
    const bool backReleased = mappedInput.wasReleased(MappedInputManager::Button::Back);
    if (backReleased) ignoreBackReleaseAfterBuild_ = false;  // tail consumed here
    if (backPressed) {
      ignoreBackReleaseAfterBuild_ = true;
      ignoreBackReleaseUntilMs_ = millis() + 3000;
    }
    // Touch during indexing only cancels, never turns. A short tap counts:
    // wasScreenTouchDown alone needs a >=90 ms held candidate, so ordinary
    // taps to cancel were swallowed and the popup looked unresponsive.
    if (backPressed || backReleased || mappedInput.wasScreenTapped(touchX, touchY) ||
        mappedInput.wasScreenTouchDown(touchX, touchY)) {
      // Cancelling the build is also cancelling any turn queued behind it.
      clearPendingWatermarkTurns();
      foregroundBuildCancel_.store(true, std::memory_order_relaxed);
      // Kill the rest of this contact so its lift is not re-read as a page
      // turn once the build lands (no-op if the tap already ended).
      gpio.suppressTouchContact();
    }
    return;
  }
  // The Back press that cancelled a build: swallow its release instead of
  // letting handleBackNavigation() exit the reader on it.
  if (ignoreBackReleaseAfterBuild_) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      ignoreBackReleaseAfterBuild_ = false;
      return;
    }
    if (millis() > ignoreBackReleaseUntilMs_) {
      ignoreBackReleaseAfterBuild_ = false;
    } else if (mappedInput.isHeld(MappedInputManager::Button::Back)) {
      return;
    }
  }

  if (fontPromptState != FontPromptState::Idle) {
    lastPageTurnTime = millis();
    handleFontPreloadPrompt();
    return;
  }
  // Child activities suspend this loop; their temporary Overlay::None is not
  // a return to reading. Panel/tool switches retain the same preview session.
  if (overlay == Overlay::None && fontPreview.active()) {
    lastPageTurnTime = millis();
    finishFontPreview();
    return;
  }

#ifdef ENABLE_CHINESE_VERSION
  if (maybeOfferCompleteChineseFont()) return;
#endif

  READING_STATS.tickActiveSession();
  rememberBookOnceRendered();

  // Someone else turned the screen while this reader was stacked (the control
  // center's orientation tile). Reflow before the next render, or the page
  // would be drawn with a layout built for the previous frame size.
  if (appliedOrientation != SETTINGS.orientation) {
    applyOrientation(SETTINGS.orientation);
    requestUpdate();
    return;
  }
#ifdef SAMOS_PRODUCT
  // Reading direction changed in the reader menu / Text panel while this
  // reader was stacked or under an overlay: re-paginate before rendering.
  if (overlay == Overlay::None && applyVerticalChangeIfNeeded()) {
    requestUpdate();
    return;
  }
#endif

#if !FREEINK_DEVICE_READPICO
  constexpr unsigned long IDLE_PREWARM_DEBOUNCE_MS = 400;
  auto* fcm = renderer.getFontCacheManager();
  {
    RenderLock lock(RenderLock::Mode::Try);
#if SAM_READER_PAGE_CACHE
    // The idle page cache renders the whole next page (glyphs included) on
    // the render task; the main-loop glyph prewarm below would only repeat
    // that work while blocking touch sampling. It stays as the fallback for
    // cache-ineligible pages (AA off, background on, inverted, ...).
    const bool pageCacheCoversPrewarm = pageCacheEligible();
#else
    constexpr bool pageCacheCoversPrewarm = false;
#endif
    if (!pageCacheCoversPrewarm && !readerInputPending() && lock.ownsLock() && section && !section->isBuilding() &&
        renderer.hasFrameBuffer() &&
        lastRenderCompleteMs != 0 && millis() - lastRenderCompleteMs > IDLE_PREWARM_DEBOUNCE_MS &&
        ESP.getFreeHeap() > RENDER_MIN_FREE_HEAP && ESP.getMaxAllocHeap() > BACKGROUND_BUILD_MIN_MAX_ALLOC && fcm &&
        fcm->canIdlePrewarm(SETTINGS.getReaderFontId()) &&
        (idlePrewarmSpine != currentSpineIndex || idlePrewarmPage != section->currentPage)) {
      idlePrewarmSpine = currentSpineIndex;
      idlePrewarmPage = section->currentPage;
      const int nextPage = section->currentPage + 1;
      if (nextPage < static_cast<int>(section->pageCount)) {
        if (const auto p = section->loadPage(nextPage)) {
          const auto t0 = millis();
          auto scope = fcm->createPrewarmScope();
          p->render(renderer, SETTINGS.getReaderFontId(), 0, 0);
          scope.endScanAndPrewarm();
          LOG_DBG("ERS", "Idle prewarm: page %d in %lums", nextPage, millis() - t0);
        }
      }
    }
  }

#endif

  if (!updateChapterBuild()) return;

  const bool atEndOfBook = currentSpineIndex > 0 && currentSpineIndex >= epub->getSpineItemsCount();
  clearEndOfBookOptionsIfNeeded();

  if (SETTINGS.removeReadBooksFromRecents) {
    if (atEndOfBook && !recentsEntryRemoved) {
      recentsEntryRemoved = RECENT_BOOKS.removeByPath(epub->getPath());
    } else if (!atEndOfBook && recentsEntryRemoved) {
      RECENT_BOOKS.addBook(epub->getPath(), epub->getTitle(), epub->getAuthor(), epub->getThumbBmpPath());
      recentsEntryRemoved = false;
    }
  }

  if (atEndOfBook) {
    pendingReadFolderMove = SETTINGS.moveFinishedToReadFolder && !isInReadFolder(epub->getPath());
  } else {
    pendingReadFolderMove = false;
  }

  const auto touch =
      ReaderUtils::detectTouchPageTurn(renderer, mappedInput,
#ifdef SAMOS_PRODUCT
                                     ReaderUtils::isRtlBookLanguage(epub->getLanguage()) || readerVertical()
#else
                                     ReaderUtils::isRtlBookLanguage(epub->getLanguage())
#endif
            );

  if (showBookmarkMessage && (millis() - bookmarkMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showBookmarkMessage = false;
    requestUpdate();
  }

  if (showDictionaryMessage && (millis() - dictionaryMessageTime) >= ReaderUtils::BOOKMARK_MESSAGE_DURATION_MS) {
    showDictionaryMessage = false;
    requestUpdate();
  }

  // The toolbar reader menu owns all input while shown, ahead of the automatic page turn
  // below: the More panel's rate popup switches automatic turning on and leaves the panel
  // open, so the timer must neither flip the page under it nor eat the panel's next
  // Confirm/Back release.
  if (overlay != Overlay::None) {
    if (usesToolbarMenu()) {
      // Hold the interval at zero elapsed so closing the panel starts a fresh one.
      lastPageTurnTime = millis();
      handleOverlayInput();
      return;
    }
    // The style was switched off while an overlay was up (Settings reached via
    // the More panel); fall back to the clean page.
    overlay = Overlay::None;
    discardOverlayPage();
    requestUpdate();
    return;
  }

  switch (mappedInput.homeButtonAction()) {
    case HomeButtonAction::ReaderMenu:
    case HomeButtonAction::Bookmark:
    case HomeButtonAction::Sync:
    case HomeButtonAction::Dictionary:
    case HomeButtonAction::Footnotes:
      automaticPageTurnActive = false;
      break;
    default:
      break;
  }

  if (automaticPageTurnActive) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
        mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        ReaderUtils::isTouchMenuGesture(renderer, mappedInput,
#ifdef SAMOS_PRODUCT
                                      ReaderUtils::isRtlBookLanguage(epub->getLanguage()) || readerVertical()
#else
                                      ReaderUtils::isRtlBookLanguage(epub->getLanguage())
#endif
            )) {
      automaticPageTurnActive = false;
      requestUpdate();
      return;
    }

    if (!section) {
      requestUpdate();
      return;
    }

    if (RenderLock::peek()) {
      lastPageTurnTime = millis();
      return;
    }

    if ((millis() - lastPageTurnTime) >= pageTurnDuration) {
      const bool succeeded = pageTurn(true);
      notePageTurn(true, succeeded);
      requestUpdate();
      return;
    }
  }

  // While the end-of-book suggestion menu is up it owns Confirm/Back/navigation, so it
  // gets this tick's input first and the long-press shortcuts below stay inert behind it
  // -- a hold there must not drop a bookmark onto the suggestion screen or paint the
  // dictionary word picker over it. Anything the menu does not handle (long-press Back to
  // the file browser, say) still falls through to the regular handlers.
  if (handleEndOfBookMenu()) {
    return;
  }
  const bool endOfBookMenuOpen = endOfBookMenuActive();

  const unsigned long confirmHoldMs = confirmLongPressThreshold();
  // wasLongPressed() suppresses the release that follows it, so leave it unpolled while
  // the end-of-book menu owns Confirm -- otherwise the menu never sees that release.
  const bool confirmLongPressed = !endOfBookMenuOpen && confirmHoldMs != 0 &&
                                  mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, confirmHoldMs);
  const bool confirmReleased = mappedInput.wasReleased(MappedInputManager::Button::Confirm);
  if (confirmLongPressed) {
    switch (SETTINGS.longPressMenuFunction) {
      case CrossPointSettings::LP_MENU_BOOKMARK:
        addBookmark();
        showBookmarkMessage = true;
        bookmarkMessageTime = millis();
        requestUpdate();
        break;
      case CrossPointSettings::LP_MENU_KOSYNC:
#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
        if (wereadBookId_[0] && mappedInput.getHeldTime() >= ReaderUtils::GO_HOME_MS && launchWeReadSync()) return;
#endif
        if (mappedInput.getHeldTime() >= ReaderUtils::GO_HOME_MS && launchKOReaderSync()) return;
        break;
      case CrossPointSettings::LP_MENU_DICTIONARY:
        if (mappedInput.getHeldTime() >= ReaderUtils::BOOKMARK_HOLD_MS) {
          openDictionaryWordSelect();
          return;
        }
        break;
      case CrossPointSettings::LP_MENU_READER_MENU:
      case CrossPointSettings::LP_MENU_DISABLED:
      default:
        break;
    }
  }

  if (!endOfBookMenuOpen) {
    switch (mappedInput.homeButtonAction()) {
      case HomeButtonAction::Bookmark:
        if (!showBookmarkMessage) {
          addBookmark();
          showBookmarkMessage = true;
          bookmarkMessageTime = millis();
          requestUpdate();
        }
        return;
      case HomeButtonAction::Sync:
#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
        if (wereadBookId_[0]) {
          launchWeReadSync();
          return;
        }
#endif
        launchKOReaderSync();
        return;
      case HomeButtonAction::Dictionary:
        if (!showDictionaryMessage) openDictionaryWordSelect();
        return;
      case HomeButtonAction::ReaderMenu:
        if (usesToolbarMenu() && section)
          openOverlay(Overlay::Toolbar);
        else
          openReaderMenu();
        return;
      default:
        break;
    }
  }

  // Link taps take priority over the reader-menu and page-turn zones.
  if (!atEndOfBook && !currentPageLinks.empty() && SETTINGS.touchReaderControls && mappedInput.hasTouch()) {
    int touchX = 0;
    int touchY = 0;
    if (mappedInput.wasScreenTapped(touchX, touchY)) {
      const auto* link = EpubReaderUtils::linkAtPoint(currentPageLinks, touchX, touchY, currentPageLinkMarginLeft,
                                                      currentPageLinkMarginTop);
      if (link) {
        navigateToHref(link->href, true);
        return;
      }
    }
  }

#ifdef SAMOS_PRODUCT
  // 3x3 touch-zone actions that are neither page turns nor the menu (the
  // menu cell opens through isTouchMenuGesture below). Link taps above keep
  // priority; the toolbar overlay and the full-screen reader menu own all
  // input while open, so the grid never applies under a menu.
  if (!atEndOfBook && !endOfBookMenuOpen) {
    if (touch.zoneAction == CrossPointSettings::SAM_ZONE_BOOKMARK) {
      if (!showBookmarkMessage) {
        addBookmark();
        showBookmarkMessage = true;
        bookmarkMessageTime = millis();
        requestUpdate();
      }
      return;
    }
    if (touch.zoneAction == CrossPointSettings::SAM_ZONE_DICTIONARY) {
      if (!showDictionaryMessage) openDictionaryWordSelect();
      return;
    }
  }
#endif

  if (confirmReleased ||
      ReaderUtils::isTouchMenuGesture(renderer, mappedInput,
#ifdef SAMOS_PRODUCT
                                      ReaderUtils::isRtlBookLanguage(epub->getLanguage()) || readerVertical()
#else
                                      ReaderUtils::isRtlBookLanguage(epub->getLanguage())
#endif
            )) {
    // Toolbar style: the page is on screen and in the framebuffer, so paint the
    // toolbar over it (one refresh) instead of pushing a full-screen menu.
    if (usesToolbarMenu() && section) {
      pendingManualTurn = 0;
      openOverlay(Overlay::Toolbar);
    } else {
      openReaderMenu();
    }
  }

  if (footnoteDepth > 0 && mappedInput.wasReleased(MappedInputManager::Button::Back) &&
      mappedInput.getHeldTime() < ReaderUtils::GO_BACK_OR_HOME_MS) {
    restoreSavedPosition();
    return;
  }

  if (handleBackNavigation()) {
    return;
  }

  if ((!endOfBookMenuOpen && mappedInput.homeButtonAction() == HomeButtonAction::Footnotes) ||
      (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FOOTNOTES &&
       mappedInput.wasReleased(MappedInputManager::Button::Power) &&
       !mappedInput.wasReleased(MappedInputManager::Button::Down))) {
    if (footnoteDepth > 0) {
      restoreSavedPosition();
    } else {
      openFootnoteSelect(false);
    }
    return;
  }

  constexpr unsigned long kMinManualTurnGapMs = 200;
  const bool turnGuardActive = RenderLock::peek() || (millis() - lastPageTurnTime) < kMinManualTurnGapMs;
  if (pendingManualTurn != 0 && !turnGuardActive) {
    if (!section) {
      pendingManualTurn = 0;
      return;
    }
    const bool forward = pendingManualTurn > 0;
    pendingManualTurn = 0;
    const bool succeeded = pageTurn(forward);
    notePageTurn(forward, succeeded);
    requestUpdate();
    return;
  }

  // Fire a turn queued at the build watermark once its page exists. Any
  // input this frame wins first (a reverse press clears the queue in
  // pageTurn(), a forward press is a new intent on top of it), and the
  // manual turn guard paces queued turns like manual ones so each flip
  // gets its refresh instead of coalescing into one jump.
  // Edge-pending only: held touch/key must not block a queued turn whose
  // page is ready (v2.4's readerInputPending() gate did exactly that).
  if (!endOfBookMenuOpen && !automaticPageTurnActive && !turnGuardActive && !readerInputEdgePending() &&
      consumePendingWatermarkTurn()) {
    notePageTurn(true, true);
    requestUpdate();
    return;
  }

  auto [prevTriggered, nextTriggered, fromTilt] = ReaderUtils::detectPageTurn(mappedInput);
  prevTriggered = prevTriggered || touch.prev;
  nextTriggered = nextTriggered || touch.next;
  if (!prevTriggered && !nextTriggered) {
    return;
  }

  if (handleEndOfBookPageTurn(prevTriggered, nextTriggered)) {
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Power) &&
      mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    return;
  }

  const unsigned long heldMs = (touch.prev || touch.next) ? touch.heldMs : mappedInput.getHeldTime();
  const bool longPress = !fromTilt && heldMs >= ReaderUtils::SKIP_HOLD_MS;
  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.CHAPTER_SKIP) {
    const bool succeeded = skipPages(nextTriggered ? 1 : -1);
    notePageTurn(false, succeeded);
    requestUpdate();
    return;
  }

  if (longPress && SETTINGS.longPressButtonBehavior == SETTINGS.ORIENTATION_CHANGE) {
    const uint8_t newOrientation =
        nextTriggered ? (SETTINGS.orientation - 1 + SETTINGS.ORIENTATION_COUNT) % SETTINGS.ORIENTATION_COUNT
                      : (SETTINGS.orientation + 1) % SETTINGS.ORIENTATION_COUNT;
    applyOrientation(newOrientation);
    requestUpdate();
    return;
  }

  if (!section) {
    requestUpdate();
    return;
  }

  if (turnGuardActive) {
    activityManager.cancelIdleRender("turn guard");
    pendingManualTurn = prevTriggered ? -1 : 1;
    return;
  }

  if (prevTriggered) {
    const bool succeeded = pageTurn(false);
    notePageTurn(false, succeeded);
  } else {
    const bool succeeded = pageTurn(true);
    notePageTurn(true, succeeded);
  }
  requestUpdate();
}

bool EpubReaderActivity::jumpToFraction(float fraction) {
  if (!epub || !std::isfinite(fraction)) return false;
  clearPendingWatermarkTurns();  // a jump supersedes any queued turn
  const size_t bookSize = epub->getBookSize();
  if (bookSize == 0) return false;
  fraction = std::clamp(fraction, 0.0f, 1.0f);

  const size_t targetSize =
      fraction >= 1.0f ? bookSize - 1 : static_cast<size_t>(static_cast<double>(bookSize) * fraction);

  const int spineCount = epub->getSpineItemsCount();
  if (spineCount == 0) return false;

  int targetSpineIndex = spineCount - 1;
  size_t prevCumulative = 0;

  for (int i = 0; i < spineCount; i++) {
    const size_t cumulative = epub->getCumulativeSpineItemSize(i);
    if (targetSize <= cumulative) {
      targetSpineIndex = i;
      prevCumulative = (i > 0) ? epub->getCumulativeSpineItemSize(i - 1) : 0;
      break;
    }
  }

  const size_t cumulative = epub->getCumulativeSpineItemSize(targetSpineIndex);
  const size_t spineSize = (cumulative > prevCumulative) ? (cumulative - prevCumulative) : 0;
  pendingSpineProgress =
      (spineSize == 0) ? 0.0f : static_cast<float>(targetSize - prevCumulative) / static_cast<float>(spineSize);
  pendingSpineProgress = std::clamp(pendingSpineProgress, 0.0f, 1.0f);

  {
    RenderLock lock;
    beginExplicitJump();
    // Remember where the jump started so cancelling the indexing build can
    // return there instead of stranding the reader mid-book. No live section
    // (e.g. a sync position applied at open) means no origin to return to.
    percentJumpHasOrigin_ = section != nullptr;
    if (section) {
      percentJumpOriginSpine_ = currentSpineIndex;
      percentJumpOriginPage_ = section->currentPage;
    }
    foregroundBuildCancel_.store(false, std::memory_order_relaxed);
    finishPercentBuildInBackground_ = false;
    pendingAnchor.clear();
    pendingOffsetJump.reset();
    pendingPageJump.reset();
    // Same-spine jump (the TXT / single-spine EPUB case, where a percent
    // jump is deep inside the spine already open): keep the section and
    // its live parser. Resetting it threw away the build watermark and
    // forced the foreground build to re-lay the whole spine prefix from
    // page 0 -- the O(prefix) cost that made large jumps time out.
    // renderBook()'s live-section jump path continues the same parser.
    const bool keepSection = section && targetSpineIndex == currentSpineIndex;
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    pendingPercentJump = true;
    if (!keepSection) section.reset();
  }
  requestUpdate();
  return true;
}

void EpubReaderActivity::jumpToPercent(const int percent) {
  jumpToFraction(static_cast<float>(clampPercent(percent)) / 100.0f);
}

// Move to a position picked elsewhere (a bookmark, a sync): the exact text offset when
// the source has one, else the page hints, else the saved xpath/percentage.
void EpubReaderActivity::applyProgressChange(const ProgressChangeResult& sync) {
  clearPendingWatermarkTurns();  // jumping to a picked position supersedes queued turns
  prebuildAfterJump_ = true;     // land with the next pages prebuilt (see needsPartialRebuild)
  if (sync.hasVisibleTextOffset && sync.spineIndex >= 0 && sync.spineIndex < epub->getSpineItemsCount()) {
    RenderLock lock;
    beginExplicitJump();
    pendingAnchor.clear();
    pendingPercentJump = false;
    pendingPageJump.reset();
    if (section && currentSpineIndex == sync.spineIndex) {
      const auto page = section->getPageForVisibleTextOffset(sync.visibleTextOffset);
      if (page) {
        section->currentPage = *page;
        explicitJumpInFlight_ = false;  // landed immediately
      } else {
        // Past the partial watermark: keep the live parser and let
        // renderBook()'s live-section jump build to the offset. Setting
        // currentPage past pageCount here lost the target -- the render
        // extension built one page and clamped back to the watermark.
        pendingOffsetJump = sync.visibleTextOffset;
        nextPageNumber = std::max(0, sync.page);
      }
    } else {
      currentSpineIndex = sync.spineIndex;
      pendingOffsetJump = sync.visibleTextOffset;
      nextPageNumber = std::max(0, sync.page);
      section.reset();
    }
    requestUpdate();
    return;
  }

  int targetSpineIndex = sync.spineIndex;
  int targetPage = sync.page;
  const int activeTotalPages = section ? section->estimatedTotalPages() : 0;
  const bool cachedPageMatchesActiveSection = section && sync.totalPages > 0 && currentSpineIndex == sync.spineIndex &&
                                              sync.page >= 0 && sync.page < sync.totalPages &&
                                              activeTotalPages == sync.totalPages;

  if (!cachedPageMatchesActiveSection && sync.hasSavedProgress) {
    const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
    CrossPointPosition fallback =
        ProgressMapper::toCrossPoint(epub, {sync.xpath, sync.percentage}, renderer, currentSpineIndex, totalPages);
    targetSpineIndex = fallback.spineIndex;
    targetPage = fallback.pageNumber;
  }

  RenderLock lock;
  beginExplicitJump();
  pendingAnchor.clear();
  pendingPercentJump = false;
  pendingOffsetJump.reset();
  pendingPageJump.reset();

  if (currentSpineIndex != targetSpineIndex) {
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = targetPage;
    section.reset();
  } else if (section && section->currentPage != targetPage) {
    const int clampedTargetPage = std::max(0, targetPage);
    if (clampedTargetPage < static_cast<int>(section->pageCount)) {
      section->currentPage = clampedTargetPage;
      explicitJumpInFlight_ = false;  // landed immediately
    } else {
      // Past the watermark: pending page jump on the live section, built
      // to by renderBook() -- not a currentPage the extension clamp drops.
      pendingPageJump = static_cast<uint16_t>(std::min(clampedTargetPage, 60000));
      nextPageNumber = clampedTargetPage;
    }
  } else if (!section) {
    nextPageNumber = targetPage;
  } else {
    explicitJumpInFlight_ = false;  // already there
  }
  requestUpdate();
}

void EpubReaderActivity::onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action) {
  auto progressChangeResultHandler = [this](const ActivityResult& result) {
    READING_STATS.resumeSession();
    loadCachedBookmarks();
    if (result.isCancelled) {
      openReaderMenu();
    } else {
      applyProgressChange(std::get<ProgressChangeResult>(result.data));
    }
  };

  switch (action) {
    case EpubReaderMenuActivity::MenuAction::SELECT_CHAPTER: {
      const int spineIdx = currentSpineIndex;
      const int tocIdx = currentTocIndex();
      // Release the section while the chapter list is up (mirrors the
      // TEXT_SETTINGS path): its tens-of-KB footprint is the difference
      // between the chapter list holding its CJK glyph arena (RAM-only
      // repaints) and re-reading glyphs from SD on every row step. Cancel
      // restores via the same cached-position rebuild TEXT_SETTINGS uses.
      // SamOS on the PSRAM Metalio panel keeps it instead: a same-spine
      // chapter pick (every TXT jump, single-spine EPUB) then continues
      // the live parser from its watermark instead of re-laying the whole
      // spine prefix from page 0, which is what made jumps of more than
      // ~10 chapters index until they timed out (v2.7).
      {
        RenderLock lock;
        if (section) {
          rememberCurrentContentOffset();
          cachedSpineIndex = currentSpineIndex;
          cachedChapterTotalPageCount = section->pageCount;
          nextPageNumber = section->currentPage;
        }
#if !(defined(SAMOS_PRODUCT) && FREEINK_DEVICE_METALIO_EINK4)
        section.reset();
#endif
      }
      startActivityForResultWith<EpubReaderChapterSelectionActivity>(
          [this](const ActivityResult& result) {
            READING_STATS.resumeSession();
            if (result.isCancelled) {
              openReaderMenu();
              return;
            }
            const auto& chapterResult = std::get<ChapterResult>(result.data);
            RenderLock lock;
            beginExplicitJump();
            pendingPercentJump = false;
            pendingOffsetJump.reset();
            pendingPageJump.reset();
            const bool keepSection = section && chapterResult.spineIndex == currentSpineIndex;
            currentSpineIndex = chapterResult.spineIndex;
            pendingAnchor = chapterResult.anchor;
            if (pendingAnchor.empty()) pendingPageJump = 0;  // spine-start chapter
            nextPageNumber = 0;
            if (!keepSection) section.reset();
            requestUpdate();
          },
          epub, spineIdx, tocIdx);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::FOOTNOTES: {
      openFootnoteSelect(true);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TEXT_SETTINGS: {
      startActivityForResultWith<TextSettingsActivity>(
          [this](const ActivityResult&) {
            READING_STATS.resumeSession();
            applyReaderTextSettings();
            openReaderMenu();
          },
          &sdFontSystem.registry(), TextSettingsActivity::Tab::Family);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::NIGHT_MODE:
      // Handled in-place by EpubReaderMenuActivity so its On/Off value updates
      // without closing the menu.
      break;
    case EpubReaderMenuActivity::MenuAction::FRONTLIGHT:
      // Handled in-place by EpubReaderMenuActivity using the live frontlight HAL.
      break;
    case EpubReaderMenuActivity::MenuAction::AUTO_PAGE_TURN:
    case EpubReaderMenuActivity::MenuAction::ROTATE_SCREEN:
      // Both open option popups inside EpubReaderMenuActivity and only reach
      // the result callback after another action closes the menu.
      break;
    case EpubReaderMenuActivity::MenuAction::GO_TO_PERCENT: {
      const int initialPercent = bookPercentFor(chapterPosition());
      startActivityForResultWith<EpubReaderPercentSelectionActivity>(
          [this](const ActivityResult& result) {
            READING_STATS.resumeSession();
            if (result.isCancelled) {
              openReaderMenu();
            } else {
              jumpToPercent(std::get<PercentResult>(result.data).percent);
            }
          },
          initialPercent);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DICTIONARY: {
      openDictionaryWordSelect();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::DISPLAY_QR: {
      if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
        std::string fullText = section->getTextFromSectionFile();
        if (!fullText.empty()) {
          startActivityForResultWith<QrDisplayActivity>(
              [this](const ActivityResult&) {
                READING_STATS.resumeSession();
                openReaderMenu();
              },
              fullText);
          break;
        }
      }
      requestUpdate();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::GO_HOME: {
      onGoHome();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::DELETE_CACHE: {
      {
        RenderLock lock;
        if (epub && section) {
          uint16_t backupSpine = currentSpineIndex;
          uint16_t backupPage = section->currentPage;
          uint16_t backupPageCount = section->pageCount;
          section.reset();
          epub->clearCache();
          epub->setupCacheDir();
          if (!saveProgress(backupSpine, backupPage, backupPageCount)) {
            LOG_ERR("ERS", "Failed to save progress before cache clear");
          }
        }
      }
      onGoHome();
      return;
    }
    case EpubReaderMenuActivity::MenuAction::SCREENSHOT: {
      {
        RenderLock lock;
        pendingScreenshot = true;
      }
      requestUpdate();
      break;
    }
#ifdef SAMOS_PRODUCT
    case EpubReaderMenuActivity::MenuAction::WEBDAV_SYNC: {
      // Persist the live position first so the upload carries it; the
      // sync screen silent-restarts back into this book afterwards
      // (reclaiming the TLS heap), which is also how a newer remote
      // position gets applied -- progress.bin is re-read on open.
      // Only when it changed since the last save: rewriting the same
      // position refreshes progress.bin's mtime to sync time, and the
      // sync's both-moved timestamp comparison then always judges the
      // reader newer than the phone's real reading.
      if (section && (currentSpineIndex != lastSavedSpineIndex || section->currentPage != lastSavedPage ||
                      section->estimatedTotalPages() != lastSavedPageCount)) {
        if (saveProgress(currentSpineIndex, section->currentPage, section->estimatedTotalPages())) {
          lastSavedSpineIndex = currentSpineIndex;
          lastSavedPage = section->currentPage;
          lastSavedPageCount = section->estimatedTotalPages();
        }
      }
      startActivityForResultWith<SamWebDavSyncActivity>(
          [this](const ActivityResult&) {
            READING_STATS.resumeSession();
            openReaderMenu();
          },
          true);
      break;
    }
    case EpubReaderMenuActivity::MenuAction::MUSIC: {
      // Push the music page over this reader (never replace it): Back on
      // the music page pops straight back to this exact page/section, and
      // playback keeps running either way (邊讀邊聽). Persist the live
      // position first -- changed-only, same guard as WEBDAV_SYNC so an
      // unchanged position does not refresh progress.bin's mtime -- so the
      // music page's ‹讀書 entry, which reopens the most recent book,
      // also lands on the current page instead of a stale saved one.
      if (section && (currentSpineIndex != lastSavedSpineIndex || section->currentPage != lastSavedPage ||
                      section->estimatedTotalPages() != lastSavedPageCount)) {
        if (saveProgress(currentSpineIndex, section->currentPage, section->estimatedTotalPages())) {
          lastSavedSpineIndex = currentSpineIndex;
          lastSavedPage = section->currentPage;
          lastSavedPageCount = section->estimatedTotalPages();
        }
      }
      activityManager.pushMusic();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TOUCH_ZONES: {
      startActivityForResultWith<SamTouchZoneActivity>([this](const ActivityResult&) {
        READING_STATS.resumeSession();
        // SamTouchZoneActivity forces Portrait on enter/render and never
        // restores it, so put the renderer back to the reader orientation
        // before reopening the menu -- landscape/inverted reading would
        // otherwise stay portrait. Direct ReaderUtils call, not the
        // member applyOrientation(): that early-returns when SETTINGS and
        // appliedOrientation already agree, which is exactly this case.
        ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
        openReaderMenu();
      });
      break;
    }
    case EpubReaderMenuActivity::MenuAction::CUSTOMISE_STATUS_BAR: {
      // Snapshot the status bar page's 8 fields: the bar's height feeds
      // the reader content area, so a change must re-paginate (same path
      // as TEXT_SETTINGS), while backing out unchanged must leave the
      // live section -- and the current page -- untouched.
      const uint8_t before[8] = {SETTINGS.statusBarChapterPageCount, SETTINGS.statusBarBookProgressPercentage,
                                 SETTINGS.statusBarProgressBar,      SETTINGS.statusBarProgressBarThickness,
                                 SETTINGS.statusBarTitle,            SETTINGS.statusBarBattery,
                                 SETTINGS.xtcStatusBarMode,          SETTINGS.statusBarClock};
      startActivityForResultWith<StatusBarSettingsActivity>([this, before](const ActivityResult&) {
        READING_STATS.resumeSession();
        const uint8_t after[8] = {SETTINGS.statusBarChapterPageCount, SETTINGS.statusBarBookProgressPercentage,
                                  SETTINGS.statusBarProgressBar,      SETTINGS.statusBarProgressBarThickness,
                                  SETTINGS.statusBarTitle,            SETTINGS.statusBarBattery,
                                  SETTINGS.xtcStatusBarMode,          SETTINGS.statusBarClock};
        if (memcmp(before, after, sizeof(before)) != 0) {
          applyReaderTextSettings();
        }
        openReaderMenu();
      });
      break;
    }
#endif
    case EpubReaderMenuActivity::MenuAction::SYNC: {
#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
      if (wereadBookId_[0]) {
        launchWeReadSync();
        break;
      }
#endif
      launchKOReaderSync();
      break;
    }
    case EpubReaderMenuActivity::MenuAction::BOOKMARKS: {
      startActivityForResultWith<EpubReaderBookmarksActivity>(progressChangeResultHandler, epub, epub->getPath());
      break;
    }
    case EpubReaderMenuActivity::MenuAction::TOGGLE_BOOKMARK: {
      addBookmark();
      showBookmarkMessage = true;
      bookmarkMessageTime = millis();
      break;
    }
  }
}

unsigned long EpubReaderActivity::confirmLongPressThreshold() const {
  switch (SETTINGS.longPressMenuFunction) {
    case CrossPointSettings::LP_MENU_BOOKMARK:
    case CrossPointSettings::LP_MENU_DICTIONARY:
      return ReaderUtils::BOOKMARK_HOLD_MS;
    case CrossPointSettings::LP_MENU_KOSYNC:
#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
      if (wereadBookId_[0]) return ReaderUtils::GO_HOME_MS;
#endif
#ifdef SAMOS_PRODUCT
      return 0;
#else
      return KOREADER_STORE.hasCredentials() ? ReaderUtils::GO_HOME_MS : 0;
#endif
    case CrossPointSettings::LP_MENU_READER_MENU:
    case CrossPointSettings::LP_MENU_DISABLED:
    default:
      return 0;
  }
}

#ifdef SAMOS_PRODUCT
bool EpubReaderActivity::launchKOReaderSync() { return false; }
#else
bool EpubReaderActivity::launchKOReaderSync() {
  if (!KOREADER_STORE.hasCredentials()) return false;

  RenderLock renderLock;

  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;

  CrossPointPosition localPos = getCurrentPosition();
  SavedProgressPosition localKoPos;
  std::string localChapterName = currentChapterTitle();
  const std::string savedEpubPath = epub->getPath();

  if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
    LOG_ERR("KOSync", "Aborting sync because current progress could not be saved");
    pendingSyncSaveError = true;
    requestUpdate();
    return true;
  }

  LOG_DBG("KOSync", "Releasing epub for sync (heap before: %u)", (unsigned)ESP.getFreeHeap());
  {
    if (section) {
      nextPageNumber = section->currentPage;
    }
    discardOverlayPage();
    ImageBlock::releaseRenderCache();
    ImageBlock::setExtractor(nullptr, nullptr);
    section.reset();
    if (auto* fcm = renderer.getFontCacheManager()) {
      fcm->releaseSdFontCaches();
    }
    // No rendering may run while the chapter mapper borrows the framebuffer.
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      localKoPos = ProgressMapper::toSavedProgress(epub, localPos);
    }
    // The destructor can no longer save the back-stack once epub is gone.
    if (footnoteDepth > 0) saveLinkStack();
    epub.reset();
  }
  LOG_DBG("KOSync", "Epub released (heap after: %u)", (unsigned)ESP.getFreeHeap());

  return activityManager.replaceActivityWith<KOReaderSyncActivity>(savedEpubPath, localPos, std::move(localKoPos),
                                                                   std::move(localChapterName));
}
#endif

#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
bool EpubReaderActivity::launchWeReadSync() {
  if (!wereadBookId_[0]) return false;

  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
  const float chapterFraction =
      totalPages > 1 ? static_cast<float>(currentPage) / static_cast<float>(totalPages - 1) : 0.0f;
  const float localFraction = epub->calculateProgress(currentSpineIndex, chapterFraction);
  const CrossPointPosition localPosition = getCurrentPosition();
  std::string savedEpubPath = epub->getPath();

  if (!saveProgress(currentSpineIndex, currentPage, totalPages)) {
    LOG_ERR("WRSync", "Aborting sync because current progress could not be saved");
    pendingSyncSaveError = true;
    requestUpdate();
    return true;
  }

  const auto context = WeReadProgressSyncActivity::makeContext(*epub, wereadBookId_, localFraction, localPosition);
  auto sync = makeUniqueNoThrow<WeReadProgressSyncActivity>(renderer, mappedInput, std::move(savedEpubPath),
                                                            wereadBookId_, context);
  if (!sync) {
    LOG_ERR("WRSync", "OOM: WeReadProgressSyncActivity (%u bytes)",
            static_cast<unsigned>(sizeof(WeReadProgressSyncActivity)));
    pendingSyncLaunchError = true;
    requestUpdate();
    return true;
  }

  {
    RenderLock lock;
    if (section) nextPageNumber = section->currentPage;
    ImageBlock::setExtractor(nullptr, nullptr);
    section.reset();
    epub.reset();
  }
  activityManager.replaceActivity(std::move(sync));
  return true;
}
#endif

void EpubReaderActivity::applyInitialOrientation() {
  ReaderActivity::applyInitialOrientation();
  appliedOrientation = SETTINGS.orientation;
#ifdef SAMOS_PRODUCT
  appliedVertical_ = readerVertical();
#endif
}

void EpubReaderActivity::applyOrientation(const uint8_t orientation) {
  // Also runs when SETTINGS already holds the new value but this layout was
  // built for the old one — that is what an external change looks like here.
  if (SETTINGS.orientation == orientation && appliedOrientation == orientation) {
    return;
  }
  clearPendingWatermarkTurns();  // re-pagination invalidates the queued page

  RenderLock lock(*this);
  if (section) {
    rememberCurrentContentOffset();
    cachedSpineIndex = currentSpineIndex;
    cachedChapterTotalPageCount = section->estimatedTotalPages();
    nextPageNumber = section->currentPage;
    // v2.8: upgrade restore to explicit jump so build failure/cancel
    // keeps the target deferred instead of landing on page 0 and
    // overwriting progress (font-size change jumped to book start).
    if (cachedVisibleTextOffset) {
      pendingOffsetJump = cachedVisibleTextOffset;
      explicitJumpInFlight_ = true;
    }
  }

  if (SETTINGS.orientation != orientation) {
    SETTINGS.orientation = orientation;
    SETTINGS.saveToFile();
  }
  ReaderUtils::applyOrientation(renderer, SETTINGS.orientation);
  appliedOrientation = orientation;
#if SAM_READER_PAGE_CACHE
  for (int slot = 0; slot < kPageCacheSlots; ++slot) {
    prefetchedPage_[slot].reset();
    prefetchedValid_[slot] = false;
  }
#endif
  section.reset();
}

void EpubReaderActivity::toggleAutoPageTurn(const uint8_t requestedPageTurnRate) {
  if (requestedPageTurnRate == 0 || requestedPageTurnRate > MAX_PAGE_TURN_RATE) {
    automaticPageTurnActive = false;
    return;
  }

  pageTurnRate = requestedPageTurnRate;
  lastPageTurnTime = millis();
  pageTurnDuration = (1UL * 60 * 1000) / pageTurnRate;
  automaticPageTurnActive = true;
  clearPendingWatermarkTurns();  // auto-turn timer owns forward turns now

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
    RenderLock lock;
    if (section) {
      rememberCurrentContentOffset();
      cachedSpineIndex = currentSpineIndex;
      cachedChapterTotalPageCount = section->pageCount;
      nextPageNumber = section->currentPage;
    }
    section.reset();
  }
}

bool EpubReaderActivity::consumePendingWatermarkTurn() {
  if (pendingWatermarkTurns_ <= 0) return false;
  if (automaticPageTurnActive || !section || pendingWatermarkSpine_ != currentSpineIndex ||
      pendingWatermarkPage_ != section->currentPage ||
      millis() - pendingWatermarkAtMs_ > PENDING_WATERMARK_TURN_EXPIRY_MS) {
    // The reader navigated away, turned auto-turn on, or simply waited
    // too long: the held intent no longer names this page. Drop it rather
    // than flipping a page nobody asked for anymore.
    LOG_DBG("ERS", "Dropping stale watermark turn intent (%d) at spine %d page %d", pendingWatermarkTurns_,
            currentSpineIndex, section ? section->currentPage : -1);
    clearPendingWatermarkTurns();
    return false;
  }
  const bool nextReadable = section->currentPage + 1 < static_cast<int>(section->pageCount);
  // Build finished at the chapter end: the queued turn crosses into the
  // next spine exactly as a manual press would.
  const bool chapterEnd = !section->isBuilding() && !section->isPartial();
  // Build caught up to the watermark: pageTurn()'s caught-up branch moves
  // onto the watermark page and the render builds that one page, the same
  // short cancellable extension a manual press triggers.
  const bool caughtUp = section->pageCount > 0 && section->isBuilding() &&
                        static_cast<int>(section->builtPageCount()) >= static_cast<int>(section->pageCount);
  if (!nextReadable && !chapterEnd && !caughtUp) {
    // Still building. v2.4 waited on the background build alone; if it is
    // starved (held-input yield, heap gate, lock contention) the reader
    // sits at the watermark until the 60 s expiry -- worse than v2.3,
    // where the press itself foreground-built the extension. Escalate
    // after a bounded wait: step onto the watermark page and let
    // renderBook()'s extension build run continuously (cancellable,
    // stall-timed-out, continues the same parser the background was
    // feeding, so no catch-up work is lost). Suppress any held touch
    // contact first so the waiting finger does not instantly cancel it
    // via loop()'s foreground-build gate; its lift then cannot turn.
    const unsigned long waitedMs = millis() - pendingWatermarkSinceMs_;
    const unsigned long escalateMs =
        buildHeapPaused ? PENDING_WATERMARK_FOREGROUND_HEAP_PAUSED_MS : PENDING_WATERMARK_FOREGROUND_MS;
    if (pendingWatermarkSinceMs_ != 0 && waitedMs >= escalateMs && section->pageCount > 0 &&
        (section->isPartial() || section->isBuilding())) {
      LOG_DBG("ERS", "Watermark turn escalating to foreground build after %lums (page %d/%d built %d heapPaused %d)",
              waitedMs, section->currentPage, section->pageCount, section->builtPageCount(), buildHeapPaused);
      gpio.suppressTouchContact();
      pendingWatermarkTurns_--;
      section->currentPage = static_cast<int>(section->pageCount);
      lastPageTurnTime = millis();
      if (pendingWatermarkTurns_ <= 0) {
        clearPendingWatermarkTurns();
      } else {
        pendingWatermarkSpine_ = currentSpineIndex;
        pendingWatermarkPage_ = section->currentPage;
        pendingWatermarkAtMs_ = millis();
        pendingWatermarkSinceMs_ = millis();
      }
      return true;  // caller re-renders; renderBook builds the extension
    }
    return false;  // still building; keep waiting (bounded by escalation)
  }

  pendingWatermarkTurns_--;
  const bool succeeded = pageTurn(true);
  if (!succeeded) {
    // pageTurn() re-queued the turn at the watermark (net count
    // unchanged) unless auto-turn suppressed queueing; either way no page
    // moved, so there is nothing to render yet.
    return false;
  }
  if (pendingWatermarkTurns_ <= 0) clearPendingWatermarkTurns();
  // Otherwise pageTurn() already re-recorded the spine/page the remaining
  // queued turns belong to (including across a spine boundary, where the
  // next consume waits for the new section to land on that page).
  return true;
}

bool EpubReaderActivity::pageTurn(bool isForwardTurn) {
  if (!section) return false;
  READING_STATS.noteActivity();
  // Turning from the fallback page is the reader taking control; a later
  // background restore must not yank them to the saved position. An
  // explicit jump target is the opposite (v2.7): the reader pressed next
  // because the fallback is not where they asked to go, so a forward turn
  // keeps the target and accelerates the build toward it (watermark queue
  // escalation below / background extension); discarding it here is what
  // landed the reader back at the pre-jump position after re-indexing.
  // A reverse turn supersedes either kind of deferred target.
  const bool keepExplicitJump = isForwardTurn && deferredExplicitJump_;
  if (unresolvedRestore_ && !keepExplicitJump) clearDeferredReposition();
  if (keepExplicitJump) {
    // Manual intent re-arms build-failure auto-retry toward the target.
    buildAutoRetryBlocked_ = false;
    buildFailureRetries_ = 0;
  }
  // A reverse turn is the reader changing their mind: any forward intent
  // still queued at the watermark must not fire after it.
  if (!isForwardTurn) clearPendingWatermarkTurns();
  // Keep a queued intent anchored to wherever a successful forward turn
  // lands (manual or queued), so remaining queued turns stay valid --
  // including the press that first becomes possible once the page exists,
  // which is a new intent on top of the queued ones, not a replacement.
  const auto noteForwardTurnLanded = [this]() {
    if (pendingWatermarkTurns_ > 0) {
      pendingWatermarkSpine_ = currentSpineIndex;
      pendingWatermarkPage_ = section ? section->currentPage : nextPageNumber;
      pendingWatermarkAtMs_ = millis();
      pendingWatermarkSinceMs_ = millis();  // wait for the next page starts now
    }
  };
  if (!keepExplicitJump) {
    RenderLock lock;
    clearDeferredReposition();
  }
  if (isForwardTurn) {
    if (section->currentPage < section->pageCount - 1) {
      section->currentPage++;
      lastPageTurnTime = millis();
      noteForwardTurnLanded();
      return true;
    }
    if (section->pageCount > 0 && section->isBuilding() &&
        section->builtPageCount() >= section->pageCount) {
      // At the watermark with the build caught up: the next page is exactly
      // one more chunk, so the extension build is short and cancellable.
      section->currentPage = section->pageCount;
      lastPageTurnTime = millis();
      noteForwardTurnLanded();
      return true;
    }
    if (section->isBuilding() || section->isPartial()) {
      // At the watermark of a partial whose rebuild has not caught up (or
      // has not started): turning here used to foreground-build the whole
      // catch-up -- re-laying every watermark page from the top under the
      // indexing popup, from a single touch. Stay on the last readable
      // page instead; updateChapterBuild() extends in the background and
      // the turn works once pageCount grows.
      // Remember the intent instead of discarding it: consumePending-
      // WatermarkTurn() fires it once the background build makes the next
      // page readable, so the reader does not have to press again (or
      // wonder whether the press registered). Bounded, and refreshed by
      // each held press. Auto-turn does not queue: its timer retries on
      // its own, and queued turns would double-flip against it.
      if (!automaticPageTurnActive) {
        if (pendingWatermarkTurns_ == 0) pendingWatermarkSinceMs_ = millis();
        if (pendingWatermarkTurns_ < MAX_PENDING_WATERMARK_TURNS) pendingWatermarkTurns_++;
        pendingWatermarkSpine_ = currentSpineIndex;
        pendingWatermarkPage_ = section->currentPage;
        pendingWatermarkAtMs_ = millis();
      }
      LOG_DBG("ERS", "Page turn held at watermark %d/%d (built %d, partial %d, queued %d)", section->currentPage,
              section->pageCount, section->builtPageCount(), section->isPartial(), pendingWatermarkTurns_);
      lastPageTurnTime = millis();
      return false;
    }
    if (currentSpineIndex + 1 < epub->getSpineItemsCount()) {
      RenderLock lock;
      nextPageNumber = 0;
      currentSpineIndex++;
      section.reset();
      lastPageTurnTime = millis();
      noteForwardTurnLanded();
      return true;
    } else {
      currentSpineIndex = epub->getSpineItemsCount();
      lastPageTurnTime = millis();
      clearPendingWatermarkTurns();  // end of book: nothing left to queue for
      return true;
    }
  } else {
    if (section->currentPage > 0) {
      section->currentPage--;
      lastPageTurnTime = millis();
      return true;
    } else if (currentSpineIndex > 0) {
      RenderLock lock;
      nextPageNumber = 0;
      pendingPageJump = std::numeric_limits<uint16_t>::max();
      currentSpineIndex--;
      section.reset();
      lastPageTurnTime = millis();
      return true;
    }
  }
  return false;
}

bool EpubReaderActivity::skipPages(int amount) {
  if (!section) return false;
  READING_STATS.noteActivity();
  clearPendingWatermarkTurns();  // chapter skip supersedes any queued turn
  // Chapter skip is a new explicit jump: it supersedes any deferred target
  // (v2.6 left it armed, so the background build could yank the reader to
  // the old jump target after the skip landed).
  {
    RenderLock lock;
    beginExplicitJump();
    pendingAnchor.clear();
    pendingPercentJump = false;
    pendingOffsetJump.reset();
    pendingPageJump.reset();
  }
  if (amount > 0) {
    RenderLock lock;
    nextPageNumber = 0;
    currentSpineIndex++;
    section.reset();
    return true;
  } else {
    if (section->currentPage > 0) {
      section->currentPage = 0;
      explicitJumpInFlight_ = false;  // landed immediately
      return true;
    } else if (currentSpineIndex > 0) {
      RenderLock lock;
      nextPageNumber = 0;
      currentSpineIndex--;
      section.reset();
      return true;
    }
  }
  explicitJumpInFlight_ = false;
  return false;
}

// Failed protected open: show the standard option dialog (wrapped message)
// instead of silently falling back to the previous screen. Exact error
// strings are set by openProtectedBook (ContentProtection.cpp).
bool EpubReaderActivity::handleLoadFailure() {
  if (loadProtectionError.empty()) return false;
  const std::string& perr = loadProtectionError;
  StrId msg = StrId::STR_DRM_PROTECTED_FILE;
  bool offerSync = false;
  if (perr == "txt progress migration failed") {
    msg = StrId::STR_TXT_PROGRESS_MIGRATION_FAILED;
  } else if (perr == "access expired") {
    msg = StrId::STR_LOAN_EXPIRED;
  } else if (perr == "loan date unverified") {
    msg = StrId::STR_LOAN_TIME_UNVERIFIED;
    offerSync = true;
  }
  const char* options[2] = {I18N.get(offerSync ? StrId::STR_CLOCK_SYNC_NOW : StrId::STR_OK_BUTTON),
                            I18N.get(StrId::STR_OK_BUTTON)};
  loadFailurePopup.showMessage("", I18N.get(msg), options, offerSync ? 2 : 1, 0, [this, offerSync](const int index) {
    if (offerSync && index == 0) {
      beginLoanTimeSync();
      return;
    }
    finish();
  });
  requestUpdate();
  return true;  // stay alive; the popup's Back dismiss lands in loop()'s !epub finish
}

void EpubReaderActivity::beginLoanTimeSync() {
  auto wifi = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput);
  if (!wifi) {
    LOG_ERR("ERS", "OOM: Wi-Fi selection for loan time sync");
    finish();
    return;
  }
  startActivityForResult(std::move(wifi), [this](const ActivityResult& result) {
    if (result.isCancelled || WiFi.status() != WL_CONNECTED) {
      finish();
      return;
    }
    GUI.drawPopup(renderer, tr(STR_SYNCING_TIME));
    const bool synced = trustedtime::syncNow(5000);
    WiFi.disconnect(false);
    delay(30);
    if (!synced) {
      // Reopening would hit the same unverified-time refusal: offer a retry.
      const char* options[2] = {I18N.get(StrId::STR_RETRY), I18N.get(StrId::STR_OK_BUTTON)};
      loadFailurePopup.showMessage("", I18N.get(StrId::STR_CLOCK_SYNC_FAIL), options, 2, 0, [this](const int index) {
        if (index == 0) {
          beginLoanTimeSync();
          return;
        }
        finish();
      });
      requestUpdate();
      return;
    }
    APP_STATE.openEpubPath = bookPath;
    APP_STATE.saveToFile();
    // Reboot straight back into this book with a clean heap (no-op on touch
    // boards, which fall through to the in-place relaunch below).
    silentRestartToReader();
    activityManager.goToReader(bookPath);
  });
}

bool EpubReaderActivity::isAtEndOfBook() const { return epub && currentSpineIndex >= epub->getSpineItemsCount(); }

void EpubReaderActivity::onReturnFromEndOfBook() {
  if (epub && epub->getSpineItemsCount() > 0) {
    RenderLock lock;
    beginExplicitJump();
    pendingAnchor.clear();
    pendingPercentJump = false;
    pendingOffsetJump.reset();
    currentSpineIndex = epub->getSpineItemsCount() - 1;
    nextPageNumber = 0;
    pendingPageJump = std::numeric_limits<uint16_t>::max();
  }
}

bool EpubReaderActivity::backgroundBuildWanted() const {
  if (!section || !section->isBuilding()) return false;
#if CONFIG_IDF_TARGET_ESP32C3 && FREEINK_CAP_BLE_HID_HOST
  // Mirror updateChapterBuild()'s sole uncapped case (deferred reposition
  // on the Bluetooth-suspend path), or the loop would delay between the
  // slices that finish it.
  if (SETTINGS.bluetoothEnabled && (cachedVisibleTextOffset.has_value() || cachedChapterTotalPageCount != 0)) {
    return true;
  }
#endif
  // Same window cap as updateChapterBuild(): a partial/percent build
  // paused at the window edge must not keep the loop spinning.
  const int builtOrReadable =
      std::max(static_cast<int>(section->pageCount), static_cast<int>(section->builtPageCount()));
  if (builtOrReadable < section->currentPage + BUILD_LOOKAHEAD_PAGES) return true;
  if (unresolvedRestore_ && restoreTargetPage_ >= 0 &&
      builtOrReadable <= restoreTargetPage_ + PARTIAL_REBUILD_START_MARGIN) {
    return true;
  }
#if defined(SAMOS_PRODUCT) && FREEINK_DEVICE_METALIO_EINK4
  // v3.5: an idle-prebuild slice past the window keeps the loop at full
  // speed (see IDLE_PREBUILD_AFTER_MS in the header). Eligibility mirrors
  // updateChapterBuild(): no overlay, no unresolved restore, no held
  // input, and the idle threshold already passed -- so this never spins
  // the loop while the reader is actively turning pages.
  if (overlay == Overlay::None && !unresolvedRestore_ && lastRenderCompleteMs != 0 &&
      idlePrebuildBlockedSpine_ != currentSpineIndex && !buildAutoRetryBlocked_ &&
      failedBuildSpine_ != currentSpineIndex && !readerInputPending() &&
      builtOrReadable < section->currentPage + IDLE_PREBUILD_MAX_AHEAD_PAGES) {
    const unsigned long idleSince = std::max(lastRenderCompleteMs, lastReaderInputMs_);
    if (millis() - idleSince >= IDLE_PREBUILD_AFTER_MS) return true;
  }
#endif
  return false;
}

void EpubReaderActivity::render(RenderLock&& lock) {
#ifdef SAMOS_PRODUCT
  // First reader frame after boot with conversion on: pull the OpenCC
  // tables from SD once (built-in tables cover a missing pack).
  if (SETTINGS.samZhConvertMode != 0) sam::loadZhConvertTables();
#endif
  if (loadFailurePopup.isActive()) {
    renderer.clearScreen();
    loadFailurePopup.processRender(renderer, mappedInput);
    return;
  }
  if (fontPromptState == FontPromptState::TooLarge) {
    fontpreload::drawTooLargeNotice(renderer);
    renderer.displayBuffer();
    return;
  }
  ReaderActivity::render(std::move(lock));
  // Rebuild the page underneath, including after a global control-center visit.
  if (fontPromptState != FontPromptState::Idle) {
    overlayPopup.processRender(renderer, mappedInput);
  }
}

bool EpubReaderActivity::skipLoopDelay() {
  // The main loop holds the render lock while querying this hint.
  if (!buildHeapPaused && backgroundBuildWanted()) return true;
  // A tap/swipe page turn is classified on release. With the loop's 10 ms
  // end-of-iteration delay, that release waited avg 5 / worst 10 ms before
  // it was even sampled; spinning (yield) while a finger is down -- bounded
  // by the contact itself -- samples it on the next iteration (~1 ms).
  // Classification thresholds are untouched: tap slop, swipe distance and
  // the 500 ms long-press / 700 ms chapter-skip holds all still decide.
  // A queued manual turn likewise fires the moment its guard opens instead
  // of up to one loop delay later.
  if (pendingManualTurn != 0) return true;
  // A queued watermark turn fires from loop() once its page exists and the
  // turn guard opens; spinning keeps that from waiting out a loop delay.
  if (pendingWatermarkTurns_ > 0) return true;
  int touchX = 0;
  int touchY = 0;
  if (mappedInput.isScreenTouchHeld(touchX, touchY)) return true;
  // Same release quantization for the page-turn keys, including the
  // Metalio capacitive Previous/Next regions (BTN_LEFT/RIGHT).
  return mappedInput.isHeld(MappedInputManager::Button::Left) ||
         mappedInput.isHeld(MappedInputManager::Button::Right);
}

void EpubReaderActivity::renderBook() {
  currentPageLinks.clear();
  if (!epub) return;
  // Runs under the render task's RenderLock; catches every requestUpdate()
  // exit from the overlay while its deferred chrome refresh is still pending.
  settleOverlayRefresh();

  // Apply the reader's image-resampling choice before anything is drawn. The
  // setting can change from the reader menu, which does NOT reload the book, so
  // syncing only in loadBook() left the previous filter in force for the rest of
  // the session — the menu looked like it did nothing. The setter is a no-op
  // when the filter has not changed, so this costs a compare per render.
  ImageBlock::setBilinearScaling(SETTINGS.imageScaling == CrossPointSettings::IMAGE_SCALING_BILINEAR);

  const auto showPendingSyncSaveError = [this]() {
    if (pendingSyncSaveError) {
      pendingSyncSaveError = false;
      GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
    } else if (pendingSyncLaunchError) {
      pendingSyncLaunchError = false;
      GUI.drawPopup(renderer, tr(STR_SYNC_FAILED_MSG));
    }
  };

  const auto showBuildError = [this]() {
    renderer.clearScreen();
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
#ifdef SAMOS_LEGACY_PRODUCT
    // Say why, with a code readers can quote; the details are in /samos-log.txt.
    switch (failedBuildError_) {
      case Section::BuildError::OutOfMemory:
        GUI.drawPopup(renderer, tr(STR_SAM_INDEX_FAILED_MEMORY));
        return;
      case Section::BuildError::InvalidData:
        GUI.drawPopup(renderer, tr(STR_SAM_INDEX_FAILED_DATA));
        return;
      case Section::BuildError::Io:
        GUI.drawPopup(renderer, tr(STR_SAM_INDEX_FAILED_IO));
        return;
      default:
        break;
    }
#endif
    GUI.drawPopup(renderer, tr(STR_INDEX_FAILED));
  };

  if (failedBuildSpine_ == currentSpineIndex) {
    showBuildError();
    return;
  }
  failedBuildSpine_ = -1;
  failedBuildError_ = Section::BuildError::None;

  if (currentSpineIndex < 0) currentSpineIndex = 0;
  if (currentSpineIndex > epub->getSpineItemsCount()) currentSpineIndex = epub->getSpineItemsCount();

  if (currentSpineIndex == epub->getSpineItemsCount()) {
    return;
  }

  int orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft;
  renderer.getOrientedViewableTRBL(&orientedMarginTop, &orientedMarginRight, &orientedMarginBottom,
                                   &orientedMarginLeft);
  orientedMarginTop += SETTINGS.screenMargin;
  orientedMarginLeft += SETTINGS.screenMargin;
  orientedMarginRight += SETTINGS.screenMargin;

  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();

  int bottomReserve = statusBarHeight;
  if (automaticPageTurnActive &&
      (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight())) {
    bottomReserve += UITheme::getInstance().getMetrics().statusBarVerticalMargin;
  }
  // renderStatusBar() lifts the bar by readerStatusBarLiftPx(); reserve
  // the same lift here so the raised bar stays clear of the last text
  // line instead of covering it.
  if (statusBarHeight > 0 || automaticPageTurnActive) {
    bottomReserve += readerStatusBarLiftPx(renderer);
  }
  if (UiHighDpiProfile::enabled && (SETTINGS.statusBarSpec().textLaneVisible() || automaticPageTurnActive)) {
    // Reuse the footer's unused top space while keeping a gap above its text.
    bottomReserve -=
        std::max(0, UITheme::getStatusBarTextTopPadding(renderer) - UiHighDpiProfile::readerContentStatusGap);
  }
#ifdef SAMOS_PRODUCT
  // v3.1: when status text is drawn (text lane, or the auto-turn title
  // raised into its own lane above a progress-bar-only/hidden bar),
  // reclaim the lane's empty top rows (kReaderBottomReclaimPx above):
  // the reservation top is the status ink top, not the nominal lane
  // top. A progress-bar-only bar keeps its full reservation -- the bar
  // itself is ink at the reservation top. And whenever any status
  // element occupies the bottom, screenMargin no longer floors the
  // reservation: it pads top/left/right only, so a large reading
  // margin (30/35/40) cannot push the body up away from a status bar
  // that already sits flush at the bottom. With no status element at
  // all the margin still applies symmetrically at the bottom.
  if (!UiHighDpiProfile::enabled &&
      (SETTINGS.statusBarSpec().textLaneVisible() || automaticPageTurnActive)) {
    bottomReserve -= kReaderBottomReclaimPx;
  }
  orientedMarginBottom += bottomReserve > 0 ? bottomReserve : static_cast<int>(SETTINGS.screenMargin);
#else
  orientedMarginBottom += std::max(static_cast<int>(SETTINGS.screenMargin), bottomReserve);
#endif
#ifdef SAMOS_PRODUCT
  // Descender guard, exact instead of v2.8's flat 8 px (which still left
  // the last line half-clipped/pressed at tight spacing and wasted blank
  // at wide spacing): pagination fits a line by its compressed line
  // height, but glyphs draw ascender+|descender| tall from the line top
  // (drawText baseline = y + ascender), so the ink bottom of a line that
  // exactly fills the viewport overshoots the viewport bottom by
  //   overflow = max(0, inkExtent - compressedLineHeight).
  // Reserving overflow + 1 on top of the v3.1 reclaimed reservation
  // puts the ink bottom (exclusive) flush with the status ink top row
  // (text origin + kReaderStatusInkTopOffsetPx): the last body line is
  // neither clipped nor pressed into the status text, and no blank
  // lane rows remain between them. The overflow term itself is
  // unchanged from v3.0: e.g. built-in 12 pt (extent 37) at 60% (line
  // height 32) reserves 6, at 40% (31) 7, at 20% (29) 9, while a wide
  // step whose line height already covers the extent reserves just
  // the 1 px. With the status bar hidden the same guard keeps the ink
  // bottom screenMargin + 1 px above the inset edge; with a
  // progress-bar-only bar it keeps the ink above the bar.
  // The reservation feeds viewportHeight, which is part of the
  // section-cache key (with lineCompression), so v3.0 pagination
  // invalidates itself on first open and the saved visible-text
  // offset restores the reading position (progress is not stored as a
  // page number). The reclaim grows the viewport by 8 px in every
  // status-text configuration (more when screenMargin used to floor
  // it), so no stale pagination survives under the flush bar; the
  // hidden-bar configuration is unchanged and keeps its cache.
  {
    const int readerFontId = SETTINGS.getReaderFontId();
    const int descender = renderer.getFontDescenderSize(readerFontId);
    const int inkExtent = renderer.getFontAscenderSize(readerFontId) + (descender < 0 ? -descender : descender);
    const int compressedLineHeight = renderer.getLineHeight(readerFontId, SETTINGS.getReaderLineCompression());
    orientedMarginBottom += std::max(0, inkExtent - compressedLineHeight) + 1;
  }
#endif
#if FREEINK_DEVICE_EEGO_A4
  // The A4's status bar is lifted 4 px so the bezel does not cover it (see
  // BaseTheme::drawStatusBar); reserve the same space for the content.
  orientedMarginBottom += 4;
#endif

  const uint16_t viewportWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const uint16_t viewportHeight = renderer.getScreenHeight() - orientedMarginTop - orientedMarginBottom;
  buildViewportWidth = viewportWidth;
  buildViewportHeight = viewportHeight;

  const ReaderRenderSpec renderSpec = effectiveRenderSpec(viewportWidth, viewportHeight);

  // v2.7 live-section jump: a same-spine jump keeps the section and its
  // parser (see jumpToFraction / chapter selection), so the build below
  // continues from the current watermark instead of re-laying the spine
  // prefix from page 0. The jump resolution in this block (percent /
  // anchor / offset / page target, deferred retention on stall) is shared
  // verbatim; only section creation + cache load are fresh-section-only.
  // Spec changes (font/orientation/vertical) still reset the section, so a
  // live parser always matches renderSpec.
  const bool liveSectionJump = section && (pendingPercentJump || !pendingAnchor.empty() ||
                                           pendingOffsetJump.has_value() || pendingPageJump.has_value());
  const int liveJumpOriginPage = liveSectionJump ? section->currentPage : -1;
  if (!section || liveSectionJump) {
    bool cacheComplete = false;
    if (!section) {
      const auto filepath = epub->getSpineItem(currentSpineIndex).href;
      LOG_DBG("ERS", "Loading file: %s, index: %d", filepath.c_str(), currentSpineIndex);
      section = makeUniqueNoThrow<Section>(epub, currentSpineIndex, renderer);
      if (!section) {
        LOG_ERR("ERS", "OOM: Section (%u bytes)", static_cast<unsigned>(sizeof(Section)));
        if (handleBuildFailure("section allocation", Section::BuildError::OutOfMemory)) return;
        showBuildError();
        return;
      }

#if SAM_READER_PAGE_CACHE
      ++sectionGeneration_;
#endif
      const bool cacheLoaded = section->loadSectionFile(renderSpec);
      if (cacheLoaded) {
        cachedChapterTotalPageCount = 0;
      }
      cacheComplete = cacheLoaded && !section->isPartial();
    } else {
      cacheComplete = !section->isPartial() && !section->isBuilding() && section->pageCount > 0;
      LOG_DBG("ERS", "Live-section jump: spine %d page %d/%d built %d partial %d building %d", currentSpineIndex,
              section->currentPage, section->pageCount, section->builtPageCount(), section->isPartial(),
              section->isBuilding());
    }
    if (Txt::isTxtOrMd(epub->getPath()) && !pendingAnchor.empty()) {
      uint32_t visibleOffset = 0;
      if (!Txt::resolveChapterPosition(epub->getPath(), epub->getCachePath(), pendingAnchor, visibleOffset)) {
        LOG_ERR("ERS", "Failed to resolve TXT chapter %s", pendingAnchor.c_str());
        showBuildError();
        return;
      }
      pendingOffsetJump = visibleOffset;
      pendingAnchor.clear();
    }
    // Page a percent jump resolved to while building only as far as its
    // target (or as far as a timeout got); empty = derive it below from the
    // exact/estimated total once the section is loaded.
    std::optional<int> percentJumpResolvedPage;
    // Foreground chapter build cancelled/timed out before its target: land
    // on the furthest page built (below) instead of re-triggering the same
    // build on the next render. The build stays alive and the background
    // lookahead keeps extending it from there.
    bool foregroundStoppedEarly = false;
    bool foregroundCancelled = false;  // user cancel: never retain the jump
    int restoreTargetCandidate = -1;  // saved page a stopped-early build failed to reach
    const bool explicitOffsetJump = pendingOffsetJump.has_value();
    const std::optional<uint32_t> offsetJump =
        explicitOffsetJump ? pendingOffsetJump
        : (pendingPageJump.has_value() || !pendingAnchor.empty() || currentSpineIndex != cachedSpineIndex)
            ? std::nullopt
            : cachedVisibleTextOffset;
    if (!cacheComplete) {
      if (section->isPartial()) {
        LOG_DBG("ERS", "Partial cache found (%d pages), resuming build...", section->pageCount);
      } else {
        LOG_DBG("ERS", "Cache not found, building...");
      }

      if (pendingPercentJump) {
        // A percent jump needs the page at pendingSpineProgress of this
        // spine, not the whole spine laid out. The old path ran
        // createSectionFile() -- a synchronous full build under a static
        // "indexing" popup with no progress, no cancel and no timeout --
        // which for a TXT book (one spine for the whole book) or a giant
        // EPUB chapter, especially right after a cache invalidation
        // (book.bin v12 source change, TXT cache-version bump) deleted the
        // section cache, looked exactly like a hang. Build in chunks only
        // until the parser's byte watermark passes the target fraction
        // (the same byte-ratio the page estimate uses), show progress, and
        // let Back/touch cancel back to the jump origin. The build stays
        // alive afterwards; updateChapterBuild() extends it as the reader
        // advances, and leaving the chapter suspends it as a partial.
        const int estimatedTotal = section->estimatedTotalPages();
        const int estimatedTarget =
            static_cast<int>(pendingSpineProgress * static_cast<float>(estimatedTotal));
        if (section->pageCount > 0 && estimatedTarget < static_cast<int>(section->pageCount) &&
            (section->isPartial() || section->isBuilding())) {
          // The partial / live build watermark already covers the target
          // page: land on it now, no indexing at all.
          percentJumpResolvedPage = std::max(0, estimatedTarget);
          LOG_DBG("ERS", "Percent jump covered by partial (%d of %d pages, est total %d)", estimatedTarget,
                  section->pageCount, estimatedTotal);
        } else {
          prepareChapterBuild();
          if (!renderer.getTtfFonts().empty()) {
            if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseSdFontCaches();
          }
          char popupText[48];
          snprintf(popupText, sizeof(popupText), "%s %d%%", tr(STR_INDEXING), 0);
          Rect popupRect = GUI.drawPopup(renderer, popupText);
          GUI.fillPopupProgress(renderer, popupRect, 0);
          pagesUntilFullRefresh = 1;
          const auto popupFn = [this]() {
            if (renderer.hasFrameBuffer()) GUI.drawPopup(renderer, tr(STR_INDEXING));
          };
          // Arm cancellation before startBuild so input during zip
          // inflation is already swallowed/cancelling (checked in the
          // chunk loop below).
          armForegroundBuild();
          bool started = true;
          if (!section->isBuilding()) {
            // Loan only around startBuild (zip inflation), mirroring the
            // foreground build below: the chunk loop keeps the framebuffer
            // so progress can be drawn between chunks. A live-section jump
            // already has a parser running: continue it, never restart.
            GfxRenderer::FrameBufferLoan loan(renderer);
            started = section->startBuild(renderSpec, popupFn);
          }
          if (!started) {
            disarmForegroundBuild();
            if (handleBuildFailure("percent build start", section->buildError())) return;
            showBuildError();
            return;
          }
          const unsigned long buildStartMs = foregroundBuildStartMs_.load(std::memory_order_relaxed);
          unsigned long lastProgressMs = millis();
          unsigned long lastPopupMs = buildStartMs;
          uint32_t lastBytes = 0;
          uint16_t lastPages = 0;
          int lastPopupPercent = 0;
          bool cancelled = false;
          bool timedOut = false;
          // Stall guard: a build whose byte/page watermark stops moving is
          // hung (SD/parser), not merely slow; then we land on the furthest
          // page built instead of freezing on the popup forever. No
          // absolute cap (v2.7): advancing progress is never a failure.
          const auto targetReached = [this]() {
            if (section->isBuildComplete()) return true;
            if (section->pageCount == 0) return false;
            const uint32_t total = section->buildTotalBytes();
            if (total == 0) return false;
            return static_cast<double>(section->buildBytesConsumed()) >=
                   static_cast<double>(pendingSpineProgress) * static_cast<double>(total);
          };
          while (!targetReached()) {
            if (foregroundBuildCancel_.load(std::memory_order_relaxed)) {
              if (millis() - buildStartMs < FOREGROUND_BUILD_CANCEL_GRACE_MS) {
                foregroundBuildCancel_.store(false, std::memory_order_relaxed);
              } else {
                cancelled = true;
                break;
              }
            }
            const unsigned long now = millis();
            // Foreground budget (v3.6, see runForegroundBuild): a percent
            // jump deep into a giant spine shows the furthest built page
            // and auto-lands when the background build reaches the target,
            // instead of holding the popup for the whole prefix layout.
            // Chapter-spine TXT percent jumps land in one chapter and
            // finish well inside the budget.
            if (now - buildStartMs >= FOREGROUND_BUILD_BUDGET_MS && section->pageCount > 0) {
              timedOut = true;
              break;
            }
            if (now - lastProgressMs >= FOREGROUND_BUILD_STALL_MS) {
              timedOut = true;
              break;
            }
            // One page per chunk, like runForegroundBuild: an 8-page chunk
            // delayed the cancel/timeout check by up to 8 pages of layout.
            if (!section->buildSomeMore(1)) {
              disarmForegroundBuild();
              if (handleBuildFailure("percent build", section->buildError())) return;
              showBuildError();
              return;
            }
            if (section->buildBytesConsumed() != lastBytes || section->builtPageCount() != lastPages) {
              lastBytes = section->buildBytesConsumed();
              lastPages = section->builtPageCount();
              lastProgressMs = millis();
            }
            // Slow-but-advancing chunk: progress, not a stall (v2.7).
            // Progress toward the jump target, not the whole spine: a 50%
            // jump lands when this reaches 100.
            const int percent =
                pendingSpineProgress > 0.0f
                    ? std::min(100, static_cast<int>(static_cast<float>(section->buildProgressPercent()) /
                                                     pendingSpineProgress))
                    : 100;
            if (renderer.hasFrameBuffer() &&
                ((percent >= lastPopupPercent + 2 && millis() - lastPopupMs >= BUILD_POPUP_MIN_INTERVAL_MS) ||
                 millis() - lastPopupMs >= 2000)) {
              // Same popup throttle as runForegroundBuild: a blocking
              // FAST_REFRESH at most every BUILD_POPUP_MIN_INTERVAL_MS.
              lastPopupPercent = percent;
              lastPopupMs = millis();
              snprintf(popupText, sizeof(popupText), "%s %d%%", tr(STR_INDEXING), percent);
              popupRect = GUI.drawPopup(renderer, popupText);
              GUI.fillPopupProgress(renderer, popupRect, percent);
              pagesUntilFullRefresh = 1;
            }
          }
          disarmForegroundBuild();
          LOG_DBG("ERS", "Percent build spine=%d target=%.3f pages=%d bytes=%u/%u cancelled=%d timeout=%d in %lums",
                  currentSpineIndex, static_cast<double>(pendingSpineProgress), section->pageCount,
                  static_cast<unsigned>(section->buildBytesConsumed()),
                  static_cast<unsigned>(section->buildTotalBytes()), cancelled, timedOut, millis() - buildStartMs);
          if (cancelled) {
            // Persist what was laid out as a partial (section.reset() ->
            // suspendBuild) so the work is not lost, then return to where
            // the jump started; without an origin, reopen this spine at
            // its first page through the normal window build.
            pendingPercentJump = false;
            explicitJumpInFlight_ = false;
            if (percentJumpHasOrigin_ && percentJumpOriginSpine_ == currentSpineIndex && section->pageCount > 0) {
              // Same-spine origin: the origin page is still readable in
              // the live section; keep the parser instead of resetting
              // into a prefix re-layout just to go back.
              section->currentPage =
                  std::clamp(percentJumpOriginPage_, 0, static_cast<int>(section->pageCount) - 1);
              percentJumpHasOrigin_ = false;
              requestUpdate();
              return;
            }
            if (percentJumpHasOrigin_) {
              currentSpineIndex = percentJumpOriginSpine_;
              nextPageNumber = std::max(0, percentJumpOriginPage_);
            } else {
              nextPageNumber = 0;
            }
            percentJumpHasOrigin_ = false;
            section.reset();
            requestUpdate();
            return;
          }
          if (section->pageCount > 0) {
            if (timedOut && !section->isBuildComplete()) {
              // Land on the furthest page actually built for now, but do
              // not discard the percent target: retain it as a ratio
              // deferred reposition (the unresolvedRestore_ mechanism) so
              // the background extension -- time-sliced, heap-gated and
              // input-yielding, unlike this foreground run -- builds past
              // the watermark to the target page and lands on it, and the
              // fallback page is never saved over progress meanwhile. A
              // manual turn/jump cancels it; leaving the chapter suspends
              // the build as a partial as usual. (A cancelled jump above
              // still returns to its origin and retains nothing.)
              percentJumpResolvedPage = static_cast<int>(section->pageCount) - 1;
              const int estimatedTotal =
                  std::max(static_cast<int>(section->pageCount), static_cast<int>(section->estimatedTotalPages()));
              cachedSpineIndex = currentSpineIndex;
              cachedVisibleTextOffset.reset();
              cachedChapterTotalPageCount = estimatedTotal;
              deferredExactPage_ = false;
              unresolvedRestore_ = true;
              deferredExplicitJump_ = explicitJumpInFlight_;
              explicitJumpInFlight_ = false;
              // Seed at/after the watermark so updateChapterBuild()'s
              // landing gate does not fire (and re-scan) every tick.
              restoreTargetPage_ = std::max(static_cast<int>(section->pageCount),
                                            static_cast<int>(pendingSpineProgress * estimatedTotal));
              LOG_DBG("ERS", "Percent jump deferred: spine %d progress %.3f target page ~%d (fallback %d, estTotal %d)",
                      currentSpineIndex, static_cast<double>(pendingSpineProgress), restoreTargetPage_,
                      *percentJumpResolvedPage, estimatedTotal);
            } else {
              // Target reached with spine left over: finish it in the
              // background so the parser (and Bluetooth deferral) does not
              // linger for the rest of the session.
              finishPercentBuildInBackground_ = section->isBuilding();
              const int totalForJump = section->isBuildComplete()
                                           ? static_cast<int>(section->pageCount)
                                           : static_cast<int>(section->estimatedTotalPages());
              const int target = static_cast<int>(pendingSpineProgress * static_cast<float>(totalForJump));
              percentJumpResolvedPage =
                  std::clamp(target, 0, static_cast<int>(section->pageCount) - 1);
            }
          } else if (timedOut) {
            section->suspendBuild();
          }
        }
      } else {
        const int target = pendingPageJump.has_value() ? *pendingPageJump : (nextPageNumber < 0 ? 0 : nextPageNumber);
        restoreTargetCandidate = target;
        const bool anchorJump = !pendingAnchor.empty();

#ifdef SAMOS_LEGACY_PRODUCT
        // Resuming a partial chapter re-parses it from the top: seconds in a long chapter.
        // When the saved page is already cached, show it now; updateChapterBuild() extends
        // the chapter in the background while the reader is on the page.
        constexpr int kOpenMargin = 0;
#else
        constexpr int kOpenMargin = PARTIAL_REBUILD_START_MARGIN;
#endif
        if (section->isPartial() &&
            (offsetJump.has_value() ? section->getPageForVisibleTextOffset(*offsetJump).has_value()
             : anchorJump           ? section->getPageForAnchor(pendingAnchor).has_value()
                                    : target + kOpenMargin < static_cast<int>(section->pageCount))) {
          LOG_DBG("ERS", "Partial covers target %d of %d; deferring extension build", target, section->pageCount);
        } else {
          // v2.6 rollback to v2.3: an explicit jump (or reopen) whose
          // target is past a large partial watermark foreground-builds to
          // the target under the indexing popup (cancellable, stall/
          // absolute timeouts, progress shown), instead of the v2.5
          // landing on the watermark page and waiting for a background
          // catch-up to yank the reader to the target later. The total
          // layout work is identical; foreground is the v2.3 worst case
          // and lands where the reader asked. Only a timeout retains the
          // target as an unresolved deferred jump (below); a cancel
          // retains nothing.
          const size_t spineBytes =
              epub->getCumulativeSpineItemSize(currentSpineIndex) -
              (currentSpineIndex > 0 ? epub->getCumulativeSpineItemSize(currentSpineIndex - 1) : 0);
          const bool willInflate = !section->hasHtmlCache();
          bool showPopup;
          if (anchorJump) {
            showPopup = !section->findAnchor(pendingAnchor).has_value() && spineBytes > BUILD_POPUP_BYTE_THRESHOLD;
          } else {
            const bool targetAvailable = target < static_cast<int>(section->pageCount);
            showPopup = !targetAvailable && ((spineBytes > BUILD_POPUP_BYTE_THRESHOLD && willInflate) ||
                                             target > BUILD_POPUP_PAGE_THRESHOLD);
          }
          if (showPopup) {
            GUI.drawPopup(renderer, tr(STR_INDEXING));
            pagesUntilFullRefresh = 1;
          }
          buildPopupPending = !showPopup;
          // Section (re)builds are the heap-hungriest path (per-word
          // allocations for the whole section). Under TTF heap pressure, shed
          // every rebuildable font cache first — dropped glyphs re-fault on
          // demand after the build. Skipped for cpfont/builtin reading: the
          // release drops the persistent advance table and mini tables, which
          // would force SD metric re-reads on every fresh chapter for no gain.
          if (!renderer.getTtfFonts().empty()) {
            if (auto* fcm = renderer.getFontCacheManager()) {
              fcm->releaseSdFontCaches();
            }
          }
          LOG_DBG("ERS", "Heap before section build: %u (max block %u)", (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMaxAllocHeap());
          bool started = true;
          {
            prepareChapterBuild();
            // Arm before startBuild: zip inflation can take seconds, and
            // un-gated input in that window queued page turns that fired
            // (and re-indexed) the moment the build landed. A live-section
            // jump already has a parser running: continue it (v2.7).
            armForegroundBuild();
            if (!section->isBuilding()) {
              GfxRenderer::FrameBufferLoan loan(renderer);
              started = section->startBuild(renderSpec, [this] { showBuildPopup(renderer, pagesUntilFullRefresh); });
            }
          }
          if (!started) {
            if (handleBuildFailure("start", section->buildError())) return;
            showBuildError();
            return;
          }
          // Progress/cancel/timeout, one page at a time up to the target
          // only: the background lookahead lays out the pages after it
          // while this page is being read.
          const ForegroundBuildResult buildResult =
              runForegroundBuild("foreground build", target, offsetJump, showPopup);
          if (buildResult == ForegroundBuildResult::Failed) {
            if (handleBuildFailure("foreground build", section->buildError())) return;
            showBuildError();
            return;
          }
          foregroundCancelled = buildResult == ForegroundBuildResult::Cancelled;
          foregroundStoppedEarly =
              buildResult == ForegroundBuildResult::StoppedEarly || foregroundCancelled;
          if (foregroundStoppedEarly && section->pageCount == 0) {
            // Nothing readable was built: do not leave a pending target
            // that re-enters this build on every render.
            section->suspendBuild();
            section.reset();
            failedBuildSpine_ = currentSpineIndex;
            failedBuildError_ = Section::BuildError::None;
            showBuildError();
            return;
          }
        }
      }
    } else {
      LOG_DBG("ERS", "Cache found, skipping build...");
    }

    if (foregroundStoppedEarly) {
      // Cancelled/timed out before the requested target: show the furthest
      // page actually built and drop the pending jump, so the next render
      // does not immediately re-enter the same foreground build. The
      // background lookahead keeps extending the chapter from here.
      // v2.5: do NOT clearDeferredReposition() here. After a
      // re-pagination (viewport change invalidating the section cache)
      // this landing is only a fallback: clearing the saved offset/total
      // and then saving the fallback page overwrote progress.bin, so a
      // book listed at 10% reopened at 0-1%. Keep the restore pending;
      // updateChapterBuild() builds toward restoreTargetPage_ and
      // applyDeferredReposition() lands on the saved offset/ratio page,
      // while saveProgress() refuses to persist the fallback.
      pendingPageJump.reset();
      // An anchor jump the build timed out before reaching is retained as
      // an unresolved deferred jump (below), not dropped: dropping it
      // stranded the reader at the spine start with the chapter list
      // showing a chapter that could never be landed on. A user-cancelled
      // build retains nothing.
      const std::string deferredAnchor = foregroundCancelled ? std::string() : pendingAnchor;
      pendingAnchor.clear();
      if (!deferredAnchor.empty()) {
        cachedSpineIndex = currentSpineIndex;
        cachedVisibleTextOffset.reset();
        // Non-empty marker applyDeferredReposition() requires; the anchor,
        // not a ratio of this total, decides the landing page.
        cachedChapterTotalPageCount =
            std::max(static_cast<int>(section->pageCount), static_cast<int>(section->estimatedTotalPages()));
        deferredExactPage_ = false;
        unresolvedRestore_ = true;
        deferredExplicitJump_ = explicitJumpInFlight_;
        explicitJumpInFlight_ = false;
        unresolvedAnchor_ = deferredAnchor;
        // Seed past the watermark so the background build keeps extending
        // (ratcheted in applyDeferredReposition while still unmapped).
        restoreTargetPage_ = static_cast<int>(section->pageCount) + PARTIAL_REBUILD_START_MARGIN;
        LOG_DBG("ERS", "Anchor jump deferred: spine %d anchor '%s' (fallback page %d)", currentSpineIndex,
                unresolvedAnchor_.c_str(), section->pageCount > 0 ? section->pageCount - 1 : 0);
      } else if ((cachedVisibleTextOffset.has_value() || cachedChapterTotalPageCount > 0) &&
          currentSpineIndex == cachedSpineIndex && restoreTargetCandidate > 0) {
        deferredExactPage_ = false;
        unresolvedRestore_ = true;
        deferredExplicitJump_ = explicitJumpInFlight_;
        explicitJumpInFlight_ = false;
        restoreTargetPage_ = restoreTargetCandidate;
        LOG_DBG("ERS", "Progress restore pending: spine %d target page %d (fallback %d, offset %u, cachedTotal %d)",
                currentSpineIndex, restoreTargetPage_, section->pageCount > 0 ? section->pageCount - 1 : 0,
                cachedVisibleTextOffset.value_or(0), cachedChapterTotalPageCount);
      } else if (!foregroundCancelled && offsetJump.has_value()) {
        // Explicit jump past the watermark retained as an offset deferred
        // reposition: TXT chapter selection (pendingAnchor resolved to a
        // visible-text offset above, target page 0), a bookmark/sync
        // offset, or a legacy/markdown restore whose saved page is 0.
        // updateChapterBuild() extends the build to restoreTargetPage_
        // (ratcheting it while the offset is still unmapped) and
        // applyDeferredReposition() lands on the offset's page once laid
        // out; saveProgress() refuses to persist the fallback meanwhile.
        // Seed the build goal from the watermark's chars-per-page so the
        // landing gate does not re-scan the offset LUT every few pages,
        // and never below the watermark (that would fire it every tick).
        const int watermark = static_cast<int>(section->pageCount);
        int seed = watermark;
        if (watermark > 1) {
          if (const auto lastOffset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(watermark - 1));
              lastOffset.has_value() && *lastOffset > 0) {
            const uint64_t estimated =
                static_cast<uint64_t>(*offsetJump) * static_cast<uint64_t>(watermark - 1) / *lastOffset;
            seed = std::max(seed, static_cast<int>(std::min<uint64_t>(estimated, 60000)));
          }
        }
        seed = std::max(seed, restoreTargetCandidate);  // page hint, when the jump carried one
        const int estimatedTotal = static_cast<int>(section->estimatedTotalPages());
        if (estimatedTotal > watermark) seed = std::min(seed, std::max(watermark, estimatedTotal - 1));
        cachedSpineIndex = currentSpineIndex;
        cachedVisibleTextOffset = offsetJump;
        cachedChapterTotalPageCount = 0;
        deferredExactPage_ = false;
        unresolvedRestore_ = true;
        deferredExplicitJump_ = explicitJumpInFlight_;
        explicitJumpInFlight_ = false;
        restoreTargetPage_ = seed;
        LOG_DBG("ERS", "Jump past partial watermark deferred: spine %d offset %u target page ~%d (fallback %d)",
                currentSpineIndex, *offsetJump, restoreTargetPage_, watermark > 0 ? watermark - 1 : 0);
      } else if (!foregroundCancelled && restoreTargetCandidate >= static_cast<int>(section->pageCount)) {
        // Explicit page target past the watermark with no offset (footnote
        // return, sync page, or the last-page sentinel from a previous-
        // chapter turn): retain the exact page (deferredExactPage_), not
        // a ratio -- scaling it by every total-estimate revision would
        // drift the landing page as the build extends. The sentinel
        // simply never becomes readable, so it lands clamped to the true
        // last page once the build settles. cachedChapterTotalPageCount
        // is only the non-empty marker applyDeferredReposition() needs.
        const int watermark = static_cast<int>(section->pageCount);
        const int estimatedTotal = std::max(watermark, static_cast<int>(section->estimatedTotalPages()));
        cachedSpineIndex = currentSpineIndex;
        cachedVisibleTextOffset.reset();
        cachedChapterTotalPageCount = estimatedTotal;
        deferredExactPage_ = true;
        unresolvedRestore_ = true;
        deferredExplicitJump_ = explicitJumpInFlight_;
        explicitJumpInFlight_ = false;
        restoreTargetPage_ = restoreTargetCandidate;
        LOG_DBG("ERS", "Page jump past partial watermark deferred: spine %d target page %d (fallback %d, estTotal %d)",
                currentSpineIndex, restoreTargetPage_, watermark > 0 ? watermark - 1 : 0, estimatedTotal);
      } else {
        clearDeferredReposition();
      }
      // A user-cancelled live-section jump returns to the page it started
      // from (still readable in the retained section), not the watermark.
      nextPageNumber = (foregroundCancelled && liveJumpOriginPage >= 0)
                           ? std::clamp(liveJumpOriginPage, 0,
                                        std::max(0, static_cast<int>(section->pageCount) - 1))
                           : (section->pageCount > 0 ? static_cast<int>(section->pageCount) - 1 : 0);
    }
    if (pendingPageJump.has_value()) {
      section->currentPage = *pendingPageJump;
      pendingPageJump.reset();
    } else {
      section->currentPage = nextPageNumber;
      if (section->currentPage < 0) section->currentPage = 0;
    }

    if (!foregroundStoppedEarly && offsetJump.has_value()) {
      if (const auto offsetPage = section->getPageForVisibleTextOffset(*offsetJump)) {
        section->currentPage = *offsetPage;
        legacyProgressPending = false;
        clearDeferredReposition();
      }
    }
    if (legacyProgressPending && !unresolvedRestore_) {
      // A legacy/markdown restore deferred past the watermark resolves
      // (and clears this) when applyDeferredReposition() lands on it.
      loadProtectionError = "txt progress migration failed";
      handleLoadFailure();
      return;
    }
    if (explicitOffsetJump && !unresolvedRestore_) {
      clearDeferredReposition();
    }
    pendingOffsetJump.reset();

    if (!foregroundStoppedEarly && !pendingAnchor.empty()) {
      const auto page = section->findAnchor(pendingAnchor);
      if (page) {
        section->currentPage = *page;
        LOG_DBG("ERS", "Resolved anchor '%s' to page %d", pendingAnchor.c_str(), *page);
      } else if (section->isPartial() || section->isBuilding()) {
        // Not laid out yet: retain as an unresolved deferred jump; the
        // background build extends to it and applyDeferredReposition()
        // lands on it. Only a settled build proves the anchor absent.
        cachedSpineIndex = currentSpineIndex;
        cachedVisibleTextOffset.reset();
        cachedChapterTotalPageCount =
            std::max(static_cast<int>(section->pageCount), static_cast<int>(section->estimatedTotalPages()));
        deferredExactPage_ = false;
        unresolvedRestore_ = true;
        deferredExplicitJump_ = explicitJumpInFlight_;
        explicitJumpInFlight_ = false;
        unresolvedAnchor_ = pendingAnchor;
        restoreTargetPage_ = static_cast<int>(section->pageCount) + PARTIAL_REBUILD_START_MARGIN;
        LOG_DBG("ERS", "Anchor '%s' not built yet; jump retained (spine %d)", pendingAnchor.c_str(),
                currentSpineIndex);
      } else {
        LOG_DBG("ERS", "Anchor '%s' absent from settled spine %d; staying at page %d", pendingAnchor.c_str(),
                currentSpineIndex, section->currentPage);
      }
      pendingAnchor.clear();
    }

    if (pendingPercentJump && section->pageCount > 0) {
      // Exact total for a finalized section; the byte-ratio estimate for a
      // partial/building one (pageCount there is only the watermark, so
      // scaling by it would land far short of the requested percent).
      const int totalForJump = (section->isPartial() || section->isBuilding())
                                   ? static_cast<int>(section->estimatedTotalPages())
                                   : static_cast<int>(section->pageCount);
      int newPage = percentJumpResolvedPage.value_or(
          static_cast<int>(pendingSpineProgress * static_cast<float>(totalForJump)));
      newPage = std::clamp(newPage, 0, static_cast<int>(section->pageCount) - 1);
      section->currentPage = newPage;
      pendingPercentJump = false;
      percentJumpHasOrigin_ = false;
    } else if (pendingPercentJump) {
      // Empty spine: nothing to land on. Clear the request instead of
      // leaving it set to re-trigger a build on every later render.
      pendingPercentJump = false;
      percentJumpHasOrigin_ = false;
    }
    if (stylesDisabledForSession_) {
      LOG_INF("ERS", "Basic layout ready: spine=%d page=%d (free=%u, min=%u, maxAlloc=%u)", currentSpineIndex,
              section->currentPage, static_cast<unsigned>(ESP.getFreeHeap()),
              static_cast<unsigned>(ESP.getMinFreeHeap()), static_cast<unsigned>(ESP.getMaxAllocHeap()));
    }
    // Fresh section landing (chapter/percent/anchor jump, next chapter,
    // reopen, restore after a child screen): prebuild the pages after the
    // landing page at lookahead-window priority so consecutive turns are
    // immediately possible instead of waiting at the watermark. For a
    // partial this starts the catch-up now (needsPartialRebuild margin);
    // for a fresh build the window term already runs and the flag simply
    // clears at the window edge in updateChapterBuild().
    prebuildAfterJump_ = true;
    // Landed (not deferred): the explicit jump is complete. A deferred
    // target already transferred the flag to deferredExplicitJump_.
    if (!unresolvedRestore_) explicitJumpInFlight_ = false;
  }

  // A page turn outran the build watermark. With the background lookahead
  // this should be rare; when it happens, build only up to the requested
  // page, with progress/cancel/timeout. The old path built 8-page chunks
  // synchronously under a static "indexing" popup (partial) or no popup at
  // all (fresh build) -- and for a partial whose rebuild had not yet
  // re-laid the old watermark, pageCount stayed pinned while chunk after
  // chunk re-parsed from the top, which looked exactly like a hang.
  if (section->currentPage >= static_cast<int>(section->pageCount) &&
      (section->isPartial() || section->isBuilding())) {
    if (!section->isBuilding()) {
      prepareChapterBuild();
      armForegroundBuild();  // gate input during startBuild inflation too
      if (!section->startBuild(renderSpec)) {
        if (handleBuildFailure("partial start", section->buildError())) return;
        showBuildError();
        return;
      }
    }
    // Build at most one page past the watermark, however far currentPage
    // ran ahead (queued turns, auto-turn): one touch must never queue a
    // multi-page foreground indexing run.
    const int extensionTarget = std::min(section->currentPage, static_cast<int>(section->pageCount));
    const ForegroundBuildResult buildResult =
        runForegroundBuild("extension build", extensionTarget, std::nullopt, false);
    if (buildResult == ForegroundBuildResult::Failed) {
      if (handleBuildFailure("extension build", section->buildError())) return;
      showBuildError();
      return;
    }
    if (section->pageCount > 0 && section->currentPage >= static_cast<int>(section->pageCount)) {
      // Cancelled/timed out, or currentPage had run past the one-page
      // extension: stay on the last readable page. The build stays alive,
      // so the background lookahead keeps extending it and a later turn
      // does not restart the parse from the top.
      section->currentPage = static_cast<int>(section->pageCount) - 1;
    }
  }

  if (!section->isBuilding() && section->pageCount > 0 &&
      section->currentPage >= static_cast<int>(section->pageCount)) {
    section->currentPage = section->pageCount - 1;
  }

  applyDeferredReposition();

  renderer.clearScreen();

  if (section->pageCount == 0) {
    LOG_DBG("ERS", "No pages to render");
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_EMPTY_CHAPTER), true, EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  if (section->currentPage < 0 || section->currentPage >= section->pageCount) {
    LOG_DBG("ERS", "Page out of bounds: %d (max %d)", section->currentPage, section->pageCount);
    renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_OUT_OF_BOUNDS), true, EpdFontFamily::BOLD);
    renderStatusBar();
    renderer.displayBuffer();
    automaticPageTurnActive = false;
    showPendingSyncSaveError();
    return;
  }

  updateBookmarkFlag();

  // Serialize SD access in this render path against the main task's SD writes
  // (progress, bookmarks, background build) so they cannot interleave mid-FAT-op.
#if FREEINK_DEVICE_EEGO_A4 && !defined(SIMULATOR)
  HalStorage::StorageLock storageLock;
#endif

  {
    std::unique_ptr<Page> p;
#if SAM_READER_PAGE_CACHE
    // Reuse the page the idle cache build already decoded for this turn:
    // no section-file open, LUT seeks or deserialization on the turn path.
    {
      const auto key = pageCacheKey(section->currentPage, orientedMarginTop, orientedMarginRight,
                                    orientedMarginBottom, orientedMarginLeft);
      for (int slot = 0; slot < kPageCacheSlots; ++slot) {
        if (prefetchedValid_[slot] && prefetchedKey_[slot] == key) {
          p = std::move(prefetchedPage_[slot]);
          prefetchedValid_[slot] = false;
          break;
        }
      }
    }
#endif
    if (!p) p = section->loadPage(section->currentPage);
    if (!p) {
      LOG_ERR("ERS", "Failed to load page from SD - clearing section cache");
      automaticPageTurnActive = false;
      const bool giveUp = ++pageLoadRetryCount > MAX_PAGE_LOAD_RETRIES;
      section->abandonBuild();
      section->clearCache();
      section.reset();
      if (giveUp) {
        LOG_ERR("ERS", "Page load retry limit reached, aborting");
        pageLoadRetryCount = 0;
        renderer.clearScreen();
        renderer.drawCenteredText(UI_12_FONT_ID, 300, tr(STR_PAGE_LOAD_ERROR), true, EpdFontFamily::BOLD);
        renderer.displayBuffer();
        showPendingSyncSaveError();
        return;
      }
      requestUpdate();
      showPendingSyncSaveError();
      return;
    }
    pageLoadRetryCount = 0;

    currentPageVisibleOffset = p->visibleTextOffset;
    renderedSpineIndex_ = currentSpineIndex;
    currentPageFootnotes = std::move(p->footnotes);
    currentPageLinks = std::move(p->links);
#ifdef SAMOS_PRODUCT
    if (readerVertical()) {
      // Link rectangles are in layout axes; transpose into screen axes so
      // the tap test (which only subtracts margins) stays unchanged.
      const int contentWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
      for (auto& link : currentPageLinks) {
        const int16_t layoutX = link.x;
        const int16_t layoutY = link.y;
        const int16_t layoutW = link.width;
        const int16_t layoutH = link.height;
        link.x = static_cast<int16_t>(contentWidth - layoutY - layoutH);
        link.y = layoutX;
        link.width = layoutH;
        link.height = layoutW;
      }
    }
#endif
    currentPageLinkMarginLeft = orientedMarginLeft;
    currentPageLinkMarginTop = orientedMarginTop;

    // The overlay and non-tiled grayscale renderer share the renderer's single
    // stored-BW slot. Release the old page snapshot before renderContents()
    // needs that slot, then snapshot the newly rendered page below.
    discardOverlayPage();

    const auto start = millis();
    renderContents(std::move(p), orientedMarginTop, orientedMarginRight, orientedMarginBottom, orientedMarginLeft);
    LOG_DBG("ERS", "Rendered page in %dms", millis() - start);
    lastRenderCompleteMs = millis();
    markPageRendered();
  }

  if (currentSpineIndex != lastSavedSpineIndex || section->currentPage != lastSavedPage ||
      section->pageCount != lastSavedPageCount) {
    if (saveProgress(currentSpineIndex, section->currentPage, section->estimatedTotalPages())) {
      lastSavedSpineIndex = currentSpineIndex;
      lastSavedPage = section->currentPage;
      lastSavedPageCount = section->estimatedTotalPages();
    }
  }

  showPendingSyncSaveError();

  if (pendingScreenshot) {
    pendingScreenshot = false;
    ScreenshotUtil::takeScreenshot(renderer);
  }

  if (showBookmarkMessage) {
    GUI.drawPopup(renderer, bookmarkRemoved ? tr(STR_BOOKMARK_REMOVED) : tr(STR_BOOKMARK_ADDED));
  }

  if (showDictionaryMessage) {
    GUI.drawPopup(renderer, tr(STR_DICT_NO_DICT_SET));
  }

  // Toolbar menu: overlay the toolbar / panel on top of the freshly rendered page.
  if (overlay != Overlay::None && usesToolbarMenu()) {
    // The page just re-rendered under the overlay: refresh the snapshot that
    // backs panel->toolbar restores (any previous copy is stale).
    overlayPageStored = renderer.storeBwBuffer();
    renderOverlay();
    // An open option picker rides on top of the freshly drawn panel.
    if (overlayPopup.isActive()) overlayPopup.render(renderer);
    // FAST, same as openOverlay: HALF's inverting pass flashes the sheet
    // (white, in night mode) on every repaint under an open panel. Any AA
    // residue a FAST differential leaves under the chrome has not shown in
    // practice; restore a HALF cleanup here if text ever visibly ghosts
    // through the sheet (see #2190 for the mechanism).
    pushOverlayRefresh();
  }
}

void EpubReaderActivity::onEndOfBookRendered() {
  automaticPageTurnActive = false;
  clearPendingWatermarkTurns();
  if (pendingSyncSaveError) {
    pendingSyncSaveError = false;
    GUI.drawPopup(renderer, tr(STR_SAVE_PROGRESS_FAILED));
  } else if (pendingSyncLaunchError) {
    pendingSyncLaunchError = false;
    GUI.drawPopup(renderer, tr(STR_SYNC_FAILED_MSG));
  }
}

bool EpubReaderActivity::applyDeferredReposition() {
  if ((!cachedVisibleTextOffset.has_value() && cachedChapterTotalPageCount == 0) || !section) {
    return false;
  }
  if (currentSpineIndex != cachedSpineIndex) {
    clearDeferredReposition();
    return false;
  }
  if (unresolvedRestore_ && cachedVisibleTextOffset.has_value() && section->isBuilding() &&
      !section->buildReachedVisibleTextOffset(*cachedVisibleTextOffset)) {
    // Target offset not laid out yet: the on-disk LUT cannot map it either
    // (it was unmapped when the deferral was armed and the partial file
    // does not change under a running build), so skip the SD LUT scan on
    // every render. updateChapterBuild() ratchets the build goal and
    // retries the moment the build reaches the offset.
    return false;
  }
  const bool buildSettled = !section->isBuilding() && !section->isPartial();
  int newPage = section->currentPage;
  bool mappedOffset = false;
  if (!unresolvedAnchor_.empty()) {
    // Deferred anchor jump. While building, poll only the in-RAM anchors
    // (the on-disk map does not change under a running build, and this
    // runs on renders); once settled, the disk map is authoritative.
    const auto anchorPage = section->isBuilding() ? section->findAnchorDuringBuild(unresolvedAnchor_)
                                                  : section->findAnchor(unresolvedAnchor_);
    if (anchorPage) {
      newPage = *anchorPage;
      mappedOffset = true;  // exact target: skip ratio/exact-page logic
      LOG_DBG("ERS", "Deferred anchor '%s' landed on page %d", unresolvedAnchor_.c_str(), newPage);
    } else if (buildSettled) {
      // The whole spine is laid out and the anchor is not in it: the jump
      // can never land. Give up (staying on the fallback page) instead of
      // holding progress saving hostage forever.
      LOG_DBG("ERS", "Deferred anchor '%s' absent from settled spine %d; giving up", unresolvedAnchor_.c_str(),
              currentSpineIndex);
      clearDeferredReposition();
      return false;
    } else {
      const int builtOrReadable =
          std::max(static_cast<int>(section->pageCount), static_cast<int>(section->builtPageCount()));
      if (unresolvedRestore_ && builtOrReadable > restoreTargetPage_) {
        restoreTargetPage_ = builtOrReadable + PARTIAL_REBUILD_START_MARGIN;
      }
      return false;
    }
  } else if (cachedVisibleTextOffset.has_value()) {
    if (const auto offsetPage = section->getPageForVisibleTextOffset(*cachedVisibleTextOffset)) {
      newPage = *offsetPage;
      mappedOffset = true;
    } else if (!buildSettled) {
      // Offset not laid out yet (re-pagination rebuild still short of the
      // saved position): keep the restore pending instead of ratio-
      // scaling or dropping it. updateChapterBuild() retries when the
      // build passes the target; a manual turn/jump cancels it. If the
      // build already passed the nominal target page (pagination shift
      // moved the offset page further), extend the build goal so the
      // window cap cannot strand the restore just short of it.
      const int builtOrReadable =
          std::max(static_cast<int>(section->pageCount), static_cast<int>(section->builtPageCount()));
      if (unresolvedRestore_ && builtOrReadable > restoreTargetPage_) {
        restoreTargetPage_ = builtOrReadable + PARTIAL_REBUILD_START_MARGIN;
      }
      return false;
    }
  }
  if (!mappedOffset && deferredExactPage_) {
    newPage = restoreTargetPage_;  // exact page target; ratio scaling would drift it
  } else if (!mappedOffset && cachedChapterTotalPageCount > 0) {
    // Ratio restore against the ESTIMATED TOTAL, never section->pageCount:
    // for a partial pageCount is only the build watermark (e.g. the
    // 48-page window), and scaling the saved page by watermark/total
    // collapsed a 10% position to page ~0-1%. Base is the saved page
    // when the current page is merely the stopped-early fallback.
    const int total = static_cast<int>(section->estimatedTotalPages());
    const int basePage =
        (unresolvedRestore_ && restoreTargetPage_ >= 0) ? restoreTargetPage_ : section->currentPage;
    if (total > 0 && total != cachedChapterTotalPageCount) {
      newPage = static_cast<int>(static_cast<float>(basePage) / static_cast<float>(cachedChapterTotalPageCount) *
                                 static_cast<float>(total));
    } else if (unresolvedRestore_) {
      newPage = basePage;
    }
  }
  if (newPage < 0) newPage = 0;
  if (!buildSettled && section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
    if (unresolvedRestore_ && newPage > restoreTargetPage_) restoreTargetPage_ = newPage;
    return false;  // restored page not readable yet; keep pending
  }
  if (section->pageCount > 0 && newPage >= static_cast<int>(section->pageCount)) {
    newPage = section->pageCount - 1;
  }
#if FREEINK_DEVICE_EEGO_A4
  if (mappedOffset && currentPageVisibleOffset.has_value()) {
    if (const auto newPageOffset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(newPage));
        newPageOffset == currentPageVisibleOffset) {
      clearDeferredReposition();
      return false;
    }
  }
#endif
  if (mappedOffset) legacyProgressPending = false;  // deferred legacy/markdown restore landed
  const bool changed = newPage != section->currentPage;
  if (changed) {
    LOG_DBG("ERS", "Deferred reposition: page %d -> %d (offset %u, cachedTotal %d, estTotal %d)",
            section->currentPage, newPage, cachedVisibleTextOffset.value_or(0), cachedChapterTotalPageCount,
            static_cast<int>(section->estimatedTotalPages()));
    section->currentPage = newPage;
  }
  clearDeferredReposition();
  return changed;
}

void EpubReaderActivity::clearDeferredReposition() {
  cachedChapterTotalPageCount = 0;
  cachedVisibleTextOffset.reset();
  unresolvedRestore_ = false;
  deferredExactPage_ = false;
  restoreTargetPage_ = -1;
  unresolvedAnchor_.clear();
  explicitJumpInFlight_ = false;
  deferredExplicitJump_ = false;
  // Landing, superseding, or abandoning a target re-arms failure auto-retry
  // for whatever build comes next. handleBuildFailure()'s deferred
  // conversion sets its fields directly (never via this clear) and counts
  // its retry last, so the budget survives the conversion itself.
  buildFailureRetries_ = 0;
  buildAutoRetryBlocked_ = false;
}

void EpubReaderActivity::beginExplicitJump() {
  clearDeferredReposition();
  explicitJumpInFlight_ = true;
}

bool EpubReaderActivity::saveProgress(int spineIndex, int currentPage, int pageCount) {
  if (legacyProgressPending) return false;
  // Never persist the stopped-early fallback page over the saved
  // position while its restore is still pending (see unresolvedRestore_).
  if (unresolvedRestore_) return false;
  int progressPercent = 0;
  if (epub->getBookSize() > 0 && pageCount > 0) {
    const float chapterProgress = static_cast<float>(currentPage + 1) / static_cast<float>(pageCount);
    progressPercent =
        clampPercent(static_cast<int>(epub->calculateProgress(spineIndex, chapterProgress) * 100.0f + 0.5f));
  }

  std::optional<uint32_t> offset;
  if (footnoteDepth > 0 && savedPositions[0].spineIndex == spineIndex && savedPositions[0].pageNumber == currentPage) {
    offset = savedPositions[0].visibleTextOffset;
  } else if (section && spineIndex == currentSpineIndex && currentPage >= 0 && currentPage < section->pageCount) {
    offset = (currentPage == section->currentPage && currentPageVisibleOffset.has_value())
                 ? currentPageVisibleOffset
                 : section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage));
  }
  uint8_t chapterProgress = getStatsChapterProgressPercent(currentPage, pageCount);
  const std::string chapterTitle = statsChapterTitle(spineIndex, offset, &chapterProgress);
  READING_STATS.updateProgress(static_cast<uint8_t>(progressPercent), progressPercent >= 100, chapterTitle,
                               chapterProgress);
  const bool saved = EpubReaderUtils::saveProgress(*epub, spineIndex, currentPage, pageCount, offset);
#ifdef SAMOS_LEGACY_PRODUCT
  if (saved && markdownProgressPending_) {
    const std::string checkpoint = epub->getCachePath() + "/md-resume-v1.bin";
    if (Storage.remove(checkpoint.c_str())) markdownProgressPending_ = false;
  }
#endif
#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
  if (saved && clearInitialProgressAfterSave_ && WeReadStore::clearInitialProgress(wereadBookId_)) {
    clearInitialProgressAfterSave_ = false;
  }
#endif
  return saved;
}

void EpubReaderActivity::rememberCurrentContentOffset() {
  cachedVisibleTextOffset.reset();
  if (section && section->currentPage >= 0 && section->currentPage < section->pageCount) {
    cachedVisibleTextOffset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(section->currentPage));
  }
}

#if SAM_READER_PAGE_CACHE
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
// A page that renders on the native 16-level path: anti-aliased text with no images or
// only JPEG ones (they decode straight into the frame). Must match use16LevelText.
bool EpubReaderActivity::nativeGray16Page(const Page& page) const {
  return SETTINGS.textAntiAliasing && !renderer.isInverted() && renderer.getGrayscaleLevels() == 16 &&
         !SETTINGS.readingBackgroundEnabled && page.imagesAreAllJpeg();
}
#endif

bool EpubReaderActivity::pageCacheEligible() const {
  // No !section->isBuilding() here, deliberately. The page cache renders ONE page --
  // the current one or the next -- and Section::loadPage() is written to serve exactly
  // that while a build is in flight: it reads from the in-RAM build LUT, and returns
  // null for a page the build has not laid out yet. The caller already treats that null
  // as a clean skip. Gating the whole feature on the chapter being finished coupled two
  // independent things, and on this board the chapter build routinely does not finish:
  // the CSS parse needs 65,536 B and the device has ~48 KB free while reading, so the
  // build stalls (the log stops at "Page 8 processed" and never reports completion),
  // isBuilding() stays true for the rest of the session, and the cache then never
  // engages at all -- every turn is a full render instead of the cached one.
  // Strip-upload panels were excluded because the hit path copied whole
  // planes; the SamOS/Metalio tiled branch now writes cached planes as
  // strips, so strips are fine there. Read Pico keeps its original gate.
#if defined(SAMOS_PRODUCT) && FREEINK_DEVICE_METALIO_EINK4
  constexpr bool stripUploadsOk = true;
#else
  const bool stripUploadsOk = !renderer.supportsStripGrayscale();
#endif
  return !pageCacheFailed_ && section && renderer.hasFrameBuffer() && !activityManager.isSwitchPending() &&
         overlay == Overlay::None && fontPromptState == FontPromptState::Idle && !renderer.isInverted() &&
         SETTINGS.textAntiAliasing && !SETTINGS.readingBackgroundEnabled && stripUploadsOk &&
         renderer.supportsTextOnlyCombinedBase();
}

ReaderPageCacheKey EpubReaderActivity::pageCacheKey(const int page, const int top, const int right, const int bottom,
                                                    const int left) const {
  return {
      .spec = effectiveRenderSpec(renderer.getScreenWidth() - left - right, renderer.getScreenHeight() - top - bottom),
      .sectionGeneration = sectionGeneration_,
      .renderEpoch = renderEpoch_,
      .spine = currentSpineIndex,
      .page = page,
      .top = top,
      .right = right,
      .bottom = bottom,
      .left = left,
      .orientation = SETTINGS.orientation,
      .fakeBold = SETTINGS.fakeBold,
      .textWeight = readerTextWeight(),
      .antiAliasing = SETTINGS.textAntiAliasing != 0,
      .inverted = renderer.isInverted(),
      .background = SETTINGS.readingBackgroundEnabled != 0,
      .guideLine = SETTINGS.readingGuideLineEnabled != 0,
      .guideStyle = SETTINGS.readingGuideLineStyle,
      .guideOffset = SETTINGS.readingGuideLineOffset,
#ifdef SAMOS_PRODUCT
      .zhConvertMode = SETTINGS.samZhConvertMode};
#else
      .zhConvertMode = 0};
#endif
}

#ifdef SAMOS_LEGACY_PRODUCT
// A 16-level page builds in ~270 ms, so start soon after the turn: at 400 ms readers
// turning every second never found the next page ready. Input still cancels the build.
uint32_t EpubReaderActivity::idleRenderDelayMs() const { return pageCacheFailed_ ? 0 : 120; }
#else
uint32_t EpubReaderActivity::idleRenderDelayMs() const { return pageCacheFailed_ ? 0 : 400; }
#endif

void EpubReaderActivity::freePageCache() {
  for (int slot = 0; slot < kPageCacheSlots; ++slot) {
    prefetchedPage_[slot].reset();
    prefetchedValid_[slot] = false;
    pageCacheBase_[slot].reset();
    pageCacheLsb_[slot].reset();
    pageCacheMsb_[slot].reset();
    pageCacheStash_[slot].reset();
    pageCache16_[slot].reset();
    pageCacheIs16_[slot] = false;
    pageCache_[slot].state = ReaderPageCache::State::Empty;
  }
}

void EpubReaderActivity::renderIdle(const uint32_t generation) {
  const auto cancelled = [&] { return activityManager.idleRenderCancelled(generation); };
  // Every exit below names the condition it took. Without that, "the cache never hits"
  // is indistinguishable from "the build was cancelled", "the layout moved since the
  // last render" and "the next page has images" -- and each of those needs a different
  // fix. The lines are cheap: this hook runs at most once between two renders.
  if (cancelled()) {
    LOG_DBG("ERS", "Page cache: skip, cancelled before start");
    return;
  }
  if (!pageCacheEligible()) {
    // Name every input to pageCacheEligible(), because "not eligible" is ten conditions
    // at once and only one of them is the one that fires. The display-capability pair at
    // the end is the reason this needs saying out loud: on readpico the panel is driven
    // row by row from an LCD_CAM path, so supportsStripGrayscale() and
    // supportsTextOnlyCombinedBase() can legitimately differ from the SSD1677 boards the
    // gate was written against.
    LOG_DBG("ERS",
            "Page cache: skip, not eligible (failed=%d section=%d building=%d fb=%d switch=%d ovl=%d prompt=%d "
            "inv=%d aa=%d bg=%d strip=%d combined=%d)",
            static_cast<int>(pageCacheFailed_), static_cast<int>(section != nullptr),
            static_cast<int>(section != nullptr && section->isBuilding()), static_cast<int>(renderer.hasFrameBuffer()),
            static_cast<int>(activityManager.isSwitchPending()), static_cast<int>(overlay != Overlay::None),
            static_cast<int>(fontPromptState != FontPromptState::Idle), static_cast<int>(renderer.isInverted()),
            static_cast<int>(SETTINGS.textAntiAliasing), static_cast<int>(SETTINGS.readingBackgroundEnabled),
            static_cast<int>(renderer.supportsStripGrayscale()),
            static_cast<int>(renderer.supportsTextOnlyCombinedBase()));
    return;
  }
  const auto& layout = renderedPageKey_;
  // A main-loop reflow/jump may have replaced the section since the last render.
  if (layout != pageCacheKey(section->currentPage, layout.top, layout.right, layout.bottom, layout.left)) {
    LOG_DBG("ERS", "Page cache: skip, layout moved since the last render");
    return;
  }

  // Slot 0 covers the page a forward turn lands on, slot 1 the page a backward turn
  // lands on. Both are worth building: a reader turns both ways, and one slot could only
  // ever cover +1, which made every backward turn a guaranteed miss. A reading pace
  // leaves room for both (~700 ms each); an unusually fast test pace cuts the second
  // short, which is what the cancelled() check between them is for.
  // A build cut short by input stays retryable: the render task re-arms the idle pass
  // once input is quiet, and a Skipped slot would otherwise never be built again.
  const auto build = [&](const int slot, const ReaderPageCacheKey& key) {
    if (!buildPageCacheSlot(slot, key, generation) && cancelled() && pageCache_[slot].key == key &&
        pageCache_[slot].state == ReaderPageCache::State::Skipped) {
      pageCache_[slot].state = ReaderPageCache::State::Empty;
    }
  };
  auto forward = layout;
  ++forward.page;
  if (forward.page < static_cast<int>(section->pageCount)) build(0, forward);
  if (cancelled() || pageCacheFailed_) return;
  auto backward = layout;
  --backward.page;
  if (backward.page >= 0 && !section->isBuilding()) build(1, backward);
#if FREEINK_DEVICE_READPICO && defined(SAMOS_LEGACY_PRODUCT)
  if (forward.page >= static_cast<int>(section->pageCount) && !cancelled() && !pageCacheFailed_) {
    prefetchNextChapter(layout, generation);
  }
#endif
}

#if FREEINK_DEVICE_READPICO && defined(SAMOS_LEGACY_PRODUCT)
// On a chapter's last page the forward slot is free: build the next chapter and render
// its first page into it. Comics put one picture in each chapter, so without this every
// turn decoded a JPEG in the foreground (~3.5 s); now it happens while the page is read.
// Only small chapters: the build itself cannot be interrupted, so a long text chapter
// would hold up the next input. Its section file is kept, so the turn loads it quickly.
void EpubReaderActivity::prefetchNextChapter(const ReaderPageCacheKey& layout, const uint32_t generation) {
  constexpr size_t kMaxPrefetchChapterBytes = 24 * 1024;
  const int next = currentSpineIndex + 1;
  if (!section || section->isPartial() || section->isBuilding() || next >= epub->getSpineItemsCount()) return;
  const size_t bytes = epub->getCumulativeSpineItemSize(next) - epub->getCumulativeSpineItemSize(currentSpineIndex);
  if (bytes > kMaxPrefetchChapterBytes) return;
  if (ESP.getFreeHeap() < BACKGROUND_BUILD_MIN_FREE_HEAP || ESP.getMaxAllocHeap() < BACKGROUND_BUILD_MIN_MAX_ALLOC) {
    LOG_DBG("ERS", "Next chapter prefetch: skip, low heap");
    return;
  }
  auto key = layout;
  key.spine = next;
  key.page = 0;
  key.sectionGeneration = sectionGeneration_ + 1;  // what the turn's new Section will carry
  if (pageCache_[0].attempted(key)) return;
  const auto started = millis();
  auto nextSection = makeUniqueNoThrow<Section>(epub, next, renderer);
  if (!nextSection) return;
  if (!nextSection->loadSectionFile(key.spec) || nextSection->isPartial()) {
    if (activityManager.idleRenderCancelled(generation)) return;
    if (!nextSection->createSectionFile(key.spec)) {
      LOG_DBG("ERS", "Next chapter prefetch: build failed (spine %d)", next);
      return;
    }
  }
  if (nextSection->pageCount == 0 || activityManager.idleRenderCancelled(generation)) return;
  const bool ready = buildPageCacheSlot(0, key, generation, nextSection.get());
  LOG_DBG("ERS", "Next chapter prefetch: spine %d ready=%d in %lums", next, ready, millis() - started);
}
#endif

// Build one page into one slot. Returns true when the slot ends up holding a finished
// page; every other exit leaves it Skipped and logs why. Runs only from renderIdle(),
// on the render task while holding the render lock. Cancellation must be bounded.
bool EpubReaderActivity::buildPageCacheSlot(const int slot, const ReaderPageCacheKey& key, const uint32_t generation,
                                            Section* source) {
  const auto cancelled = [&] { return activityManager.idleRenderCancelled(generation); };
  if (pageCache_[slot].attempted(key)) {
    LOG_DBG("ERS", "Page cache: slot %d skip, page %d already attempted (state=%d)", slot, key.page,
            static_cast<int>(pageCache_[slot].state));
    return false;
  }
  pageCache_[slot].key = key;
  pageCache_[slot].state = ReaderPageCache::State::Skipped;
  prefetchedPage_[slot].reset();
  prefetchedValid_[slot] = false;
  // Retain the decoded page for the turn itself when the heap can spare it:
  // the foreground then skips the section-file open, LUT seeks and the
  // per-line deserialization allocations. The guard keeps the section
  // build's heap gate (32 KiB free / 16 KiB max block) comfortably clear.
  const auto retainPage = [this, slot, &key](std::unique_ptr<Page>& page) {
    if (page && ESP.getFreeHeap() >= 80 * 1024 && ESP.getMaxAllocHeap() >= 32 * 1024) {
      prefetchedPage_[slot] = std::move(page);
      prefetchedKey_[slot] = key;
      prefetchedValid_[slot] = true;
    }
  };
  const bool vertical = key.spec.verticalText;
  const int contentWidth = renderer.getScreenWidth() - key.left - key.right;
  const int cellWidth = renderer.getLineHeight(key.spec.fontId, key.spec.lineCompression);

  auto page = (source ? source : section.get())->loadPage(key.page);
  if (!page) {
    LOG_ERR("ERS", "Page cache: slot %d, page %d failed to load", slot, key.page);
    return false;
  }
  if (cancelled()) {
    LOG_DBG("ERS", "Page cache: slot %d, page %d cancelled after the load", slot, key.page);
    return false;
  }
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
  const bool native16 = nativeGray16Page(*page);
#else
  constexpr bool native16 = false;
#endif
  if (page->hasImages() && !native16) {
    if (slot != 0 || !page->hasImagesNeedingDecode()) return false;
    const size_t bytes = renderer.getBufferSize();
    if (!bytes) return false;
    if (!pageCacheStash_[slot]) {
      if (!memory::psramHasHeadroom(bytes, bytes, 16 * 1024)) return false;
      pageCacheStash_[slot] = memory::makePsramByteBufferUninitializedNoThrow(bytes);
      if (!pageCacheStash_[slot]) return false;  // Optional work must not disable the text cache.
    }
    if (cancelled()) return false;
    auto* live = renderer.getFrameBuffer();
    memcpy(pageCacheStash_[slot].get(), live, bytes);
    const auto mode = renderer.getRenderMode();
    const ScopedCleanup restore{[&] {
      renderer.setRenderMode(mode);
      memcpy(live, pageCacheStash_[slot].get(), bytes);
      ImageBlock::releaseRenderCache();
    }};
    uint32_t idleGeneration = generation;
    const CancelCheck cancellation{&idleGeneration, [](void* context) {
                                     return activityManager.idleRenderCancelled(*static_cast<uint32_t*>(context));
                                   }};
    const auto started = millis();
    GfxRenderer::FrameBufferLoan loan(renderer);
    const bool ready = page->warmImages(renderer, key.left, key.top, cancellation, vertical, contentWidth);
    LOG_DBG("ERS", "Image prewarm: page=%d ready=%d cancelled=%d time=%lums", key.page, ready,
            cancellation.isCancelled(), millis() - started);
    retainPage(page);
    return false;  // Only .pxc is warmed; foreground still renders the grayscale image.
  }

  const size_t bytes = renderer.getBufferSize();
  if (bytes == 0) return false;
  if (!pageCacheBase_[slot]) {
    constexpr size_t kContiguousReserve = 16 * 1024;
    // Reserve the slots still to allocate; the forward slot is already charged for slot 1.
    if (memory::psramHasHeadroom(static_cast<size_t>(kPageCacheSlots - slot) * 4 * bytes, bytes, kContiguousReserve)) {
      pageCacheBase_[slot] = memory::makePsramByteBufferUninitializedNoThrow(bytes);
      pageCacheLsb_[slot] = memory::makePsramByteBufferUninitializedNoThrow(bytes);
      pageCacheMsb_[slot] = memory::makePsramByteBufferUninitializedNoThrow(bytes);
      if (!pageCacheStash_[slot]) pageCacheStash_[slot] = memory::makePsramByteBufferUninitializedNoThrow(bytes);
    }
    if (!pageCacheBase_[slot] || !pageCacheLsb_[slot] || !pageCacheMsb_[slot] || !pageCacheStash_[slot]) {
      freePageCache();
      pageCacheFailed_ = true;
      LOG_ERR("ERS", "Page cache off: PSRAM allocation of %u B failed", static_cast<unsigned>(4 * bytes));
      return false;
    }
  }
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
  if (native16 && !pageCache16_[slot]) {
    const size_t frameBytes = renderer.grayscale16FrameBytes();
    if (memory::psramHasHeadroom(frameBytes, frameBytes, 64 * 1024)) {
      pageCache16_[slot] = memory::makePsramByteBufferUninitializedNoThrow(frameBytes);
    }
    if (!pageCache16_[slot]) {
      LOG_ERR("ERS", "Page cache: slot %d, no PSRAM for a 16-level page (%u B)", slot,
              static_cast<unsigned>(frameBytes));
      return false;
    }
  }
#endif
  if (cancelled()) return false;

  uint8_t* const live = renderer.getFrameBuffer();
  auto* fcm = renderer.getFontCacheManager();
  const auto started = millis();
#ifdef ENABLE_CHINESE_VERSION
  if (fcm) fcm->consumeMissingChineseCodepoint();
#endif
  memcpy(pageCacheStash_[slot].get(), live, bytes);
  struct RestoreFrame {
    GfxRenderer& renderer;
    uint8_t* live;
    const uint8_t* stash;
    size_t bytes;
    GfxRenderer::RenderMode mode;
    ~RestoreFrame() {
      renderer.setRenderMode(mode);
      memcpy(live, stash, bytes);
      if (auto* cache = renderer.getFontCacheManager()) cache->clearCache();
    }
  } restore{renderer, live, pageCacheStash_[slot].get(), bytes, renderer.getRenderMode()};
  if (fcm) {
    fcm->clearCache();
    fcm->resetStats();
  }

  // Load glyphs on demand: a whole-page prewarm cannot be interrupted. Check
  // between elements instead; an individual SD read/glyph render must finish.
  const auto renderPlane = [&](const GfxRenderer::RenderMode mode, uint8_t* target) {
    if (cancelled()) return false;
    renderer.setRenderMode(mode);
    // clearScreen() reaches the HAL on Read Pico; this is scratch only.
    memset(live, mode == GfxRenderer::BW ? 0xFF : 0x00, bytes);
    GfxRenderer::SyntheticBoldScope syntheticBold(renderer, key.fakeBold, /*allText=*/true);
    GfxRenderer::TextWeightScope textWeight(renderer, readerTextWeightCurve(key.textWeight),
                                            readerTextWeightSpread(key.textWeight));
    for (const auto& element : page->elements) {
      if (cancelled()) return false;
      element->render(renderer, key.spec.fontId, key.left, key.top, vertical, contentWidth, cellWidth);
    }
    // Match foreground ordering: all text first, then the guide lines.
    for (const auto& element : page->elements) {
      if (cancelled()) return false;
      if (!key.guideLine || element->getTag() != TAG_PageLine) continue;
      const auto& line = static_cast<const PageLine&>(*element);
      if (line.getBlock()->isEmpty()) continue;
      const int lineHeight = renderer.getLineHeight(key.spec.fontId, key.spec.lineCompression) +
                             line.getBlock()->getRubyShift(renderer.getFontAscenderSize(key.spec.fontId));
      if (vertical) {
        const int guideX = key.left + contentWidth - line.yPos - lineHeight - key.guideOffset - 1;
        const int contentBottom = renderer.getScreenHeight() - key.bottom;
        if (guideX >= key.left && guideX < renderer.getScreenWidth() - key.right) {
          const auto pattern = readingGuideLine::patternFor(key.guideStyle);
          if (pattern.gapLength == 0) {
            renderer.drawLine(guideX, key.top, guideX, contentBottom - 1, true);
          } else {
            for (int y = key.top; y < contentBottom; y += pattern.dashLength + pattern.gapLength) {
              renderer.drawLine(guideX, y, guideX, std::min(y + pattern.dashLength - 1, contentBottom - 1), true);
            }
          }
        }
        continue;
      }
      const int guideY = key.top + line.yPos + lineHeight + key.guideOffset;
      if (readingGuideLine::fitsVertically(key.guideStyle, guideY, key.top, renderer.getScreenHeight() - key.bottom)) {
        readingGuideLine::draw(renderer, key.left, guideY, renderer.getScreenWidth() - key.right - 1, key.guideStyle);
      }
    }
    if (cancelled()) return false;
    memcpy(target, live, bytes);
    return !cancelled();
  };

#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
  if (native16) {
    // One pass into the PSRAM 4bpp frame; the B/W proxy lands in the scratch framebuffer.
    pageCacheIs16_[slot] = false;
    if (!renderer.beginGrayscale16Offscreen(pageCache16_[slot].get())) return false;
    struct EndOffscreen {
      GfxRenderer& renderer;
      ~EndOffscreen() { renderer.endGrayscale16Offscreen(); }
    } endOffscreen{renderer};
    {
      GfxRenderer::SyntheticBoldScope syntheticBold(renderer, key.fakeBold, /*allText=*/true);
      GfxRenderer::TextWeightScope textWeight(renderer, readerTextWeightCurve(key.textWeight),
                                              readerTextWeightSpread(key.textWeight));
      for (const auto& element : page->elements) {
        if (cancelled()) return false;
        element->render(renderer, key.spec.fontId, key.left, key.top, vertical, contentWidth, cellWidth);
      }
    }
    // Rendered: keep it even if input arrived meanwhile. That input is usually the turn
    // to this very page; on a comic the element above was a ~2 s JPEG decode, and
    // throwing it away made the turn decode it all over again in the foreground.
    for (const auto& element : page->elements) {
      if (!key.guideLine || element->getTag() != TAG_PageLine) continue;
      const auto& line = static_cast<const PageLine&>(*element);
      if (line.getBlock()->isEmpty()) continue;
      const int lineHeight = renderer.getLineHeight(key.spec.fontId, key.spec.lineCompression) +
                             line.getBlock()->getRubyShift(renderer.getFontAscenderSize(key.spec.fontId));
      if (vertical) {
        const int guideX = key.left + contentWidth - line.yPos - lineHeight - key.guideOffset - 1;
        const int contentBottom = renderer.getScreenHeight() - key.bottom;
        if (guideX >= key.left && guideX < renderer.getScreenWidth() - key.right) {
          const auto pattern = readingGuideLine::patternFor(key.guideStyle);
          if (pattern.gapLength == 0) {
            renderer.drawLine(guideX, key.top, guideX, contentBottom - 1, true);
          } else {
            for (int y = key.top; y < contentBottom; y += pattern.dashLength + pattern.gapLength) {
              renderer.drawLine(guideX, y, guideX, std::min(y + pattern.dashLength - 1, contentBottom - 1), true);
            }
          }
        }
        continue;
      }
      const int guideY = key.top + line.yPos + lineHeight + key.guideOffset;
      if (readingGuideLine::fitsVertically(key.guideStyle, guideY, key.top, renderer.getScreenHeight() - key.bottom)) {
        readingGuideLine::draw(renderer, key.left, guideY, renderer.getScreenWidth() - key.right - 1, key.guideStyle);
      }
    }
    memcpy(pageCacheBase_[slot].get(), live, bytes);
    pageCacheIs16_[slot] = true;
  } else
#endif
      if (!renderPlane(GfxRenderer::BW, pageCacheBase_[slot].get()) ||
          !renderPlane(GfxRenderer::GRAYSCALE_LSB, pageCacheLsb_[slot].get()) ||
          !renderPlane(GfxRenderer::GRAYSCALE_MSB, pageCacheMsb_[slot].get()) || cancelled()) {
    return false;
  } else {
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
    pageCacheIs16_[slot] = false;
#endif
  }
#ifdef ENABLE_CHINESE_VERSION
  pageCacheMissingCodepoint_[slot] = fcm ? fcm->consumeMissingChineseCodepoint() : 0;
#endif
  pageCache_[slot].state = ReaderPageCache::State::Ready;
  retainPage(page);
  LOG_DBG("ERS", "Page cache: slot %d, page %d ready in %lums", slot, key.page, millis() - started);
  return true;
}
#endif

void EpubReaderActivity::renderContents(std::unique_ptr<Page> page, const int orientedMarginTop,
                                        const int orientedMarginRight, const int orientedMarginBottom,
                                        const int orientedMarginLeft) {
  const auto t0 = millis();
  const int fontId = SETTINGS.getReaderFontId();
#ifdef SAMOS_PRODUCT
  const bool vertical = readerVertical();
#else
  constexpr bool vertical = false;
#endif
  const int contentWidth = renderer.getScreenWidth() - orientedMarginLeft - orientedMarginRight;
  const int cellWidth = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
  const auto renderPage = [&] {
    GfxRenderer::SyntheticBoldScope syntheticBold(renderer, SETTINGS.fakeBold, /*allText=*/true);
    GfxRenderer::TextWeightScope textWeight(renderer, readerTextWeightCurve(readerTextWeight()),
                                            readerTextWeightSpread(readerTextWeight()));
    page->render(renderer, fontId, orientedMarginLeft, orientedMarginTop, vertical, contentWidth, cellWidth);
  };

  struct PxcSlotGuard {
    ~PxcSlotGuard() { ImageBlock::releaseRenderCache(); }
  } pxcSlotGuard;

  auto* fcm = renderer.getFontCacheManager();
  const bool pageHasImages = page->hasImages();
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
  // JPEGs on a 16-level page decode straight into the native frame, so the dithered
  // .pxc cache this predecode builds would be thrown away (it doubled the decode time).
  // nativeGray16Page only exists on Read Pico (16-level panel); Metalio is 4-level.
  const bool nativeGrayImages = pageHasImages && nativeGray16Page(*page);
#else
  constexpr bool nativeGrayImages = false;
#endif
  const bool pageHasImagesNeedingDecode = pageHasImages && !nativeGrayImages && page->hasImagesNeedingDecode();
  if (pageHasImagesNeedingDecode) {
    // Lend the fixed framebuffer to the large JPEG/PNG decoder while it streams
    // the cold image into .pxc. Formal rendering happens after the loan ends.
    fcm->clearCache();
    fcm->releaseSdFontCaches();
    {
      GfxRenderer::FrameBufferLoan loan(renderer);
      page->extractImagesNeedingDecode();
      page->cacheImagesNeedingDecode(renderer, orientedMarginLeft, orientedMarginTop, vertical, contentWidth);
    }
    ImageBlock::releaseRenderCache();
    renderer.clearScreen();
  }
  if (pageHasImages) {
    LOG_DBG("ERS", "Image predecode=%lums cold=%u", millis() - t0, static_cast<unsigned>(pageHasImagesNeedingDecode));
  }

#ifdef ENABLE_CHINESE_VERSION
  fcm->consumeMissingChineseCodepoint();
#endif
  struct RawFontCacheGuard {
    FontCacheManager* manager = nullptr;
    ~RawFontCacheGuard() {
      if (manager) manager->clearCache();
    }
  } rawFontCacheGuard;
#if SAM_READER_PAGE_CACHE
  const auto key = pageCacheKey(section ? section->currentPage : -1, orientedMarginTop, orientedMarginRight,
                                orientedMarginBottom, orientedMarginLeft);
  // Either slot may hold this page: slot 0 was built for it as a forward turn, slot 1
  // as a backward one. Whichever matched is recorded, because the three plane copies
  // below must read that slot and not assume one of them.
  bool pageCacheHit = false;
  if (pageCacheEligible()) {
    for (int slot = 0; slot < kPageCacheSlots; ++slot) {
      if (pageCache_[slot].ready(key)) {
        pageCacheLiveSlot_ = slot;
        pageCacheHit = true;
        break;
      }
    }
  }
  ++renderEpoch_;
  renderedPageKey_ = key;
  renderedPageKey_.renderEpoch = renderEpoch_;
#else
  [[maybe_unused]] constexpr bool pageCacheHit = false;
#endif
  std::optional<FontCacheManager::PrewarmScope> prewarmScope;
  // A hit copies finished pixels; it does not need reader glyphs or a scan pass.
  if (!pageCacheHit && fcm->needsPrewarmScan(fontId)) {
    prewarmScope.emplace(*fcm);
    // Scan pass records the page text only (status bar glyphs are flash-resident
    // UI fonts and would otherwise shadow the reader font in the prewarm).
    renderPage();
    prewarmScope->endScanAndPrewarm();
  } else if (!pageCacheHit) {
    fcm->clearCache();
    fcm->resetStats();
    rawFontCacheGuard.manager = fcm;
  }
  const auto tPrewarm = millis();

  const bool manualRefreshPending = forcedRefreshPending;
  forcedRefreshPending = false;
  const bool cleanImageBasePending = manualRefreshPending || pagesUntilFullRefresh <= 1;
  // Night mode renders crisp B/W; the SDK disables every grayscale display path.
  const bool grayscaleEnabled = !renderer.isInverted();
  const bool needsTextGrayscale = grayscaleEnabled && SETTINGS.textAntiAliasing;
  // Images write the BW buffer directly; keep them, backgrounds and faux bold on the existing path.
#ifndef SAMOS_LEGACY_PRODUCT
  const bool use16LevelText = needsTextGrayscale && !pageHasImages && renderer.getGrayscaleLevels() == 16 &&
                              sdFontSystem.readerFaceIsFourBit() && !SETTINGS.readingBackgroundEnabled &&
                              SETTINGS.fakeBold == 0;
#else
  // SamOS: every text face (2-bit downloaded fonts too) and synthetic bold draw straight
  // into the 16-level frame, and JPEG illustrations decode into it, so anti-aliased pages
  // take the single-render path.
  const bool use16LevelText = needsTextGrayscale && (!pageHasImages || page->imagesAreAllJpeg()) &&
                              renderer.getGrayscaleLevels() == 16 && !SETTINGS.readingBackgroundEnabled;
#endif
#if FREEINK_DEVICE_EEGO_A4
  // A4 single-refresh design: displayGrayBuffer() replaces the B/W base on the
  // panel, so whatever the gray pass draws IS the final frame. With text AA
  // off, the gray pass would render only the page's images (see
  // renderGrayscalePass) and wipe the text the base frame just showed —
  // reported as "image pages show only the image, no text". When there is no
  // AA to render, skip the grayscale pipeline entirely: image pages fall back
  // to the plain B/W frame, which keeps text and image together.
  const bool needsAnyGrayscale = grayscaleEnabled && SETTINGS.textAntiAliasing;
#else
  const bool needsAnyGrayscale = grayscaleEnabled && (SETTINGS.textAntiAliasing || pageHasImages);
#endif
  const bool absoluteImageGrayscale = grayscaleEnabled && pageHasImages && !gpio.deviceIsX3() &&
                                      display.getController() == HalDisplay::Controller::UC8279 &&
                                      renderer.grayscaleCapabilities(HalDisplay::GrayscaleMode::Absolute).supported();
  const auto grayscale = renderer.grayscaleCapabilities(absoluteImageGrayscale ? HalDisplay::GrayscaleMode::Absolute
                                                                               : HalDisplay::GrayscaleMode::Overlay);
  const bool tiledGrayscale = needsAnyGrayscale && grayscale.stripUploads;
  // Combined text AA: defer the B/W base activation so
  // the gray planes join it in a single waveform. Displaying the base
  // separately makes the gray pass re-drive the whole text body — a visible
  // flash on every AA page.
  const bool combinedGrayscaleBase =
#if FREEINK_DEVICE_READPICO
      // Read Pico has no strip uploads (whole-plane grayscale) but its panel CAN join
      // the base and the grey planes into a single waveform, so it must not be gated
      // behind tiledGrayscale. This is what removes the extra full panel refresh per
      // anti-aliased page: the base is stashed and displayGrayBuffer() presents both.
      //
      // Image pages are included here, unlike the shared branch below. Its
      // !pageHasImages exists because a strip-upload driver has to re-send the
      // affected strip to build the base; this whole-plane path stashes the entire
      // framebuffer, illustration and all, so displayGrayBuffer() composes the page
      // from it either way and the panel is still driven exactly once.
      needsAnyGrayscale && !SETTINGS.readingBackgroundEnabled && renderer.supportsTextOnlyCombinedBase();
#else
      tiledGrayscale && !pageHasImages && !SETTINGS.readingBackgroundEnabled && renderer.supportsTextOnlyCombinedBase();
#endif
#if FREEINK_DEVICE_EEGO_A4
  const bool overlapRefresh =
      tiledGrayscale && renderer.supportsAsyncRefresh() && !pageHasImages && !needsTextGrayscale;
#else
  const bool overlapRefresh = tiledGrayscale && renderer.supportsAsyncRefresh() && !pageHasImages;
#endif
  const auto drawGuideLines = [&] {
    if (!SETTINGS.readingGuideLineEnabled) return;
    const int x1 = orientedMarginLeft;
    const int x2 = renderer.getScreenWidth() - orientedMarginRight - 1;
    const int contentBottom = renderer.getScreenHeight() - orientedMarginBottom;
    const int baseLineHeight = renderer.getLineHeight(fontId, SETTINGS.getReaderLineCompression());
    const int ascender = renderer.getFontAscenderSize(fontId);
    for (const auto& element : page->elements) {
      if (element->getTag() != TAG_PageLine) continue;
      const auto& line = static_cast<const PageLine&>(*element);
      if (line.getBlock()->isEmpty()) continue;
      const int lineHeight = baseLineHeight + line.getBlock()->getRubyShift(ascender);
      if (vertical) {
        // Guide line on the left of each column, running top-to-bottom.
        const int guideX = orientedMarginLeft + contentWidth - line.yPos - lineHeight -
                           SETTINGS.readingGuideLineOffset - 1;
        if (guideX < x1 || guideX > x2) continue;
        const auto pattern = readingGuideLine::patternFor(SETTINGS.readingGuideLineStyle);
        if (pattern.gapLength == 0) {
          renderer.drawLine(guideX, orientedMarginTop, guideX, contentBottom - 1, true);
        } else {
          for (int y = orientedMarginTop; y < contentBottom; y += pattern.dashLength + pattern.gapLength) {
            renderer.drawLine(guideX, y, guideX, std::min(y + pattern.dashLength - 1, contentBottom - 1), true);
          }
        }
        continue;
      }
      const int guideY = orientedMarginTop + line.yPos + lineHeight + SETTINGS.readingGuideLineOffset;
      if (readingGuideLine::fitsVertically(SETTINGS.readingGuideLineStyle, guideY, orientedMarginTop, contentBottom)) {
        readingGuideLine::draw(renderer, x1, guideY, x2, SETTINGS.readingGuideLineStyle);
      }
    }
  };
  const auto renderPageWithGuideLines = [&] {
    renderPage();
    drawGuideLines();
  };
  auto renderGrayscalePass = [&]() {
    if (absoluteImageGrayscale || needsTextGrayscale) {
      renderPageWithGuideLines();
    } else {
      page->renderImages(renderer, fontId, orientedMarginLeft, orientedMarginTop, vertical, contentWidth);
    }
    if (absoluteImageGrayscale) renderStatusBar();
#if FREEINK_DEVICE_EEGO_A4
    // A4: include the status bar in the gray pass so the final anti-aliased
    // frame keeps the bottom UI. Without this the gray pass only re-renders
    // the body and wipes the status bar that the earlier BW frame drew.
    // (Other devices keep the upstream gray-pass contents.)
    renderStatusBar();
#endif
  };

  if (SETTINGS.readingBackgroundEnabled && !readingBackground::load(renderer)) renderer.clearScreen();
  unsigned long cacheBaseMs = 0;
#if SAM_READER_PAGE_CACHE
  if (use16LevelText) {
    // The 16-level pass below clears the frame and renders (or copies from the cache)
    // the page, writing the B/W proxy as it goes, so a B/W render here is thrown away.
  } else if (pageCacheHit) {
    const auto tBase = millis();
    // The cache is the finished page, cleared margins and all, so no clearScreen
    // is needed on this path.
    memcpy(renderer.getFrameBuffer(), pageCacheBase_[pageCacheLiveSlot_].get(), renderer.getBufferSize());
    cacheBaseMs = millis() - tBase;
  } else
#endif
  {
    renderPageWithGuideLines();
  }
#ifdef ENABLE_CHINESE_VERSION
#if SAM_READER_PAGE_CACHE
  const uint32_t missingCodepoint =
      pageCacheHit ? pageCacheMissingCodepoint_[pageCacheLiveSlot_] : fcm->consumeMissingChineseCodepoint();
#else
  const uint32_t missingCodepoint = fcm->consumeMissingChineseCodepoint();
#endif
  if (missingCodepoint != 0 && !FontDownloadActivity::wasChineseFontPromptShownThisBoot()) {
    uint32_t expected = 0;
    pendingMissingChineseCodepoint_.compare_exchange_strong(expected, missingCodepoint, std::memory_order_relaxed);
  }
#endif
  renderStatusBar();
  const auto tBwRender = millis();

  if (absoluteImageGrayscale) {
    const auto baseMode = cleanImageBasePending ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH;
    if (!renderer.displayGrayscaleBase(HalDisplay::GrayscaleMode::Absolute, baseMode)) {
      LOG_ERR("ERS", "Could not start absolute image page; displaying B/W");
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
      return;
    }
    LOG_DBG("ERS", "UC8279 image page: absolute quality waveform");
    pagesUntilFullRefresh = 1;
  } else if (use16LevelText) {
    // 16 级文字：下面那一趟 commitGrayscale16() 自己把整帧推给面板，所以这里**不**推底图。
    // 多推一次会变成两次面板驱动（更闪、更慢），而 16 级用的本身就是整屏波形，残影照清。
    // / 16-level text: the single commitGrayscale16() below drives the panel with the whole
    // frame, so the base is deliberately NOT pushed here. Pushing it would drive the panel
    // twice (more flash, more time), and the 16-level waveform is a full-screen one anyway,
    // so ghosting is still cleared.
  } else if (combinedGrayscaleBase) {
    ReaderUtils::displayBaseWithRefreshCycle(renderer, pagesUntilFullRefresh, manualRefreshPending);
  } else if (pageHasImages) {
    // Image pages use one base refresh before the grayscale pass. FAST leaves
    // the panel receptive to the gray waveform; pending cleanup still honors
    // the scheduled/manual HALF refresh.
    if (renderer.supportsContinuousImageReading()) {
      renderer.displayBuffer(ReaderUtils::consumeRefreshMode(pagesUntilFullRefresh),
                             DisplayRefreshContext::ImageReading);
    } else {
      renderer.displayBuffer(cleanImageBasePending ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH,
                             DisplayRefreshContext::ImageReading);
      pagesUntilFullRefresh = 1;
    }
  } else {
#if FREEINK_DEVICE_EEGO_A4
    if (needsTextGrayscale) {
      const auto mode = ReaderUtils::consumeRefreshMode(pagesUntilFullRefresh);
      if (mode == HalDisplay::HALF_REFRESH) renderer.displayGrayscaleBase(mode);
    } else {
      ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, overlapRefresh);
    }
#else
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, overlapRefresh);
#endif
  }
  const auto tDisplay = millis();

  if (use16LevelText) {
    // Native begin clears the frame, so render the complete page again.
    const auto t16Begin = millis();
    if (renderer.beginGrayscale16()) {
      const auto t16Cleared = millis();
#if FREEINK_DEVICE_READPICO && defined(SAMOS_LEGACY_PRODUCT)
      if (pageCacheHit && pageCacheIs16_[pageCacheLiveSlot_] && pageCache16_[pageCacheLiveSlot_]) {
        memcpy(renderer.grayscale16Frame(), pageCache16_[pageCacheLiveSlot_].get(), renderer.grayscale16FrameBytes());
        memcpy(renderer.getFrameBuffer(), pageCacheBase_[pageCacheLiveSlot_].get(), renderer.getBufferSize());
        LOG_DBG("ERS", "Page render: 16-level page-cache hit");
      } else
#endif
      {
        renderPageWithGuideLines();
      }
      const auto t16Page = millis();
      renderStatusBar();
      LOG_DBG("ERS", "16-level timing: before=%lums begin=%lums page=%lums status=%lums", t16Begin - t0,
              t16Cleared - t16Begin, t16Page - t16Cleared, millis() - t16Page);
      if (activityManager.isSwitchPending()) {
        renderer.cancelGrayscale16();
        return;
      }
#if defined(SAMOS_LEGACY_PRODUCT) && !defined(SIMULATOR)
      // Ordinary turns use the held-diagonal text-turn table (unchanged pixels are not
      // driven, so no flash); the page the refresh cycle marks as due cleans with GC16.
      // (The simulator's HAL comes from an external package without this switch.)
      const auto refresh = ReaderUtils::consumeRefreshMode(pagesUntilFullRefresh);
      display.setNextGray16Profile(refresh == HalDisplay::FAST_REFRESH ? 1 : 2);
#endif
      if (renderer.commitGrayscale16()) {
        const auto tEnd = millis();
        LOG_DBG("ERS", "Page render: 16-level text total=%lums", tEnd - t0);
#if !defined(SAMOS_LEGACY_PRODUCT) || defined(SIMULATOR)
        pagesUntilFullRefresh = 1;
#endif
        return;
      }
      LOG_ERR("ERS", "16-level text commit failed; displaying B/W");
    } else {
      LOG_ERR("ERS", "Could not start the 16-level text pass; displaying B/W");
    }
    renderer.cancelGrayscale16();
    renderer.setRenderMode(GfxRenderer::BW);
    renderer.clearScreen();
    renderPageWithGuideLines();
    renderStatusBar();
    renderer.displayBuffer(HalDisplay::FULL_REFRESH);
    pagesUntilFullRefresh = 1;
    return;
  } else if (tiledGrayscale) {
    constexpr int STRIP_ROWS = 80;
    const int gh = renderer.getDisplayHeight();
    const int gwBytes = renderer.getDisplayWidthBytes();
    const size_t planeBytes = static_cast<size_t>(gwBytes) * gh;
    const auto abandonGrayscale = [&] {
      renderer.setRenderMode(GfxRenderer::BW);
      if (combinedGrayscaleBase)
        renderer.cancelGrayscale();
      else
        renderer.cleanupGrayscaleWithFrameBuffer();
    };

    auto renderPlaneToBuffer = [&](const bool lsbPlane, uint8_t* buf) {
      renderer.setRenderMode(lsbPlane ? GfxRenderer::GRAYSCALE_LSB : GfxRenderer::GRAYSCALE_MSB);
      for (int y = 0; y < gh; y += STRIP_ROWS) {
        const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
        renderer.beginStripTarget(buf + static_cast<size_t>(y) * gwBytes, y, rows);
        renderer.clearScreen(0x00);
        renderGrayscalePass();
        renderer.endStripTarget();
      }
    };

    constexpr size_t PLANE_BUF_HEADROOM = 60000;
    constexpr size_t PLANE_BUF_MAX_ALLOC_RESERVE = 16 * 1024;
    const auto planeBufFits = [planeBytes] {
      return memory::hasAllocationHeadroom(ESP.getFreeHeap(), ESP.getMaxAllocHeap(), planeBytes, planeBytes,
                                           PLANE_BUF_HEADROOM, PLANE_BUF_MAX_ALLOC_RESERVE);
    };
    const auto allocatePlane = [&] {
      if (planeBufFits()) {
        auto buffer = memory::makeInternalByteBufferNoThrow(planeBytes);
        if (buffer) return buffer;
      }
      if (memory::psramHasHeadroom(planeBytes, planeBytes, PLANE_BUF_MAX_ALLOC_RESERVE)) {
        auto buffer = memory::makePsramByteBufferNoThrow(planeBytes);
        if (buffer) return buffer;
      }
      return memory::ByteBuffer{};
    };
    auto lsbPlaneBuf = overlapRefresh && !pageCacheHit ? allocatePlane() : memory::ByteBuffer{};
    auto msbPlaneBuf = lsbPlaneBuf ? allocatePlane() : memory::ByteBuffer{};

#if SAM_READER_PAGE_CACHE
    if (pageCacheHit) {
      // SamOS/Metalio tiled hit: both gray planes were rendered at idle.
      // Writing them as strips is the same SPI traffic as the buffered path
      // below; what disappears is the two foreground plane renders (and the
      // plane-buffer allocations). The base was already copied from cache
      // and pushed/deferred above, so refresh mode and cadence are exactly
      // the ordinary turn's: the FAST combined-AA waveform normally, the
      // scheduled HALF clean when due. No extra panel drive is added.
      renderer.waitRefreshComplete();
      if (activityManager.isSwitchPending()) {
        abandonGrayscale();
        return;
      }
      renderer.writeGrayscalePlaneStrip(true, pageCacheLsb_[pageCacheLiveSlot_].get(), 0, gh);
      renderer.writeGrayscalePlaneStrip(false, pageCacheMsb_[pageCacheLiveSlot_].get(), 0, gh);
      const auto tGrayWrite = millis();
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();
      renderer.cleanupGrayscaleWithFrameBuffer();
      LOG_DBG("ERS",
              "Page render (tiled page-cache hit): prewarm=%lums bw_copy=%lums display=%lums gray_write=%lums "
              "gray_display=%lums cleanup=%lums total=%lums",
              tPrewarm - t0, cacheBaseMs, tDisplay - tBwRender, tGrayWrite - tDisplay, tGrayDisplay - tGrayWrite,
              millis() - tGrayDisplay, millis() - t0);
    } else
#endif
    if (lsbPlaneBuf) {
      renderPlaneToBuffer(true, lsbPlaneBuf.get());
      if (msbPlaneBuf) renderPlaneToBuffer(false, msbPlaneBuf.get());
      const auto tGrayRender = millis();

      renderer.waitRefreshComplete();
      const auto tWait = millis();

      // Abort before expensive grayscale display if a push/pop is pending
      if (activityManager.isSwitchPending()) {
        abandonGrayscale();
        return;
      }

      renderer.writeGrayscalePlaneStrip(true, lsbPlaneBuf.get(), 0, gh);
      if (msbPlaneBuf) {
        renderer.writeGrayscalePlaneStrip(false, msbPlaneBuf.get(), 0, gh);
      } else {
        renderPlaneToBuffer(false, lsbPlaneBuf.get());
        renderer.writeGrayscalePlaneStrip(false, lsbPlaneBuf.get(), 0, gh);
      }
      const auto tGrayWrite = millis();

      renderer.setRenderMode(GfxRenderer::BW);
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();

      renderer.cleanupGrayscaleWithFrameBuffer();
      const auto tEnd = millis();

      LOG_DBG("ERS",
              "Page render (tiled async): prewarm=%lums bw_render=%lums display=%lums gray_render=%lums "
              "wait=%lums gray_write=%lums gray_display=%lums cleanup=%lums total=%lums (planes buffered: %d)",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayRender - tDisplay, tWait - tGrayRender,
              tGrayWrite - tWait, tGrayDisplay - tGrayWrite, tEnd - tGrayDisplay, tEnd - t0, msbPlaneBuf ? 2 : 1);
    } else {
      auto scratch = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(gwBytes) * STRIP_ROWS);
      renderer.waitRefreshComplete();
      if (!scratch) {
        LOG_ERR("ERS", "OOM: grayscale strip scratch (%d bytes); skipping AA this page", gwBytes * STRIP_ROWS);
        if (overlapRefresh || combinedGrayscaleBase) {
          // The BW refresh ran the shadow-free async path, so controller RAM's
          // differential baseline was never rebuilt. Even with AA skipped it must
          // be re-synced from the intact BW framebuffer, or the next differential
          // update diffs against stale contents. On the combined-base path the
          // base activation is still deferred; this cleanup commits it so the
          // page reaches the panel even without its grays.
          if (combinedGrayscaleBase && activityManager.isSwitchPending()) {
            abandonGrayscale();
          } else {
            renderer.cleanupGrayscaleWithFrameBuffer();
          }
        }
      } else {
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          if (activityManager.isSwitchPending()) {
            abandonGrayscale();
            return;
          }
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          renderGrayscalePass();
          renderer.endStripTarget();
          renderer.writeGrayscalePlaneStrip(true, scratch.get(), y, rows);
        }
        const auto tGrayLsb = millis();

        renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
        for (int y = 0; y < gh; y += STRIP_ROWS) {
          if (activityManager.isSwitchPending()) {
            abandonGrayscale();
            return;
          }
          const int rows = (gh - y < STRIP_ROWS) ? (gh - y) : STRIP_ROWS;
          renderer.beginStripTarget(scratch.get(), y, rows);
          renderer.clearScreen(0x00);
          renderGrayscalePass();
          renderer.endStripTarget();
          renderer.writeGrayscalePlaneStrip(false, scratch.get(), y, rows);
        }
        const auto tGrayMsb = millis();

        if (combinedGrayscaleBase && activityManager.isSwitchPending()) {
          abandonGrayscale();
          return;
        }
        renderer.setRenderMode(GfxRenderer::BW);
        renderer.displayGrayBuffer();
        const auto tGrayDisplay = millis();

        renderer.cleanupGrayscaleWithFrameBuffer();
        const auto tCleanup = millis();

        const auto tEnd = millis();
        LOG_DBG("ERS",
                "Page render (tiled): prewarm=%lums bw_render=%lums display=%lums gray_lsb=%lums "
                "gray_msb=%lums gray_display=%lums cleanup=%lums total=%lums",
                tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tGrayLsb - tDisplay, tGrayMsb - tGrayLsb,
                tGrayDisplay - tGrayMsb, tCleanup - tGrayDisplay, tEnd - t0);
      }
    }
  } else {
    if (needsAnyGrayscale) {
      if (!renderer.storeBwBuffer()) {
        LOG_ERR("ERS", "Failed to store BW buffer for grayscale render; skipping grayscale this page");
        if (absoluteImageGrayscale) renderer.setRenderMode(GfxRenderer::BW);
        return;
      }
      const auto tBwStore = millis();

#if SAM_READER_PAGE_CACHE
      if (pageCacheHit) {
        // Both planes were rendered at idle; putting them in place is one copy
        // each instead of a full page render each.
        memcpy(renderer.getFrameBuffer(), pageCacheLsb_[pageCacheLiveSlot_].get(), renderer.getBufferSize());
        renderer.copyGrayscaleLsbBuffers();
      } else
#endif
      {
        renderer.clearScreen(absoluteImageGrayscale ? 0xFF : 0x00);
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
        renderGrayscalePass();
        renderer.copyGrayscaleLsbBuffers();
      }
      const auto tGrayLsb = millis();

      // Abort early if a push/pop is pending (e.g. user opened menu)
      if (activityManager.isSwitchPending()) {
        renderer.setRenderMode(GfxRenderer::BW);
        // A combined base was only stashed, so it has to be flushed, not restored.
        if (combinedGrayscaleBase)
          renderer.cancelGrayscale();
        else
          renderer.restoreBwBuffer();
        return;
      }

#if SAM_READER_PAGE_CACHE
      if (pageCacheHit) {
        memcpy(renderer.getFrameBuffer(), pageCacheMsb_[pageCacheLiveSlot_].get(), renderer.getBufferSize());
        renderer.copyGrayscaleMsbBuffers();
      } else
#endif
      {
        renderer.clearScreen(absoluteImageGrayscale ? 0xFF : 0x00);
        renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
        renderGrayscalePass();
        renderer.copyGrayscaleMsbBuffers();
      }
      const auto tGrayMsb = millis();

      // Abort before the expensive grayscale display if a push/pop is pending
      if (activityManager.isSwitchPending()) {
        renderer.setRenderMode(GfxRenderer::BW);
        // A combined base was only stashed, so it has to be flushed, not restored.
        if (combinedGrayscaleBase)
          renderer.cancelGrayscale();
        else
          renderer.restoreBwBuffer();
        return;
      }
      renderer.displayGrayBuffer();
      const auto tGrayDisplay = millis();
      renderer.setRenderMode(GfxRenderer::BW);
      renderer.restoreBwBuffer();
      const auto tBwRestore = millis();

      const auto tEnd = millis();
      if (pageCacheHit) {
        LOG_DBG("ERS", "Page render: page-cache hit (base_copy=%lums)", cacheBaseMs);
      }
      LOG_DBG("ERS",
              "Page render: prewarm=%lums bw_render=%lums display=%lums bw_store=%lums "
              "gray_lsb=%lums gray_msb=%lums gray_display=%lums bw_restore=%lums total=%lums",
              tPrewarm - t0, tBwRender - tPrewarm, tDisplay - tBwRender, tBwStore - tDisplay, tGrayLsb - tBwStore,
              tGrayMsb - tGrayLsb, tGrayDisplay - tGrayMsb, tBwRestore - tGrayDisplay, tEnd - t0);
    } else {
      const auto tEnd = millis();
      LOG_DBG("ERS", "Page render: prewarm=%lums bw_render=%lums display=%lums total=%lums", tPrewarm - t0,
              tBwRender - tPrewarm, tDisplay - tBwRender, tEnd - t0);
    }
  }
}

void EpubReaderActivity::renderStatusBar() const {
  const int currentPage = section ? section->currentPage + 1 : 1;
  const float pageCount = section ? section->estimatedTotalPages() : 1;
  const float sectionChapterProg = (pageCount > 0) ? (static_cast<float>(currentPage) / pageCount) : 0;
  const float bookProgress = epub ? (epub->calculateProgress(currentSpineIndex, sectionChapterProg) * 100) : 0;

  std::string title;
  int textYOffset = 0;
  const auto sb = SETTINGS.statusBarSpec();

  if (automaticPageTurnActive) {
    title = tr(STR_AUTO_TURN_ENABLED) + std::to_string(60 * 1000 / pageTurnDuration);
    const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
    if (statusBarHeight == 0 || statusBarHeight == UITheme::getInstance().getProgressBarHeight()) {
      textYOffset += UITheme::getInstance().getMetrics().statusBarVerticalMargin;
    }
  } else if (sb.titleMode == CrossPointSettings::STATUS_BAR_TITLE::CHAPTER_TITLE) {
    title = tr(STR_UNNAMED);
    if (epub) {
      const int tocIndex = currentTocIndex();
      if (tocIndex != -1) {
        const auto tocItem = epub->getTocItem(tocIndex);
        title = tocItem.title;
#ifdef SAMOS_PRODUCT
        // v3.3: the bottom-bar chapter title follows the reader
        // Simplified/Traditional display switch, like the body text.
        title = sam::convertForDisplay(std::move(title), SETTINGS.samZhConvertMode);
#endif
      }
    }
  } else if (sb.titleMode == CrossPointSettings::STATUS_BAR_TITLE::BOOK_TITLE) {
    title = epub ? epub->getTitle() : "";
  }

  // paddingBottom lifts the whole bar (text, battery, clock, progress
  // bar) off the bottom edge; renderBook() reserves the same lift.
  GUI.drawStatusBar(renderer, bookProgress, currentPage, pageCount, title, readerStatusBarLiftPx(renderer),
                    textYOffset, true,
                    currentPageBookmarked, section ? section->isBuilding() : false);
}

// ---------------------------------------------------------------------------
// Toolbar reader menu
// ---------------------------------------------------------------------------

namespace {
// Text panel rows. SamOS adds stroke weight beside the size and anti-aliasing
// at the end: readers look for them next to the font, not three levels down in Settings.
constexpr int kTextRowFont = 0;
constexpr int kTextRowSize = 1;
#ifdef SAMOS_LEGACY_PRODUCT
constexpr int kTextRowWeight = 2;
constexpr int kTextRowFirstLayout = 3;
#else
constexpr int kTextRowFirstLayout = 2;
#endif
constexpr int kTextRowSpacing = kTextRowFirstLayout;
constexpr int kTextRowAlignment = kTextRowFirstLayout + 1;
constexpr int kTextRowIndent = kTextRowFirstLayout + 2;
constexpr StrId kTextRowNames[] = {StrId::STR_FONT,         StrId::STR_FONT_SIZE,
#ifdef SAMOS_LEGACY_PRODUCT
                                   StrId::STR_SAM_WEIGHT,
#endif
                                   StrId::STR_LINE_SPACING, StrId::STR_PARA_ALIGNMENT, StrId::STR_FIRST_LINE_INDENT,
#ifdef SAMOS_PRODUCT
                                   StrId::STR_SAM_READING_DIRECTION,
#endif
#ifdef SAMOS_LEGACY_PRODUCT
                                   StrId::STR_TEXT_AA
#endif
};
#ifdef SAMOS_PRODUCT
constexpr int kTextRowDirection = kTextRowIndent + 1;
constexpr StrId kDirectionIds[] = {StrId::STR_SAM_HORIZONTAL_TEXT, StrId::STR_SAM_VERTICAL_TEXT};
#endif
#ifdef SAMOS_LEGACY_PRODUCT
constexpr int kTextRowAntiAliasing = kTextRowIndent + 1
#ifdef SAMOS_PRODUCT
                                     + 1
#endif
    ;
// Body-text weight (readerTextWeightCurve); the middle step is the font as drawn.
constexpr StrId kWeightIds[] = {StrId::STR_SAM_WEIGHT_THINNEST, StrId::STR_SAM_WEIGHT_THIN,
                                StrId::STR_FAKE_BOLD_STANDARD, StrId::STR_SAM_WEIGHT_BOLD,
                                StrId::STR_SAM_WEIGHT_BOLDEST};
static_assert(std::size(kWeightIds) == CrossPointSettings::SAM_TEXT_WEIGHT_COUNT, "weight labels");
#endif
constexpr StrId kSpacingEditorIds[] = {StrId::STR_SAM_LINE_SPACING_SLIDER,
                                       StrId::STR_SAM_LINE_SPACING_INPUT};
constexpr StrId kAlignIds[] = {StrId::STR_JUSTIFY, StrId::STR_ALIGN_LEFT, StrId::STR_CENTER, StrId::STR_ALIGN_RIGHT,
                               StrId::STR_BOOK_S_STYLE};
constexpr StrId kIndentIds[] = {StrId::STR_FIRST_LINE_INDENT_AUTO, StrId::STR_FIRST_LINE_INDENT_INDENT,
                                StrId::STR_FIRST_LINE_INDENT_NO_INDENT};
constexpr int kTextRowCount = static_cast<int>(std::size(kTextRowNames));
static_assert(std::size(kAlignIds) == CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT, "alignment labels");
}  // namespace

bool EpubReaderActivity::usesToolbarMenu() const {
  // Both board classes drive the same chrome: touch through the FreeInkUI tap
  // targets, buttons through the focused-tool pill and the panel cursor.
  return SETTINGS.readerMenuStyle == CrossPointSettings::READER_MENU_TOOLBAR;
}

int EpubReaderActivity::currentTocIndex() const {
  if (!epub) return -1;
  const auto offset = section ? currentPageVisibleOffset : cachedVisibleTextOffset;
  // Route through the title cache: status-bar paints ask this several times
  // per page, and for TXT each uncached ask re-opens the chapter index.
  statsChapterTitle(currentSpineIndex, offset, nullptr);
  return titleCacheTocIndex_;
}

std::string EpubReaderActivity::statsChapterTitle(const int spineIndex, std::optional<uint32_t> visibleOffset,
                                                   uint8_t* chapterProgress) const {
  if (!epub) return "";
  const bool textBook = Txt::isTxtOrMd(epub->getPath());
  // Single-spine TXT/MD chapters live inside one spine, so the visible
  // offset is part of the key there; chapter-spine TXT resolves by spine
  // alone. EPUB chapters can also share one spine (distinguished only by
  // anchor), so the page within the spine is part of the key too: without
  // it the contents focus froze on the spine's first TOC entry (typically
  // the book title) no matter how far into the spine the reader was.
  const bool offsetKeyed = textBook && epub->getSpineItemsCount() <= 1;
  const uint32_t offsetKey = offsetKeyed && visibleOffset ? *visibleOffset : 0;
  const bool hasOffsetKey = offsetKeyed && visibleOffset.has_value();
  const int pageKey = (section && spineIndex == currentSpineIndex) ? section->currentPage : -1;
  if (titleCacheSpine_ == spineIndex && titleCacheHasOffset_ == hasOffsetKey && titleCacheOffset_ == offsetKey &&
      titleCachePage_ == pageKey && (!chapterProgress || titleCacheHasChapterProgress_)) {
    if (chapterProgress && titleCacheHasChapterProgress_) *chapterProgress = titleCacheChapterProgress_;
    return titleCacheTitle_;
  }
  uint8_t progress = chapterProgress ? *chapterProgress : 0;
  const int tocIndex = getChapterTocIndex(*epub, spineIndex, visibleOffset, chapterProgress ? &progress : nullptr);
  int resolvedTocIndex = tocIndex;

  if (!textBook) {
    // Collect this spine's TOC entries. Normally they are contiguous from
    // the spine's tocIndex; scan forward until a later spine appears
    // (unresolved -1 entries are skipped, not a stop). With no tocIndex,
    // scan the whole TOC once (cached per page afterwards) and also find
    // the nearest preceding entry. getTocItem().spineIndex is used
    // directly: getSpineIndexForTocIndex() maps -1 to 0, which made
    // unresolved entries look like spine-0 chapters here.
    if (titleCandidatesSpine_ != spineIndex) {
      titleCandidates_.clear();
      titleNearestPreceding_ = -1;
      int nearestPrecedingSpine = -1;
      const int tocCount = epub->getTocItemsCount();
      if (tocIndex >= 0) {
        for (int index = tocIndex; index < tocCount; ++index) {
          const auto item = epub->getTocItem(index);
          if (item.spineIndex > spineIndex) break;
          if (item.spineIndex == spineIndex) titleCandidates_.push_back({index, item.anchor});
        }
      } else {
        for (int index = 0; index < tocCount; ++index) {
          const auto item = epub->getTocItem(index);
          if (item.spineIndex == spineIndex) {
            titleCandidates_.push_back({index, item.anchor});
          } else if (item.spineIndex >= 0 && item.spineIndex < spineIndex &&
                     item.spineIndex >= nearestPrecedingSpine) {
            nearestPrecedingSpine = item.spineIndex;
            titleNearestPreceding_ = index;
          }
        }
      }
      titleCandidatesSpine_ = spineIndex;
    }
    const auto& candidates = titleCandidates_;
    const int nearestPreceding = titleNearestPreceding_;

    if (candidates.size() == 1) {
      resolvedTocIndex = candidates[0].first;
    } else if (candidates.size() > 1 && section && spineIndex == currentSpineIndex) {
      // Nearest anchor at or before the current page wins; an entry with
      // no anchor starts at page 0. Ties (several chapters starting on
      // one page) go to the later TOC entry.
      const int builtKey = std::max(static_cast<int>(section->pageCount), static_cast<int>(section->builtPageCount()));
      if (titleAnchorSpine_ != spineIndex || titleAnchorBuilt_ != builtKey) {
        titleAnchorPages_ = section->anchorPages();
        titleAnchorSpine_ = spineIndex;
        titleAnchorBuilt_ = builtKey;
      }
      int bestIndex = -1;
      int bestPage = -1;
      for (const auto& candidate : candidates) {
        int anchorPage = -1;
        if (candidate.second.empty()) {
          anchorPage = 0;
        } else {
          for (const auto& [key, page] : titleAnchorPages_) {
            if (key == candidate.second) {
              anchorPage = page;
              break;
            }
          }
        }
        if (anchorPage >= 0 && anchorPage <= section->currentPage && anchorPage >= bestPage) {
          bestPage = anchorPage;
          bestIndex = candidate.first;
        }
      }
      // Before the first anchored chapter of this spine (front matter):
      // the nearest preceding entry, else this spine's first entry.
      resolvedTocIndex =
          bestIndex >= 0 ? bestIndex : (nearestPreceding >= 0 ? nearestPreceding : candidates[0].first);
    } else if (!candidates.empty()) {
      resolvedTocIndex = candidates[0].first;
    } else if (nearestPreceding >= 0) {
      resolvedTocIndex = nearestPreceding;
    }
  } else if (resolvedTocIndex < 0) {
    // TXT without a usable offset: nearest preceding TOC entry.
    int nearestSpineIndex = -1;
    for (int index = 0; index < epub->getTocItemsCount(); ++index) {
      const int tocSpineIndex = epub->getTocItem(index).spineIndex;
      if (tocSpineIndex >= 0 && tocSpineIndex <= spineIndex && tocSpineIndex >= nearestSpineIndex) {
        nearestSpineIndex = tocSpineIndex;
        resolvedTocIndex = index;
      }
    }
  }

  std::string title;
  if (resolvedTocIndex >= 0) title = epub->getTocItem(resolvedTocIndex).title;
  titleCacheSpine_ = spineIndex;
  titleCacheOffset_ = offsetKey;
  titleCacheHasOffset_ = hasOffsetKey;
  titleCachePage_ = pageKey;
  // Store the RESOLVED index: storing the raw tocIndex (-1 when the spine
  // carries none) made currentTocIndex() report -1 and the contents panel
  // open focused on row 0 (the book title) forever.
  titleCacheTocIndex_ = resolvedTocIndex;
  titleCacheTitle_ = title;
  titleCacheChapterProgress_ = progress;
  titleCacheHasChapterProgress_ = chapterProgress != nullptr;
  if (chapterProgress) *chapterProgress = progress;
  return title;
}

std::string EpubReaderActivity::currentChapterTitle() const {
  if (!epub) return "";
  const int tocIndex = currentTocIndex();
  if (tocIndex != -1) {
#ifdef SAMOS_PRODUCT
    // v3.3: display title follows the Simplified/Traditional switch.
    return sam::convertForDisplay(epub->getTocItem(tocIndex).title, SETTINGS.samZhConvertMode);
#else
    return epub->getTocItem(tocIndex).title;
#endif
  }
  return tr(STR_UNNAMED);
}

std::string EpubReaderActivity::textRowName(int row) const {
  return row >= 0 && row < kTextRowCount ? I18N.get(kTextRowNames[row]) : "";
}

std::string EpubReaderActivity::textRowValue(int row) const {
  static constexpr StrId kFamily[] = {StrId::STR_NOTO_SERIF, StrId::STR_NOTO_SANS};
  switch (row) {
    case kTextRowFont:
      if (SETTINGS.sdFontFamilyName[0] != '\0') return SETTINGS.sdFontFamilyName;
      return I18N.get(kFamily[SETTINGS.fontFamily % CrossPointSettings::FONT_FAMILY_COUNT]);
    case kTextRowSize:
      return std::to_string(SETTINGS.fontPointSize) + " pt";
    case kTextRowSpacing:
      return std::to_string(std::clamp<int>(SETTINGS.lineSpacing, CrossPointSettings::LINE_SPACING_MIN,
                                            CrossPointSettings::LINE_SPACING_MAX)) +
             "%";
    case kTextRowAlignment:
      return I18N.get(kAlignIds[SETTINGS.paragraphAlignment % CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT]);
    case kTextRowIndent:
      return I18N.get(kIndentIds[SETTINGS.firstLineIndent < std::size(kIndentIds) ? SETTINGS.firstLineIndent : 0]);
#ifdef SAMOS_PRODUCT
    case kTextRowDirection:
      return I18N.get(kDirectionIds[SETTINGS.samReaderVertical ? 1 : 0]);
#endif
#ifdef SAMOS_LEGACY_PRODUCT
    case kTextRowAntiAliasing:
      return SETTINGS.textAntiAliasing ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
    case kTextRowWeight:
      return I18N.get(kWeightIds[SETTINGS.samTextWeight % std::size(kWeightIds)]);
#endif
    default:
      return "";
  }
}

void EpubReaderActivity::openLineSpacingEditor(int mode) {
  const int current = std::clamp<int>(SETTINGS.lineSpacing, CrossPointSettings::LINE_SPACING_MIN,
                                      CrossPointSettings::LINE_SPACING_MAX);
  auto apply = [this](const ActivityResult& result) {
    if (!result.isCancelled) {
      const int value = std::get<IntervalResult>(result.data).value;
      SETTINGS.lineSpacing = static_cast<uint8_t>(std::clamp(
          value, static_cast<int>(CrossPointSettings::LINE_SPACING_MIN),
          static_cast<int>(CrossPointSettings::LINE_SPACING_MAX)));
      applyTextSettingLive();  // persist + re-paginate with the new percent
    } else {
      requestUpdate();
    }
  };
#ifdef SAMOS_PRODUCT
  if (mode == 1) {
    startActivityForResultWith<SamNumberPadActivity>(apply, I18N.get(StrId::STR_LINE_SPACING), current,
                                                     static_cast<int>(CrossPointSettings::LINE_SPACING_MIN),
                                                     static_cast<int>(CrossPointSettings::LINE_SPACING_MAX), "%");
    return;
  }
#else
  (void)mode;
#endif
  startActivityForResultWith<IntervalSelectionActivity>(
      apply, "LineSpacingInterval", StrId::STR_LINE_SPACING, current,
      CrossPointSettings::LINE_SPACING_MIN, CrossPointSettings::LINE_SPACING_MAX, 1, 10,
      StrId::STR_SAM_PERCENT_FORMAT, true);
}

// Live apply: persist, re-paginate, and let renderBook() redraw the page with
// the open panel back on top -- the book itself is the preview.
void EpubReaderActivity::applyTextSettingLive() {
  applyReaderTextSettings();
  discardOverlayPage();  // the stored page is laid out with the old settings
  requestUpdate();
}

// Settings-style option pickers for the Text panel's enum rows. Every
// selection applies immediately to the page under the sheet.
void EpubReaderActivity::showTextRowPopup(const int row) {
  switch (row) {
    case kTextRowSize: {
      // The point sizes the active family actually ships.
      const auto sizes = readerFontPointSizes(&sdFontSystem.registry(), SETTINGS.sdFontFamilyName);
      if (sizes.empty()) return;
      std::vector<std::string> labels;
      labels.reserve(sizes.size());
      for (const uint8_t size : sizes) labels.push_back(std::to_string(size) + " pt");
      const uint8_t cur = snapToNearestPointSize(sizes, SETTINGS.fontPointSize);
      int curIdx = 0;
      for (size_t i = 0; i < sizes.size(); ++i) {
        if (sizes[i] == cur) curIdx = static_cast<int>(i);
      }
      overlayPopup.show(StrId::STR_FONT_SIZE, labels, curIdx, [this, sizes](int idx) {
        if (idx < 0 || idx >= static_cast<int>(sizes.size())) return;
        if (SETTINGS.fontPointSize == sizes[idx]) return;
        SETTINGS.fontPointSize = sizes[idx];
        SETTINGS.sdFontFlashPreload = 0;
        applyTextSettingLive();
      });
      break;
    }
    case kTextRowSpacing:
      // Free percent 0..160 (v3.40): choose slider or typed input;
      // the editor opens from loop() after this popup dismisses.
      overlayPopup.show(StrId::STR_LINE_SPACING, kSpacingEditorIds,
                        static_cast<int>(std::size(kSpacingEditorIds)), 0,
                        [this](int idx) { pendingLineSpacingEditor = idx; });
      break;
    case kTextRowAlignment:
      overlayPopup.show(StrId::STR_PARA_ALIGNMENT, kAlignIds, static_cast<int>(std::size(kAlignIds)),
                        SETTINGS.paragraphAlignment % CrossPointSettings::PARAGRAPH_ALIGNMENT_COUNT, [this](int idx) {
                          SETTINGS.paragraphAlignment = static_cast<uint8_t>(idx);
                          applyTextSettingLive();
                        });
      break;
    case kTextRowIndent:
      overlayPopup.show(StrId::STR_FIRST_LINE_INDENT, kIndentIds, static_cast<int>(std::size(kIndentIds)),
                        SETTINGS.firstLineIndent, [this](int idx) {
                          SETTINGS.firstLineIndent = static_cast<uint8_t>(idx);
                          applyTextSettingLive();
                        });
      break;
#ifdef SAMOS_PRODUCT
    case kTextRowDirection:
      overlayPopup.show(StrId::STR_SAM_READING_DIRECTION, kDirectionIds, static_cast<int>(std::size(kDirectionIds)),
                        SETTINGS.samReaderVertical ? 1 : 0, [this](int idx) {
                          if ((idx != 0) == (SETTINGS.samReaderVertical != 0)) return;
                          SETTINGS.samReaderVertical = idx ? 1 : 0;
                          applyTextSettingLive();
                        });
      break;
#endif
#ifdef SAMOS_LEGACY_PRODUCT
    case kTextRowWeight:
      overlayPopup.show(StrId::STR_SAM_WEIGHT, kWeightIds, static_cast<int>(std::size(kWeightIds)),
                        SETTINGS.samTextWeight % std::size(kWeightIds), [this](int idx) {
                          SETTINGS.samTextWeight = static_cast<uint8_t>(idx);
                          // Weight is drawn, not laid out: redraw the page, no re-pagination.
                          SETTINGS.saveToFile();
                          discardOverlayPage();
                          requestUpdate();
                        });
      break;
#endif
    default:
      return;
  }
  paintOverlayPopup();
}

void EpubReaderActivity::discardOverlayPage() {
  if (!overlayPageStored) return;
  renderer.discardStoredBwBuffer();
  overlayPageStored = false;
}

// Push freshly painted overlay chrome. Where the panel supports it the refresh
// is fired deferred: the loop keeps polling input while the waveform runs, so
// the chrome answers taps and buttons the moment it is visible instead of only
// after a blocking displayBuffer() returns. Caller must hold the RenderLock.
void EpubReaderActivity::pushOverlayRefresh() {
  if (renderer.supportsAsyncRefresh()) {
    renderer.displayBufferAsync(HalDisplay::FAST_REFRESH);
    overlayRefreshPending = true;
  } else {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  }
}

// Wait out a pending deferred overlay refresh and reseed the panel's
// differential baseline from the framebuffer: the shadow-free async path skips
// the post-refresh resync, so without this the next FAST diff would run
// against the frame from before the chrome and leave stale pixels on the
// glass. Caller must hold the RenderLock.
void EpubReaderActivity::settleOverlayRefresh() {
  if (!overlayRefreshPending) return;
  overlayRefreshPending = false;
  renderer.cleanupGrayscaleWithFrameBuffer();  // waits, then reseeds the baseline
}

void EpubReaderActivity::openOverlay(Overlay target) {
  // Hold the RenderLock for the WHOLE transition, state mutation included.
  // Previously overlay/panelIndex/nav_ were rewritten (and, for Contents,
  // currentTocIndex() ran its anchorPages() SD scan into the mutable title
  // cache) before the lock was taken, while the render task could be inside
  // renderBook() reading exactly that state (renderOverlay, status-bar title
  // cache, ListNav viewport) under the lock. A Contents<->Bookmarks segment
  // tap landing mid-render therefore raced two tasks on the same vectors /
  // nav fields -- heap corruption or a wedged loop, i.e. the reported
  // whole-system freeze on switching to bookmarks. The lock is recursive,
  // so the paint helpers below may nest their own scopes safely.
  RenderLock overlayLock;
  clearPendingWatermarkTurns();  // menu/panel owns the screen; no queued flip under it
  mappedInput.resetHomeButtonInput();
  const Overlay previous = overlay;
  overlay = target;
  if (!toolbarUi) toolbarUi = makeUniqueNoThrow<ReaderToolbarUi>(renderer);
  if (!toolbarUi) {
    LOG_ERR("ERS", "OOM allocating reader toolbar");
    overlay = Overlay::None;
    return;
  }
  if (previous == Overlay::None) toolbarUi->begin();
  // Buttons show a cursor from the start; touch boards only once a button moves it.
  panelCursorShown = !mappedInput.hasTouch();
  switch (target) {
    case Overlay::Toolbar:
      focusedTool = 0;
      break;
    case Overlay::Contents:
      panelIndex = std::max(0, currentTocIndex());
      // Fresh viewport opening on the current chapter, cursor shown or not.
      toolbarUi->nav().reset(panelIndex);
      toolbarUi->nav().top = panelIndex;
      break;
    case Overlay::Bookmarks:
      panelIndex = 0;
      toolbarUi->nav().reset();
      break;
    case Overlay::Text:
      static_assert(sizeof(SETTINGS.sdFontFamilyName) == 32);
      fontPreview.begin(SETTINGS.sdFontFamilyName, SETTINGS.fontPointSize, SETTINGS.sdFontFlashPreload != 0);
      panelIndex = 0;
      toolbarUi->nav().reset();
      break;
    case Overlay::More:
      panelIndex = 0;
      buildMoreActions();
      toolbarUi->nav().reset();
      break;
    default:
      break;
  }
  panelHoldJumped = false;

  // The page is already on screen and still in the framebuffer, so paint the
  // chrome straight onto it and push one refresh. requestUpdate() would
  // re-render the whole page first: slow, and visibly wrong, since that repaint
  // lands before the overlay does.
  if (section) {
    // Already serialized against the render task by overlayLock above:
    // renderBook may be mid-page (status bar included) in the shared
    // framebuffer, and painting the chrome from the loop task at the same
    // time would interleave the two frames.
    settleOverlayRefresh();
    if (previous == Overlay::None) {
      // Snapshot the clean page so stepping back from a panel to the toolbar
      // (and closing, where supported) can restore it without a re-render.
      overlayPageStored = renderer.storeBwBuffer();
#if FREEINK_DEVICE_EEGO_A4
      // The page under the chrome is a grayscale AA frame: its gray MSB plane
      // (DTM1) survives in the controller RAM and ghosts through the overlay
      // even after a full waveform (only DTM2 is rewritten). Write the BW page
      // into both planes so the chrome opens over a clean B/W state — the
      // frontlight panel's "refresh and become B/W" handoff. The close path
      // re-renders the AA page to restore the gray look.
      renderer.cleanupGrayscaleWithFrameBuffer();
#endif
    } else if (overlayPageStored) {
      // Overlay -> overlay: wipe the previous chrome (toolbar header, sheet,
      // progress row) back to the clean page so none of it shows around or
      // through the new sheet; re-store for the next transition. No baseline
      // resync: the glass still shows the old chrome, and the differential
      // must keep diffing against it to erase it.
      renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
      overlayPageStored = renderer.storeBwBuffer();
    }
    renderOverlay();
    pushOverlayRefresh();
  } else {
    requestUpdate();  // no page yet: renderBook() draws the overlay once it is
  }
}

// Close the overlay back to the reading page. Boards without the Xteink
// grayscale-AA pass restore the page snapshot and push one FAST refresh -- no
// re-render, no flash; Xteink boards re-render to restore the AA planes.
void EpubReaderActivity::closeOverlayToPage() {
  mappedInput.resetHomeButtonInput();
  overlay = Overlay::None;
  overlayPopup.dismiss();  // an option picker cannot outlive its panel
  toolbarUi.reset();       // ~1 KB of interaction table + props, only needed while open
  // A panel row toggled in place (image scaling) applies here and only here:
  // the snapshot below holds pixels decoded with the old filter, so drop it to
  // fall through to the re-render path instead of restoring them.
  if (imageScalingDirty) {
    imageScalingDirty = false;
    discardOverlayPage();
  }
#if FREEINK_DEVICE_EEGO_A4
  // The AA page return sits on top of the B/W chrome frame (openOverlay's
  // cleanup wrote both planes); force the reader's next render onto the full
  // waveform so the AA pass comes back clean — the frontlight panel's onExit
  // handoff.
  renderer.requestNextFullRefresh();
#endif
  if (!xteinkClassPanel() && overlayPageStored) {
    RenderLock lock;  // the render task shares the framebuffer
    settleOverlayRefresh();
    // No baseline resync: the glass shows the chrome, and erasing it needs
    // the differential to keep diffing against the last pushed frame.
    renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
    overlayPageStored = false;
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }
  discardOverlayPage();
  requestUpdate();  // redraw the clean page
}

void EpubReaderActivity::renderOverlay() {
  if (!epub || !section || !toolbarUi) return;

  ReaderToolbarUi::Model model;
  // The toolbar's tool pill is the button-navigation cursor: tap-first (same
  // convention as the panel lists), it only shows once a button has moved it.
  // Panels override below: there the pill marks the open panel on every board.
  model.activeTool = (overlay == Overlay::Toolbar && !panelCursorShown) ? -1 : focusedTool;
  // Strings the model points at live here until render() returns.
  std::string chapterTitle, pageInfo;

  if (overlay == Overlay::Toolbar) {
    chapterTitle = currentChapterTitle();
    const int pageCount = section->estimatedTotalPages();
    const float chapterProgress =
        pageCount > 0 ? static_cast<float>(section->currentPage + 1) / static_cast<float>(pageCount) : 0.0f;
    const float bookProgress = epub->calculateProgress(currentSpineIndex, chapterProgress);
    pageInfo = std::to_string(section->currentPage + 1) + "/" + std::to_string(pageCount) + "   " +
               std::to_string(clampPercent(static_cast<int>(bookProgress * 100.0f + 0.5f))) + "%";
    model.chapterTitle = chapterTitle.c_str();
    model.pageInfo = pageInfo.c_str();
    model.progressPermille = static_cast<int>(bookProgress * 1000.0f + 0.5f);
    toolbarUi->setModel(model);
    toolbarUi->render();
    return;
  }

  // Panels (Contents / Text / More): a bottom sheet over the page.
  model.panel = true;
  if (!mappedInput.hasTouch()) {
    model.denseRows = true;
  }
  // Tap-first: the cursor is only drawn once a button has moved it, so a
  // tapped row does not stay inverted after its action.
  model.selectedIndex = panelCursorShown ? panelIndex : -1;
#ifdef SAMOS_LEGACY_PRODUCT
  if (overlay == Overlay::Contents || overlay == Overlay::Bookmarks) {
    model.segmentLabels[0] = tr(STR_TOOL_CONTENTS);
    model.segmentLabels[1] = tr(STR_BOOKMARKS);
    model.activeSegment = overlay == Overlay::Bookmarks ? 1 : 0;
    model.minRows = std::max(epub->getTocItemsCount(), bookmarkRowCount());
  }
#endif
  if (overlay == Overlay::Contents) {
    model.panelTitle = tr(STR_TOOL_CONTENTS);
    model.itemCount = epub->getTocItemsCount();
    model.rowText = [this](int i) {
      const auto item = epub->getTocItem(i);
      const int depth = item.level > 1 ? (item.level - 1) * 2 : 0;
#ifdef SAMOS_PRODUCT
      // v3.3: contents rows follow the Simplified/Traditional switch.
      return std::string(depth, ' ') + sam::convertForDisplay(item.title, SETTINGS.samZhConvertMode);
#else
      return std::string(depth, ' ') + item.title;
#endif
    };
  } else if (overlay == Overlay::Bookmarks) {
    model.panelTitle = tr(STR_BOOKMARKS);
    model.itemCount = bookmarkRowCount();
    model.rowText = [this](int i) { return bookmarkRowName(i); };
    model.rowValue = [this](int i) { return bookmarkRowValue(i); };
  } else if (overlay == Overlay::Text) {
    model.panelTitle = tr(STR_TOOL_TEXT);
    model.itemCount = kTextRowCount;
    model.rowText = [this](int i) { return textRowName(i); };
    model.rowValue = [this](int i) { return textRowValue(i); };
#ifdef SAMOS_LEGACY_PRODUCT
    model.rowCheckboxContext = this;
    model.rowCheckbox = [](void*, int i, freeink::ui::ListItem& item) {
      if (i == kTextRowAntiAliasing) GUI.setCheckboxRow(item, SETTINGS.textAntiAliasing);
    };
#endif
  } else {
    model.panelTitle = tr(STR_TOOL_MORE);
    model.itemCount = static_cast<int>(moreItems.size());
    model.rowText = [this](int i) { return moreRowName(i); };
    model.rowValue = [this](int i) { return moreRowValue(i); };
    model.rowCheckboxContext = this;
    model.rowCheckbox = [](void* ctx, int i, freeink::ui::ListItem& item) {
      const auto* self = static_cast<EpubReaderActivity*>(ctx);
      using MA = EpubReaderMenuActivity::MenuAction;
      const auto action = self->moreItems[i].action;
      if (action == MA::NIGHT_MODE) GUI.setCheckboxRow(item, SETTINGS.screenInverted);
      if (action == MA::FRONTLIGHT) GUI.setCheckboxRow(item, Frontlight.isOn());
    };
  }
  toolbarUi->setModel(model);
  toolbarUi->render();
}

void EpubReaderActivity::handleOverlayInput() {
  if (!toolbarUi) return;

  // A modal option picker over the panel owns all input while open.
  if (overlayPopup.isActive()) {
    overlayPopup.handleInput(mappedInput, [this] {
      if (overlayPopup.isActive()) {
        paintOverlayPopup();  // highlight moved
        return;
      }
      // Dismissed or selected: erase the dialog -- clean page back, then the
      // panel over it (the dialog can overhang the sheet onto the page).
      RenderLock lock;
      settleOverlayRefresh();
      if (overlayPageStored) {
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
        renderOverlay();
        pushOverlayRefresh();
      } else {
        requestUpdate();
      }
    });
    return;
  }
  const auto fastRedraw = [this] {
    RenderLock lock;  // the render task shares the framebuffer
    settleOverlayRefresh();
    renderOverlay();
    pushOverlayRefresh();
  };

  const bool textBook = Txt::isTxtOrMd(epub->getPath());
  const int chapterCount = textBook ? epub->getTocItemsCount() : epub->getSpineItemsCount();
  const int chapterIndex = textBook ? std::max(0, currentTocIndex()) : currentSpineIndex;
  const auto gotoChapter = [this, textBook, chapterCount, chapterIndex](int target) {
    target = std::clamp(target, 0, chapterCount - 1);
    if (target != chapterIndex) {
      RenderLock lock;
      beginExplicitJump();
      pendingPercentJump = false;
      pendingOffsetJump.reset();
      pendingPageJump.reset();
      pendingAnchor.clear();
      nextPageNumber = 0;
      int targetSpine = target;
      if (textBook) {
        const auto item = epub->getTocItem(target);
        targetSpine = item.spineIndex;
        pendingAnchor = item.anchor;
      }
      // Same spine (every TXT scrub, single-spine EPUB): keep the live
      // parser and continue from its watermark (v2.7); resetting re-laid
      // the whole prefix and large scrubs timed out indexing.
      const bool keepSection = section && targetSpine == currentSpineIndex;
      currentSpineIndex = targetSpine;
      if (pendingAnchor.empty()) pendingPageJump = 0;  // spine-start chapter
      if (!keepSection) section.reset();
    }
    requestUpdate();
  };
  const auto toolOverlay = [](int tool) {
    return tool == 0 ? Overlay::Contents : (tool == 1 ? Overlay::Text : Overlay::More);
  };

  // Touch first: FreeInkUI routes the frame against the tap targets the last
  // render registered and hands back the action it mapped to.
  const auto routed = toolbarUi->route(mappedInput);

  // --- Toolbar ---
  if (overlay == Overlay::Toolbar) {
    switch (routed.event) {
      case ReaderToolbarUi::Event::Dismiss:
        closeOverlayToPage();
        return;
      case ReaderToolbarUi::Event::Tool:
        focusedTool = routed.value;
        openOverlay(toolOverlay(focusedTool));
        return;
      case ReaderToolbarUi::Event::PrevChapter:
        gotoChapter(chapterIndex - 1);
        return;
      case ReaderToolbarUi::Event::NextChapter:
        gotoChapter(chapterIndex + 1);
        return;
      case ReaderToolbarUi::Event::Scrub:
        gotoChapter(static_cast<int>(
            (static_cast<float>(routed.permille) / 1000.0f) * static_cast<float>(chapterCount - 1) + 0.5f));
        return;
      default:
        break;
    }
    if (routed.routed) return;  // a touch frame the chrome consumed (or dead space)

    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      closeOverlayToPage();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
      focusedTool = (focusedTool + 2) % 3;
      panelCursorShown = true;
      fastRedraw();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
      focusedTool = (focusedTool + 1) % 3;
      panelCursorShown = true;
      fastRedraw();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      openOverlay(toolOverlay(focusedTool));
      return;
    }
    const bool prev = mappedInput.wasReleased(MappedInputManager::Button::Up);
    const bool next = mappedInput.wasReleased(MappedInputManager::Button::Down);
    if (prev || next) {
      gotoChapter(chapterIndex + (next ? 1 : -1));
    }
    return;
  }

  // --- Panels (Contents / Text / More) ---
  const int count = overlay == Overlay::Contents    ? epub->getTocItemsCount()
                    : overlay == Overlay::Bookmarks ? bookmarkRowCount()
                    : overlay == Overlay::Text      ? kTextRowCount
                                                    : static_cast<int>(moreItems.size());
  const int pageRows = std::max(1, toolbarUi->visibleRows());

  // Activate the highlighted row: change a value / jump to a chapter / run an
  // action. Shared by the Confirm button and a row tap.
  const auto activateRow = [this, count, &fastRedraw] {
    if (panelIndex < 0 || panelIndex >= count) return;
    if (overlay == Overlay::Text) {
      if (panelIndex == kTextRowFont) {
        // Full font picker (built-in + SD fonts, live preview) -- the same
        // screen Settings uses; a popup cannot scroll a long font list.
        overlay = Overlay::None;
        overlayPopup.dismiss();
        discardOverlayPage();
        {
          RenderLock lock;
          settleOverlayRefresh();
        }
        auto textSettings = makeUniqueNoThrow<TextSettingsActivity>(
            renderer, mappedInput, &sdFontSystem.registry(), TextSettingsActivity::Tab::Family,
            TextSettingsActivity::InitialFontState::Unchanged, TextSettingsActivity::StartMode::PreviewOnly);
        if (!textSettings) {
          LOG_ERR("ERS", "OOM allocating text settings");
          overlay = Overlay::Text;
          return;
        }
        startActivityForResult(std::move(textSettings), [this](const ActivityResult&) {
          applyReaderTextSettings();
          overlay = Overlay::Text;  // back to the Text panel
          panelIndex = 0;
          if (toolbarUi) toolbarUi->begin();  // the picker drew its own FUI screen
          requestUpdate();                    // re-render page + Text panel
        });
      }
#ifdef SAMOS_LEGACY_PRODUCT
      else if (panelIndex == kTextRowAntiAliasing) {
        // Same layout either way: only the page's rendering changes, so no re-pagination.
        SETTINGS.textAntiAliasing = SETTINGS.textAntiAliasing ? 0 : 1;
        SETTINGS.saveToFile();
        discardOverlayPage();
        requestUpdate();
      }
#endif
      else {
        // Enum rows open the Settings-style option picker.
        showTextRowPopup(panelIndex);
      }
    } else if (overlay == Overlay::Contents) {
      const auto item = epub->getTocItem(panelIndex);
      if (item.spineIndex == -1) {
        // Unresolvable TOC entry (heading-only, or an href that matched no
        // spine item): say so and keep the contents panel open instead of
        // silently closing it as if the jump had happened.
        const char* options[] = {tr(STR_CONFIRM)};
        overlayPopup.showMessage(tr(STR_TOOL_CONTENTS), tr(STR_SAM_CHAPTER_LINK_UNAVAILABLE), options, 1, 0,
                                 [](int) {});
        paintOverlayPopup();
        return;
      }
      {
        RenderLock lock;
        beginExplicitJump();
        pendingPercentJump = false;
        pendingOffsetJump.reset();
        pendingPageJump.reset();
        const bool keepSection = section && item.spineIndex == currentSpineIndex;
        currentSpineIndex = item.spineIndex;
        pendingAnchor = item.anchor;
        if (pendingAnchor.empty()) pendingPageJump = 0;  // spine-start chapter
        nextPageNumber = 0;
        if (!keepSection) section.reset();
      }
      overlay = Overlay::None;
      discardOverlayPage();
      requestUpdate();
    } else if (overlay == Overlay::Bookmarks) {
      activateBookmarkRow(panelIndex);
    } else if (overlay == Overlay::More) {
      activateMoreRow(panelIndex);
    }
  };

  // Steps up to the toolbar -- the Back button and a tap on the page above
  // the sheet.
  const auto dismissPanel = [this, &fastRedraw] {
    overlay = Overlay::Toolbar;
    // Restore the snapshotted page under the toolbar instead of re-rendering
    // it (2+ refreshes -> one FAST). Re-store right away so another panel
    // round-trip can restore again.
    if (overlayPageStored) {
      {
        RenderLock lock;  // the render task shares the framebuffer
        settleOverlayRefresh();
        // No baseline resync: the glass shows the panel, and erasing it needs
        // the differential to keep diffing against the last pushed frame.
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
      }
      fastRedraw();  // takes its own RenderLock
      return;
    }
    requestUpdate();
  };

  // Pages the list by one screen of rows through the nav (measured page size,
  // no-op at the ends). A shown cursor rides along so the buttons continue
  // from what is visible; on touch boards only the viewport moves.
  const auto pageList = [this, count, pageRows, &fastRedraw](int direction) {
    if (count <= 0) return;
    const bool moved = toolbarUi->nav().scrollBy(direction * pageRows, count);
    if (panelCursorShown) {
      panelIndex = std::clamp(panelIndex + direction * pageRows, 0, count - 1);
      fastRedraw();
      return;
    }
    if (moved) fastRedraw();
  };

  // Swipe up/down pages the list, and it wins over a row tap: a vertical
  // drag that starts on a row must scroll, never activate the row it started
  // or ended on (SamOS field report: the full-width row tap area fought
  // scrolling). wasSwipe() already requires dominant vertical travel, so a
  // plain tap is unaffected. Checked before the routed-frame return too:
  // FUI routes every touch frame over the sheet, so a swipe's frames count
  // as routed and the gesture would otherwise never be seen.
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    pageList(swipe == MappedInputManager::SwipeDir::Up ? 1 : -1);
    return;
  }

  switch (routed.event) {
    case ReaderToolbarUi::Event::Dismiss:
      dismissPanel();
      return;
    case ReaderToolbarUi::Event::Tool: {
      // Sheet-bottom tool switcher: hop straight to another panel.
      const Overlay target = toolOverlay(routed.value);
      if (target != overlay) {
        focusedTool = routed.value;
        openOverlay(target);
      }
      return;
    }
    case ReaderToolbarUi::Event::Segment: {
      // Contents | Bookmarks titles: the same sheet, another list.
      const Overlay target = routed.value == 1 ? Overlay::Bookmarks : Overlay::Contents;
      if (target != overlay) openOverlay(target);
      return;
    }
    case ReaderToolbarUi::Event::Row: {
      // SamOS: in the Text/More panels only the right-hand value column
      // activates a row -- the rightmost 5/12 of the screen width (200 px
      // of 480, x >= 280 in portrait), where the value/checkbox/">" sits.
      // The left 7/12 (label side) is scroll territory: taps there do
      // nothing, so starting a swipe on a label never toggles a setting.
      // Contents/Bookmarks rows have no value column, so they keep the
      // full-width tap (chapter jump), except the right-edge strip, which
      // still pages the sheet (upper half = previous, lower = next).
      const int screenW = renderer.getScreenWidth();
      if (overlay == Overlay::Text || overlay == Overlay::More) {
        if (routed.x < screenW - screenW * 5 / 12) return;
      } else if (routed.x >= screenW - 44) {
        pageList(routed.y >= renderer.getScreenHeight() - (renderer.getScreenHeight() * 62) / 200 ? 1 : -1);
        return;
      }
      panelIndex = routed.value;
      panelCursorShown = false;
      activateRow();
      return;
    }
    default:
      break;
  }
  if (routed.routed) return;  // consumed by the chrome (title band, dead space)

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    dismissPanel();
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateRow();
    return;
  }

  // Up/Down (side) and Left/Right (front) move the cursor: a tap steps one
  // row, holding past PANEL_HOLD_MS jumps PANEL_HOLD_STEP rows in one go, which
  // is how you cross a hundreds-of-chapters contents list without a press per
  // row. The jump fires once on the hold and swallows the release that ends it,
  // so it never doubles up with the tap step.
  if (count > 0) {
    const bool up = mappedInput.isPressed(MappedInputManager::Button::Up) ||
                    mappedInput.isPressed(MappedInputManager::Button::Left);
    const bool down = mappedInput.isPressed(MappedInputManager::Button::Down) ||
                      mappedInput.isPressed(MappedInputManager::Button::Right);
    if (!panelHoldJumped && (up || down) && mappedInput.getHeldTime() >= PANEL_HOLD_MS) {
      const int step = down ? PANEL_HOLD_STEP : -PANEL_HOLD_STEP;
      panelIndex = std::clamp(panelIndex + step, 0, count - 1);
      panelHoldJumped = true;
      panelCursorShown = true;
      fastRedraw();
      return;
    }

    const bool releasedUp = mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                            mappedInput.wasReleased(MappedInputManager::Button::Left);
    const bool releasedDown = mappedInput.wasReleased(MappedInputManager::Button::Down) ||
                              mappedInput.wasReleased(MappedInputManager::Button::Right);
    if (releasedUp || releasedDown) {
      if (!panelHoldJumped) {
        panelIndex = releasedUp ? ButtonNavigator::previousIndex(panelIndex, count)
                                : ButtonNavigator::nextIndex(panelIndex, count);
        panelCursorShown = true;
        fastRedraw();
      }
      panelHoldJumped = false;
    }
  }
}

// First paint of the option picker over the panel (and highlight repaints).
// The dialog draws over the current framebuffer without clearing; erasing it
// on dismissal is the popup gate's restore in handleOverlayInput().
void EpubReaderActivity::paintOverlayPopup() {
  RenderLock lock;
  settleOverlayRefresh();
  overlayPopup.render(renderer);
  pushOverlayRefresh();
}

void EpubReaderActivity::applyReaderTextSettings() {
  clearPendingWatermarkTurns();  // re-pagination invalidates the queued page
  SETTINGS.saveToFile();
  RenderLock lock;
  // (Re)load or unload the selected SD-card font for the current family/size.
  // The reader otherwise only loads SD fonts on book open, so without this an
  // in-reader font change wouldn't take effect until re-opening the book.
  sdFontSystem.ensureLoaded(renderer);
  if (section) {
    rememberCurrentContentOffset();
    cachedSpineIndex = currentSpineIndex;
    cachedChapterTotalPageCount = section->estimatedTotalPages();
    nextPageNumber = section->currentPage;
    // v2.8: upgrade restore to explicit jump so build failure/cancel
    // keeps the target deferred instead of landing on page 0 and
    // overwriting progress (font-size change jumped to book start).
    if (cachedVisibleTextOffset) {
      pendingOffsetJump = cachedVisibleTextOffset;
      explicitJumpInFlight_ = true;
    }
  }
  section.reset();  // force re-pagination with the new settings
#ifdef SAMOS_PRODUCT
  appliedVertical_ = readerVertical();
#endif
}

void EpubReaderActivity::finishFontPreview() {
  const auto* family = sdFontSystem.registry().findFamily(SETTINGS.sdFontFamilyName);
  const auto* file = family ? family->findNearestSize(SETTINGS.fontPointSize) : nullptr;
  const bool supportsPreload = !family || !family->vector;
  const auto check =
      file && supportsPreload ? SdCardFontCache::preflight(file->path.c_str()) : SdCardFontCache::Result::InvalidFont;
  const auto decision = fontPreview.finish(SETTINGS.sdFontFamilyName, SETTINGS.fontPointSize,
                                           check == SdCardFontCache::Result::AlreadyCached, supportsPreload);
  switch (decision) {
    case ReaderFontPreview::Decision::Keep:
      return;
    case ReaderFontPreview::Decision::Enable: {
      RenderLock lock;
      const bool reload = SETTINGS.sdFontFlashPreload == 0;
      SETTINGS.sdFontFlashPreload = 1;
      // ensureLoaded's same-family/size fast path does not change the source.
      if (reload) sdFontSystem.releaseLoadedFont(renderer);
      sdFontSystem.ensureLoaded(renderer);
      break;
    }
    case ReaderFontPreview::Decision::Disable:
    case ReaderFontPreview::Decision::Ask:
      SETTINGS.sdFontFlashPreload = 0;
      break;
  }
  SETTINGS.saveToFile();
  if (decision != ReaderFontPreview::Decision::Ask) return;

  if (check == SdCardFontCache::Result::TooLarge) {
    {
      RenderLock lock;
      fontPromptState = FontPromptState::TooLarge;
    }
    requestUpdateAndWait();
    fontNoticeStartedAt = millis();
    return;
  }
  {
    RenderLock lock;
    fontPromptState = FontPromptState::Asking;
    fontPromptWaitForBackRelease = mappedInput.isPressed(MappedInputManager::Button::Back);
    if (check == SdCardFontCache::Result::Ok) {
      constexpr StrId options[] = {StrId::STR_FONT_PRELOAD_START, StrId::STR_FONT_PRELOAD_SKIP};
      overlayPopup.show(StrId::STR_FONT_PRELOAD_CONFIRM, options, static_cast<int>(std::size(options)), 0,
                        [this](int index) {
                          RenderLock lock;
                          if (index == 0) fontPromptState = FontPromptState::Accepted;
                        });
    } else {
      constexpr StrId options[] = {StrId::STR_OK_BUTTON};
      overlayPopup.show(fontpreload::failureMessage(check), options, static_cast<int>(std::size(options)), 0, {});
    }
  }
  requestUpdate();
}

void EpubReaderActivity::handleFontPreloadPrompt() {
  if (fontPromptState == FontPromptState::TooLarge) {
    if (millis() - fontNoticeStartedAt >= fontpreload::NOTICE_DURATION_MS) {
      for (uint8_t button = 0; button < MappedInputManager::kButtonCount; ++button) {
        if (mappedInput.isPressed(static_cast<MappedInputManager::Button>(button))) return;
      }
      int x = 0, y = 0;
      if (mappedInput.isScreenTouchHeld(x, y)) return;
      {
        RenderLock lock;
        fontPromptState = FontPromptState::Idle;
      }
      requestUpdate();
    }
    return;
  }
  if (fontPromptWaitForBackRelease) {
    fontPromptWaitForBackRelease = mappedInput.isPressed(MappedInputManager::Button::Back);
    return;  // Consume the inherited release as well as the hold.
  }
  overlayPopup.handleInput(mappedInput, [this] { requestUpdate(); });
  if (overlayPopup.isActive()) return;

  const bool accepted = fontPromptState == FontPromptState::Accepted;
  {
    RenderLock lock;
    fontPromptState = FontPromptState::Idle;
    overlayPopup.dismiss();
  }
  if (!accepted) {
    requestUpdate();
    return;
  }

  // ActivityManager owns this existing progress activity across loop frames;
  // stack storage cannot outlive this call. No second font/cache buffer is added.
  auto preload = makeUniqueNoThrow<TextSettingsActivity>(
      renderer, mappedInput, &sdFontSystem.registry(), TextSettingsActivity::Tab::Family,
      TextSettingsActivity::InitialFontState::Changed, TextSettingsActivity::StartMode::PreloadThenExit);
  if (!preload) {
    LOG_ERR("ERS", "OOM allocating font preload activity (%zu bytes)", sizeof(TextSettingsActivity));
    SETTINGS.sdFontFlashPreload = 0;
    SETTINGS.saveToFile();
    requestUpdate();
    return;
  }
  startActivityForResult(std::move(preload), [this](const ActivityResult&) {
    {
      RenderLock lock;
      // Also covers a cache that became valid between the prompt and preload.
      sdFontSystem.releaseLoadedFont(renderer);
      sdFontSystem.ensureLoaded(renderer);
    }
    lastPageTurnTime = millis();
    requestUpdate();
  });
}

// The More panel carries everything the classic list menu offers except the
// two entries that have their own tool (chapters -> Contents, text -> Text).
void EpubReaderActivity::buildMoreActions() {
  using MA = EpubReaderMenuActivity::MenuAction;
  EpubReaderMenuActivity::buildMenuItems(moreItems, !currentPageFootnotes.empty(), !cachedBookmarks.empty());
  moreItems.erase(std::remove_if(moreItems.begin(), moreItems.end(),
                                 [](const auto& item) {
#ifdef SAMOS_LEGACY_PRODUCT
                                   // Bookmarks live beside the contents (Contents | Bookmarks).
                                   if (item.action == MA::BOOKMARKS || item.action == MA::TOGGLE_BOOKMARK) return true;
#endif
                                   return item.action == MA::SELECT_CHAPTER || item.action == MA::TEXT_SETTINGS;
                                 }),
                  moreItems.end());
}

int EpubReaderActivity::bookmarkRowCount() const {
  const int saved = static_cast<int>(cachedBookmarks.size());
  return 1 + saved + (saved > 0 ? 1 : 0);
}

std::string EpubReaderActivity::bookmarkRowName(const int row) const {
  const int saved = static_cast<int>(cachedBookmarks.size());
  if (row == 0) return currentPageBookmarked ? tr(STR_SAM_BOOKMARK_REMOVE) : tr(STR_SAM_BOOKMARK_ADD);
  if (row >= 1 && row <= saved) {
    const auto& bookmark = cachedBookmarks[row - 1];
    if (!bookmark.name.empty()) return bookmark.name;
    // Re-sanitized for bookmarks saved before CJK summaries dropped their spaces.
    return bookmark.summary.empty() ? std::string(tr(STR_UNNAMED))
                                    : BookmarkUtil::sanitizeBookmarkSummary(bookmark.summary);
  }
  return row == saved + 1 ? tr(STR_SAM_BOOKMARK_MANAGE) : "";
}

std::string EpubReaderActivity::bookmarkRowValue(const int row) const {
  if (row < 1 || row > static_cast<int>(cachedBookmarks.size())) return "";
  const float percentage = std::clamp(cachedBookmarks[row - 1].percentage, 0.0f, 1.0f);
  return std::to_string(static_cast<int>(percentage * 100.0f + 0.5f)) + "%";
}

void EpubReaderActivity::activateBookmarkRow(const int row) {
  const int saved = static_cast<int>(cachedBookmarks.size());
  if (row == 0) {
    // Toggle this page; the panel stays open and its first row flips. The stored
    // page lacks the new status-bar mark, so let renderBook() redraw under it.
    addBookmark();
    discardOverlayPage();
    requestUpdate();
    return;
  }
  // Leaving the panel for the page (a jump) or the full list (rename / delete).
  overlay = Overlay::None;
  overlayPopup.dismiss();
  discardOverlayPage();
  {
    RenderLock lock;
    settleOverlayRefresh();
  }
  if (row >= 1 && row <= saved) {
    // Copy the entry out under the lock: holding a reference into
    // cachedBookmarks across applyProgressChange() (which re-renders and can
    // reload the list) is a dangling-reference hazard if the vector moves.
    BookmarkEntry bookmark;
    {
      RenderLock lock;
      if (row > static_cast<int>(cachedBookmarks.size())) {
        requestUpdate();  // list shrank under us; repaint the page, panel is closed
        return;
      }
      bookmark = cachedBookmarks[row - 1];
    }
    ProgressChangeResult jump;
    jump.xpath = bookmark.xpath;
    jump.percentage = bookmark.percentage;
    jump.hasSavedProgress = true;
    jump.hasVisibleTextOffset = bookmark.hasVisibleTextOffset;
    jump.visibleTextOffset = bookmark.visibleTextOffset;
    jump.spineIndex = bookmark.computedSpineIndex;
    // Pre-v3.6 TXT bookmark: spine 0 + whole-book offset. In a
    // chapter-spine book those coordinates are meaningless; land by the
    // stored percentage (chapter/percent vicinity) instead.
    const bool legacyTxtBookmark = Txt::isTxtOrMd(epub->getPath()) && epub->getSpineItemsCount() > 1 &&
                                   bookmark.spineLayoutVersion == 0 && bookmark.computedSpineIndex == 0 &&
                                   bookmark.percentage > 0.0f;
    if (legacyTxtBookmark) {
      jump.xpath.clear();
      jump.hasVisibleTextOffset = false;
      jump.spineIndex = -1;
    } else if (bookmark.computedChapterPageCount > 0 &&
               bookmark.computedChapterProgress < bookmark.computedChapterPageCount &&
               bookmark.computedSpineIndex < epub->getSpineItemsCount()) {
      jump.page = bookmark.computedChapterProgress;
      jump.totalPages = bookmark.computedChapterPageCount;
    }
    applyProgressChange(jump);
    return;
  }
  startActivityForResultWith<EpubReaderBookmarksActivity>(
      [this](const ActivityResult& result) {
        loadCachedBookmarks();
        updateBookmarkFlag();
        if (result.isCancelled) {
          requestUpdate();
          return;
        }
        applyProgressChange(std::get<ProgressChangeResult>(result.data));
      },
      epub, epub->getPath());
}

std::string EpubReaderActivity::moreRowName(int row) const {
  return row >= 0 && row < static_cast<int>(moreItems.size()) ? I18N.get(moreItems[row].labelId) : "";
}

std::string EpubReaderActivity::moreRowValue(int row) const {
  using MA = EpubReaderMenuActivity::MenuAction;
  static constexpr StrId kOrient[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_ORIENTATION_INVERTED,
                                      StrId::STR_LANDSCAPE_CCW};
  static_assert(std::size(kOrient) == CrossPointSettings::ORIENTATION_COUNT, "orientation labels");
  if (row < 0 || row >= static_cast<int>(moreItems.size())) return "";
  switch (moreItems[row].action) {
    case MA::ROTATE_SCREEN:
      return I18N.get(kOrient[SETTINGS.orientation % CrossPointSettings::ORIENTATION_COUNT]);
    case MA::AUTO_PAGE_TURN:
      return (autoTurnOption == 0 || autoTurnOption >= static_cast<int>(std::size(PAGE_TURN_RATES)))
                 ? std::string(tr(STR_STATE_OFF))
                 : std::to_string(PAGE_TURN_RATES[autoTurnOption]);
    case MA::NIGHT_MODE:
      return SETTINGS.screenInverted ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
    case MA::FRONTLIGHT:
      return Frontlight.isOn() ? tr(STR_STATE_ON) : tr(STR_STATE_OFF);
#ifdef SAMOS_PRODUCT
    case MA::ZH_CONVERT: {
      static constexpr StrId kZh[] = {StrId::STR_SAM_ZH_ORIGINAL, StrId::STR_SAM_ZH_TRADITIONAL,
                                      StrId::STR_SAM_ZH_SIMPLIFIED};
      return I18N.get(kZh[SETTINGS.samZhConvertMode % 3]);
    }
    case MA::VERTICAL_TEXT:
      return I18N.get(SETTINGS.samReaderVertical ? StrId::STR_SAM_VERTICAL_TEXT : StrId::STR_SAM_HORIZONTAL_TEXT);
#endif
    case MA::IMAGE_SCALING: {
      // Same labels the reader menu's option popup offers, so the row's value
      // and the popup's highlighted entry always agree.
      static constexpr StrId kScaling[] = {StrId::STR_IMAGE_SCALING_NEAREST, StrId::STR_IMAGE_SCALING_BILINEAR};
      static_assert(std::size(kScaling) == CrossPointSettings::IMAGE_SCALING_COUNT, "image scaling labels");
      const size_t mode = SETTINGS.imageScaling < CrossPointSettings::IMAGE_SCALING_COUNT ? SETTINGS.imageScaling : 0;
      return I18N.get(kScaling[mode]);
    }
    default:
      // SamOS: action rows carry a chevron in the value column so the
      // right-hand tap zone (see handleOverlayInput) is visible.
      return ">";
  }
}

void EpubReaderActivity::activateMoreRow(int row) {
  using MA = EpubReaderMenuActivity::MenuAction;
  if (row < 0 || row >= static_cast<int>(moreItems.size())) return;
  {
    RenderLock lock;  // several actions launch screens that paint the framebuffer
    settleOverlayRefresh();
  }
  const auto action = moreItems[row].action;
  // In-place toggles keep the panel open and re-render the page beneath it.
  switch (action) {
    case MA::ROTATE_SCREEN: {
      static constexpr StrId kOrientIds[] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW,
                                             StrId::STR_ORIENTATION_INVERTED, StrId::STR_LANDSCAPE_CCW};
      static_assert(std::size(kOrientIds) == CrossPointSettings::ORIENTATION_COUNT, "orientation options");
      overlayPopup.show(StrId::STR_SAM_DISPLAY_DIRECTION, kOrientIds, static_cast<int>(std::size(kOrientIds)),
                        SETTINGS.orientation % CrossPointSettings::ORIENTATION_COUNT, [this](int idx) {
                          if (idx == SETTINGS.orientation) return;
                          applyOrientation(static_cast<uint8_t>(idx));
                          // The stored page is laid out for the old orientation.
                          discardOverlayPage();
                          requestUpdate();
                        });
      paintOverlayPopup();
      return;
    }
    case MA::AUTO_PAGE_TURN: {
      std::vector<std::string> labels;
      labels.reserve(std::size(PAGE_TURN_RATES));
      labels.emplace_back(tr(STR_STATE_OFF));
      for (size_t i = 1; i < std::size(PAGE_TURN_RATES); ++i) labels.push_back(std::to_string(PAGE_TURN_RATES[i]));
      overlayPopup.show(StrId::STR_AUTO_TURN_PAGES_PER_MIN, labels, autoTurnOption, [this](int idx) {
        autoTurnOption = idx;
        toggleAutoPageTurn(static_cast<uint8_t>(PAGE_TURN_RATES[idx]));
      });
      paintOverlayPopup();
      return;
    }
    case MA::IMAGE_SCALING: {
      // A plain on/off-style row like the frontlight one: one tap cycles, no
      // picker. The value only reaches the page when the overlay closes, so the
      // row repaints the panel over the page snapshot instead of re-rendering
      // the page (which would decode the image twice in a row).
      const uint8_t current =
          SETTINGS.imageScaling < CrossPointSettings::IMAGE_SCALING_COUNT ? SETTINGS.imageScaling : 0;
      const uint8_t next = static_cast<uint8_t>((current + 1) % CrossPointSettings::IMAGE_SCALING_COUNT);
      SETTINGS.imageScaling = next;
      SETTINGS.saveToFile();
      imageScalingDirty = true;
      LOG_INF("ERS", "Image scaling -> %s",
              next == CrossPointSettings::IMAGE_SCALING_BILINEAR ? "bilinear" : "nearest");
      RenderLock lock;  // the render task shares the framebuffer
      if (overlayPageStored) {
        // Clean page back first (the sheet's old value text is not
        // background-filled), then re-snapshot it and lay the panel on top.
        renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
        overlayPageStored = renderer.storeBwBuffer();
      }
      renderOverlay();
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      return;
    }
    case MA::NIGHT_MODE:
      SETTINGS.screenInverted = SETTINGS.screenInverted == 0 ? 1 : 0;
      SETTINGS.saveToFile();
      discardOverlayPage();
      requestUpdate();
      return;
#ifdef SAMOS_PRODUCT
    case MA::ZH_CONVERT: {
      // One tap cycles Original -> Traditional -> Simplified; the page
      // beneath re-renders with the display-layer conversion applied.
      SETTINGS.samZhConvertMode = static_cast<uint8_t>((SETTINGS.samZhConvertMode + 1) % 3);
      SETTINGS.saveToFile();
      if (SETTINGS.samZhConvertMode != 0) sam::loadZhConvertTables();
      zh_convert_set_mode(static_cast<zh_convert_mode_t>(SETTINGS.samZhConvertMode));
      discardOverlayPage();
      requestUpdate();
      return;
    }
    case MA::VERTICAL_TEXT: {
      SETTINGS.samReaderVertical = SETTINGS.samReaderVertical ? 0 : 1;
      SETTINGS.saveToFile();
      applyVerticalChangeIfNeeded();
      discardOverlayPage();
      requestUpdate();
      return;
    }
#endif
    case MA::FRONTLIGHT: {
      const bool lightOn = !Frontlight.isOn();
      Frontlight.setOn(lightOn);
      SETTINGS.frontlightOn = lightOn ? 1 : 0;
      SETTINGS.saveToFile();
      {
        RenderLock lock;  // the render task shares the framebuffer
        renderOverlay();
        renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      }
      return;
    }
    default:
      break;
  }
  // Leaf actions open their own screen / perform the action; close the overlay first.
  overlay = Overlay::None;
  if (action == MA::GO_TO_PERCENT && overlayPageStored) {
    // The percent dialog is a popup over the current frame: wipe the toolbar
    // chrome back to the clean page first so the dialog draws over the page,
    // not the sheet. No refresh push — the dialog's first frame carries it.
    RenderLock lock;
    settleOverlayRefresh();
    renderer.restoreBwBuffer(/*resyncPanelBaseline=*/false);
    overlayPageStored = false;
  } else {
    discardOverlayPage();
  }
  if (action == MA::TOGGLE_BOOKMARK) {
    // No child activity here to trigger the re-render the list menu relies on:
    // show the same confirmation popup the long-press path does.
    addBookmark();
    showBookmarkMessage = true;
    bookmarkMessageTime = millis();
    requestUpdate();
    return;
  }
  onReaderMenuConfirm(action);
  // Actions that neither open a screen nor leave the reader (a sync with no
  // credentials, say) would otherwise leave the closed panel on screen.
  if (action != MA::GO_HOME && action != MA::DELETE_CACHE) requestUpdate();
}

void EpubReaderActivity::navigateToHref(const std::string& hrefStr, const bool savePosition) {
  if (!epub) return;

  if (savePosition && section && footnoteDepth < MAX_FOOTNOTE_DEPTH) {
    savedPositions[footnoteDepth] = {currentSpineIndex, section->currentPage, currentPageVisibleOffset};
    footnoteDepth++;
    LOG_DBG("ERS", "Saved position [%d]: spine %d, page %d", footnoteDepth, currentSpineIndex, section->currentPage);
  }

  std::string anchor;
  const auto hashPos = hrefStr.find('#');
  if (hashPos != std::string::npos && hashPos + 1 < hrefStr.size()) {
    // Anchor ids in the section map are the raw id/name values; a link
    // href may percent-encode them.
    anchor = FsHelpers::decodeUriEscapes(hrefStr.substr(hashPos + 1));
  }

  bool sameFile = !hrefStr.empty() && hrefStr[0] == '#';
  int targetSpineIndex = sameFile ? currentSpineIndex : epub->resolveHrefToSpineIndex(hrefStr);

  if (targetSpineIndex < 0) {
    LOG_DBG("ERS", "Could not resolve href: %s", hrefStr.c_str());
    return;
  }

  if (savePosition) {
    // Full: drop the oldest entry so Back always returns from the newest jump.
    if (footnoteDepth == MAX_FOOTNOTE_DEPTH) {
      std::copy(savedPositions + 1, savedPositions + MAX_FOOTNOTE_DEPTH, savedPositions);
      footnoteDepth--;
    }
    // A child screen (menu, footnote list) may have released the section;
    // nextPageNumber then holds the page it was on.
    const int page = section ? section->currentPage : nextPageNumber;
    savedPositions[footnoteDepth] = {currentSpineIndex, page};
    footnoteDepth++;
    LOG_DBG("ERS", "Saved position [%d]: spine %d, page %d", footnoteDepth, currentSpineIndex, page);
  }

  {
    RenderLock lock;
    clearPendingWatermarkTurns();  // link/footnote jump supersedes queued turns
    beginExplicitJump();
    pendingPercentJump = false;
    pendingOffsetJump.reset();
    pendingPageJump.reset();
    const bool keepSection = section && targetSpineIndex == currentSpineIndex;
    pendingAnchor = std::move(anchor);
    if (pendingAnchor.empty()) pendingPageJump = 0;  // spine-start target
    currentSpineIndex = targetSpineIndex;
    nextPageNumber = 0;
    if (!keepSection) section.reset();
  }
  requestUpdate();
  LOG_DBG("ERS", "Navigated to spine %d for href: %s", targetSpineIndex, hrefStr.c_str());
}

void EpubReaderActivity::saveLinkStack() const {
  // [depth] then depth x (spine u16 LE, page u16 LE)
  uint8_t data[1 + MAX_FOOTNOTE_DEPTH * 4];
  size_t size = 0;
  data[size++] = static_cast<uint8_t>(footnoteDepth);
  for (int i = 0; i < footnoteDepth; i++) {
    const SavedPosition& pos = savedPositions[i];
    data[size++] = pos.spineIndex & 0xFF;
    data[size++] = (pos.spineIndex >> 8) & 0xFF;
    data[size++] = pos.pageNumber & 0xFF;
    data[size++] = (pos.pageNumber >> 8) & 0xFF;
  }
  HalFile f;
  if (!Storage.openFileForWrite("ERS", epub->getCachePath() + "/links.bin", f)) return;
  if (f.write(data, size) != size) LOG_ERR("ERS", "Failed to write link stack");
}

void EpubReaderActivity::loadLinkStack() {
  const std::string path = epub->getCachePath() + "/links.bin";
  if (!Storage.exists(path.c_str())) return;
  {
    HalFile f;
    uint8_t data[1 + MAX_FOOTNOTE_DEPTH * 4];
    if (Storage.openFileForRead("ERS", path, f)) {
      const int size = f.read(data, sizeof(data));
      const int depth = size > 0 ? data[0] : 0;
      if (depth >= 1 && depth <= MAX_FOOTNOTE_DEPTH && size == 1 + depth * 4) {
        const int spineCount = epub->getSpineItemsCount();
        bool valid = true;
        for (int i = 0; i < depth; i++) {
          const uint8_t* p = data + 1 + i * 4;
          savedPositions[i] = {p[0] | (p[1] << 8), p[2] | (p[3] << 8)};
          valid = valid && savedPositions[i].spineIndex < spineCount;
        }
        if (valid) {
          footnoteDepth = depth;
          LOG_DBG("ERS", "Loaded link stack, depth %d", depth);
        }
      }
    }
  }
  // Consumed once: a later exit rewrites it, and an unclean shutdown must not
  // resurrect a stale stack.
  Storage.remove(path.c_str());
}

void EpubReaderActivity::restoreSavedPosition() {
  if (footnoteDepth <= 0) return;
  footnoteDepth--;
  const auto& pos = savedPositions[footnoteDepth];
  LOG_DBG("ERS", "Restoring position [%d]: spine %d, page %d", footnoteDepth, pos.spineIndex, pos.pageNumber);

  {
    RenderLock lock;
    clearPendingWatermarkTurns();
    beginExplicitJump();
    const bool keepSection = section && pos.spineIndex == currentSpineIndex;
    currentSpineIndex = pos.spineIndex;
    nextPageNumber = pos.pageNumber;
    pendingAnchor.clear();
    pendingPercentJump = false;
    percentJumpHasOrigin_ = false;
    pendingPageJump.reset();
    pendingOffsetJump = pos.visibleTextOffset;
    if (!pendingOffsetJump.has_value()) {
      pendingPageJump = static_cast<uint16_t>(std::min(std::max(0, pos.pageNumber), 60000));
    }
    if (!keepSection) section.reset();
  }
  requestUpdate();
}

void EpubReaderActivity::loadCachedBookmarks() {
  if (!epub) {
    RenderLock lock;
    cachedBookmarks.clear();
    currentPageBookmarked = false;
    return;
  }

  // Load into a local vector first (SD + JSON parse, no lock held), then swap
  // it in under the RenderLock. The render task reads cachedBookmarks in
  // renderBook()/renderOverlay() under that lock; clearing and refilling the
  // live vector here without it let a concurrent render iterate a vector
  // being reallocated underneath it.
  std::vector<BookmarkEntry> loaded;
  loaded.reserve(initialBookmarkCacheCapacity);
  BookmarkFile::load(epub->getPath(), loaded);
  {
    RenderLock lock;
    cachedBookmarks.swap(loaded);
  }
  updateBookmarkFlag();
}

void EpubReaderActivity::addBookmark() {
  clearPendingWatermarkTurns();  // a deliberate stay-on-this-page action drops queued turns
  if (!section || !epub) return;
  LOG_DBG("ERS", "Toggle bookmark at spine %d, page %d", currentSpineIndex, section ? section->currentPage : -1);
  int currentPage;
  int pageCount;
  {
    RenderLock lock;
    pageCount = section->estimatedTotalPages();
    currentPage = section->currentPage;
  }

  SavedProgressPosition progress = ProgressMapper::toSavedProgress(epub, getCurrentPosition());
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, currentPage, pageCount);

  // Build the candidate entry BEFORE touching the live list: the page-text
  // and offset reads are SD I/O and must not run under the RenderLock (the
  // render task would stall behind them), and must not run while the live
  // vector is half-mutated either.
  BookmarkEntry entry;
  entry.percentage = progress.percentage;
  entry.xpath = progress.xpath;
  entry.computedSpineIndex = currentSpineIndex;
  entry.computedChapterPageCount = pageCount;
  entry.computedChapterProgress = currentPage;
  entry.spineLayoutVersion = (Txt::isTxtOrMd(epub->getPath()) && epub->getSpineItemsCount() > 1) ? 1 : 0;
  {
    std::string pageText;
    if (currentPage >= 0 && currentPage < pageCount) {
      pageText = section->getTextFromSectionFile();
    }
    entry.summary = BookmarkUtil::sanitizeBookmarkSummary(pageText);
    const std::optional<uint32_t> offset =
        currentPageVisibleOffset.has_value() ? currentPageVisibleOffset
        : (currentPage >= 0 && currentPage < section->pageCount)
            ? section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))
            : std::nullopt;
    if (offset.has_value()) {
      entry.visibleTextOffset = *offset;
      entry.hasVisibleTextOffset = true;
    }
  }

  // Mutate the live list only under the RenderLock (the render task iterates
  // it in updateBookmarkFlag()/bookmarkRowName() under the same lock), then
  // snapshot it for the SD save so the write itself holds no lock. The
  // snapshot copy is bounded by BookmarkFile's entry cap and is typically a
  // handful of entries; it replaces holding the render lock across a
  // multi-step FAT write/rename.
  std::vector<BookmarkEntry> snapshot;
  {
    RenderLock lock;
    const size_t bookmarkCountBeforeToggle = cachedBookmarks.size();
    cachedBookmarks.erase(std::remove_if(cachedBookmarks.begin(), cachedBookmarks.end(),
                                         [&](const BookmarkEntry& b) {
                                           return bookmarkMatchesProgress(b, currentSpineIndex, currentPage, pageCount,
                                                                          pageRange);
                                         }),
                          cachedBookmarks.end());
    if (cachedBookmarks.size() != bookmarkCountBeforeToggle) {
      bookmarkRemoved = true;
      currentPageBookmarked = false;
    } else {
      cachedBookmarks.insert(cachedBookmarks.begin(), entry);
      bookmarkRemoved = false;
      currentPageBookmarked = true;
    }
    snapshot = cachedBookmarks;
  }

  if (!BookmarkFile::save(epub->getPath(), snapshot)) {
    LOG_ERR("ERS", "Failed to save bookmarks");
  }
  requestUpdate();
}

void EpubReaderActivity::updateBookmarkFlag() {
  // Self-locking (recursive): callers include the render task (already
  // holding the lock) and loop-task result handlers (not holding it), and
  // cachedBookmarks/section must not be read while the other task mutates
  // them in addBookmark()/loadCachedBookmarks().
  RenderLock lock;
  if (!section || !epub || cachedBookmarks.empty()) {
    currentPageBookmarked = false;
    return;
  }
  const int pageCount = section->estimatedTotalPages();
  const ProgressRange pageRange = getPageProgressRange(epub, currentSpineIndex, section->currentPage, pageCount);
  currentPageBookmarked = std::any_of(cachedBookmarks.begin(), cachedBookmarks.end(), [&](const BookmarkEntry& b) {
    return bookmarkMatchesProgress(b, currentSpineIndex, section->currentPage, pageCount, pageRange);
  });
}

ScreenshotInfo EpubReaderActivity::getScreenshotInfo() const {
  ScreenshotInfo info;
  info.readerType = ScreenshotInfo::ReaderType::Epub;
  if (epub) {
    snprintf(info.title, sizeof(info.title), "%s", epub->getTitle().c_str());
    info.spineIndex = currentSpineIndex;
  }
  if (section) {
    info.currentPage = section->currentPage + 1;
    info.totalPages = section->estimatedTotalPages();
    if (epub && epub->getBookSize() > 0 && info.totalPages > 0) {
      const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(info.totalPages);
      int pct = static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 100.0f + 0.5f);
      if (pct < 0) pct = 0;
      if (pct > 100) pct = 100;
      info.progressPercent = pct;
    }
  }
  return info;
}

int EpubReaderActivity::getProgressBasisPoints() const {
  if (isAtEndOfBook()) return 10000;
  if (!epub || !section || epub->getBookSize() == 0) return getProgressPercent() * 100;
  const int totalPages = section->estimatedTotalPages();
  if (totalPages <= 0) return getProgressPercent() * 100;
  const float chapterProgress = static_cast<float>(section->currentPage) / static_cast<float>(totalPages);
  const int basisPoints =
      static_cast<int>(epub->calculateProgress(currentSpineIndex, chapterProgress) * 10000.0f + 0.5f);
  return std::clamp(basisPoints, 0, 10000);
}

CrossPointPosition EpubReaderActivity::getCurrentPosition() const {
  const int currentPage = section ? section->currentPage : nextPageNumber;
  const int totalPages = section ? section->estimatedTotalPages() : cachedChapterTotalPageCount;
  std::optional<uint16_t> paragraphIndex;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    const uint16_t paragraphPage =
        currentPage > 0 ? static_cast<uint16_t>(currentPage - 1) : static_cast<uint16_t>(currentPage);
    if (const auto pIdx = section->getParagraphIndexForPage(paragraphPage)) {
      paragraphIndex = *pIdx;
    }
  }

  CrossPointPosition localPos = {currentSpineIndex, currentPage, totalPages};
  localPos.hasResolvedSpineIndex = true;
  localPos.hasMappedPage = true;
  if (section && currentPage >= 0 && currentPage < section->pageCount) {
    if (const auto offset = section->getVisibleTextOffsetForPage(static_cast<uint16_t>(currentPage))) {
      localPos.visibleTextOffset = *offset;
      localPos.hasVisibleTextOffset = true;
    }
  }
  if (paragraphIndex.has_value()) {
    localPos.paragraphIndex = *paragraphIndex;
    localPos.hasParagraphIndex = true;
  }
  return localPos;
}
