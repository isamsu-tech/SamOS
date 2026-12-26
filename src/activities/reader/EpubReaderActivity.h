#pragma once

#include <Epub.h>
#include <Epub/FootnoteEntry.h>
#include <Epub/Page.h>
#include <Epub/PageLink.h>
#include <Epub/Section.h>

#include <atomic>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "BookmarkEntry.h"
#include "ChapterPosition.h"
#include "EpubReaderMenuActivity.h"
#include "ProgressMapper.h"
#include "ReaderActivity.h"
#include "ReaderFontPreview.h"
#include "ReaderPageCache.h"
#include "ReaderToolbarUi.h"
#include "components/OptionPopup.h"

// Idle next/previous-page pre-render cache. Born on Read Pico; SamOS on the
// Metalio panel (800x480, 48,000 B/plane, 8 MB PSRAM) reuses it: two slots
// of base+LSB+MSB+stash = 8 x 48,000 = 384,000 B of PSRAM, allocated lazily
// at idle and freed in onExit(). The Metalio grayscale path is tiled
// (strip uploads), so its hit path writes the cached planes as strips
// instead of re-rendering them (see renderContents()).
#define SAM_READER_PAGE_CACHE (FREEINK_DEVICE_READPICO || (defined(SAMOS_PRODUCT) && FREEINK_DEVICE_METALIO_EINK4))

class EpubReaderActivity final : public ReaderActivity {
  std::shared_ptr<Epub> epub;
  std::unique_ptr<Section> section = nullptr;
  int currentSpineIndex = 0;
  int nextPageNumber = 0;
  std::optional<uint16_t> pendingPageJump;
  std::string pendingAnchor;
  int cachedSpineIndex = 0;
  int cachedChapterTotalPageCount = 0;
  std::optional<uint32_t> cachedVisibleTextOffset;
  std::optional<uint32_t> currentPageVisibleOffset;
  std::optional<uint32_t> pendingOffsetJump;
  unsigned long lastPageTurnTime = 0UL;
  unsigned long pageTurnDuration = 0UL;
  uint8_t pageTurnRate = 15;
  int8_t pendingManualTurn = 0;
  // Forward page-turn intent held at the partial-build watermark: the next
  // page does not exist yet, so the turn used to be discarded and the reader
  // had to press again once the background build caught up. Queue a bounded
  // number of held turns instead and fire them as pages become readable.
  // Any reverse turn, jump, menu/overlay, or leaving the reader clears the
  // queue (clearPendingWatermarkTurns), and the recorded spine/page must
  // still match when a queued turn fires, so a stale intent cannot flip a
  // page the reader has since navigated away from. The expiry bounds how
  // long after the last held press a page may still turn by itself.
  static constexpr int MAX_PENDING_WATERMARK_TURNS = 3;
  static constexpr unsigned long PENDING_WATERMARK_TURN_EXPIRY_MS = 60000;
  // v2.5: a queued turn must never wait on the background build alone.
  // v2.4 removed the old guaranteed-progress path (press at the watermark
  // -> foreground extension build in renderBook) and replaced it with
  // background-only extension, so any background starvation (held input
  // yielding every slice, heap gate paused, RenderLock contention) left
  // the reader stuck at the watermark until the intent expired. v2.5
  // escalated to that foreground build after a 2 s wait -- still up to
  // 2 s worse than v2.3 on every watermark turn, which is exactly the
  // "jump then flip" path the user reported slower. v2.6 rollback:
  // escalate immediately (0 ms), i.e. a press at the watermark
  // foreground-builds the extension at once, the v2.3 behavior. The
  // queue itself stays: the intent is recorded, bounded, and fires
  // across the spine boundary / once readable, never silently dropped.
  static constexpr unsigned long PENDING_WATERMARK_FOREGROUND_MS = 0;
  static constexpr unsigned long PENDING_WATERMARK_FOREGROUND_HEAP_PAUSED_MS = 0;
  int8_t pendingWatermarkTurns_ = 0;
  int pendingWatermarkSpine_ = -1;
  int pendingWatermarkPage_ = -1;
  unsigned long pendingWatermarkAtMs_ = 0;
  // When the current queue started waiting for its next page (not refreshed
  // by repeat presses, unlike pendingWatermarkAtMs_): drives escalation.
  unsigned long pendingWatermarkSinceMs_ = 0;
  // Set when a fresh section lands (chapter/percent/anchor jump, next
  // chapter, reopen). v2.4 used it to start the partial extension build a
  // full lookahead window (48 pages) before the watermark; on a large
  // spine that starts a catch-up re-layout of the WHOLE watermark from
  // page 0 the moment a small jump lands 16-48 pages short of it,
  // competing with every render/turn and leaving the reader waiting at
  // the watermark for O(watermark) background slices -- worse than v2.3,
  // which only started 15 pages out. v2.5 keeps the early start only
  // when the watermark itself is small (catch-up cost bounded by the
  // window); see needsPartialRebuild(). Cleared once the window is
  // satisfied; see updateChapterBuild().
  bool prebuildAfterJump_ = false;
  void clearPendingWatermarkTurns();
  // Fire one queued watermark turn if its page is now readable. Returns
  // true when a turn happened (caller re-renders).
  bool consumePendingWatermarkTurn();
  // Any input edge/held state this frame. Non-consuming polls only. Used
  // where held state genuinely matters (idle prewarm); NOT for gating the
  // background build or a queued watermark turn -- v2.4 did that, and a
  // finger/key simply held down (the natural "waiting" posture at the
  // watermark) starved the build and the queued turn indefinitely.
  bool readerInputPending() const;
  // Input edges only (press/release/tap/swipe/home action, queued manual
  // turn): one frame each, so yielding to them can never starve the
  // background build, while a fresh press still beats a build slice and
  // a reverse press still wins over a queued forward turn.
  bool readerInputEdgePending() const;
  bool pendingPercentJump = false;
  float pendingSpineProgress = 0.0f;
  // Foreground builds (percent jump, first page of a chapter, and a page
  // turn that outran the build watermark) run on the render task while
  // loop() (main task) owns input: loop() sets the cancel flag on
  // Back/touch and swallows other input until the build lands, so nothing
  // mutates the section under the builder. The origin is where a cancelled
  // percent jump returns to.
  std::atomic<bool> foregroundBuildActive_{false};
  std::atomic<bool> foregroundBuildCancel_{false};
  // When the build was armed (before startBuild's zip inflation, which the
  // cancel grace counts from).
  std::atomic<unsigned long> foregroundBuildStartMs_{0};
  // loop()-owned: a Back press that cancelled a foreground build must not
  // have its release re-read as back navigation once the build lands.
  bool ignoreBackReleaseAfterBuild_ = false;
  unsigned long ignoreBackReleaseUntilMs_ = 0;
  bool percentJumpHasOrigin_ = false;
  int percentJumpOriginSpine_ = 0;
  int percentJumpOriginPage_ = 0;
  // A percent jump stops its foreground build at the target fraction; the
  // rest of the spine then finishes in the background (updateChapterBuild)
  // instead of leaving a paused parser alive indefinitely, which would
  // defer Bluetooth start (deferBluetoothStart) for the whole session.
  bool finishPercentBuildInBackground_ = false;
  bool pendingScreenshot = false;
  bool pendingSyncSaveError = false;
  bool pendingSyncLaunchError = false;
  uint8_t pageLoadRetryCount = 0;
  static constexpr uint8_t MAX_PAGE_LOAD_RETRIES = 3;
  bool skipNextButtonCheck = false;
  bool automaticPageTurnActive = false;
  bool showBookmarkMessage = false;
  bool showDictionaryMessage = false;
  unsigned long dictionaryMessageTime = 0UL;
  bool currentPageBookmarked = false;
  int idlePrewarmSpine = -1;
  int idlePrewarmPage = -1;
  unsigned long lastRenderCompleteMs = 0;

#if SAM_READER_PAGE_CACHE
  // Two slots of four reusable PSRAM frames each (~812 KiB total); too large for
  // the render task's stack. The activity owns them and releases them in onExit().
  //
  // Two slots because the cache only pays off for the page the reader actually turns
  // to, and a reader turns both ways. With one slot the build could only ever cover
  // currentPage + 1, so every backward turn was a guaranteed miss -- measured: a
  // session that alternated directions hit once in eight turns, while one that mostly
  // advanced hit four in six. Slot 0 is the forward page (+1), slot 1 the backward
  // one (-1); a human reading pace leaves room to build both (each takes ~700 ms).
  static constexpr int kPageCacheSlots = 2;
  memory::ByteBuffer pageCacheBase_[kPageCacheSlots];
  memory::ByteBuffer pageCacheLsb_[kPageCacheSlots];
  memory::ByteBuffer pageCacheMsb_[kPageCacheSlots];
  memory::ByteBuffer pageCacheStash_[kPageCacheSlots];
  // SamOS: a finished 16-level page (4bpp) for slots built on the native path.
  memory::ByteBuffer pageCache16_[kPageCacheSlots];
  bool pageCacheIs16_[kPageCacheSlots] = {};
  ReaderPageCache pageCache_[kPageCacheSlots];
  // The decoded Page objects the idle build already loaded for each slot,
  // retained (heap permitting) so the turn itself does not re-open the
  // section file and re-deserialize the page it is about to show. Keyed by
  // the same ReaderPageCacheKey as the pixel slot; a mismatch discards.
  std::unique_ptr<Page> prefetchedPage_[kPageCacheSlots];
  ReaderPageCacheKey prefetchedKey_[kPageCacheSlots];
  bool prefetchedValid_[kPageCacheSlots] = {};
  // Which slot the hit test matched, so the three plane copies in renderContents()
  // read the same slot the test looked at rather than assuming slot 0.
  int pageCacheLiveSlot_ = 0;
  ReaderPageCacheKey renderedPageKey_;
  uint32_t sectionGeneration_ = 0;
  uint32_t renderEpoch_ = 0;
  bool pageCacheFailed_ = false;
#ifdef ENABLE_CHINESE_VERSION
  uint32_t pageCacheMissingCodepoint_[kPageCacheSlots] = {};
#endif

  bool pageCacheEligible() const;
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
  bool nativeGray16Page(const Page& page) const;
#endif
  ReaderPageCacheKey pageCacheKey(int page, int top, int right, int bottom, int left) const;
  uint32_t idleRenderDelayMs() const override;
  void renderIdle(uint32_t generation) override;
  // Build one page into one cache slot; only called from renderIdle().
  bool buildPageCacheSlot(int slot, const ReaderPageCacheKey& key, uint32_t generation, Section* source = nullptr);
#if FREEINK_DEVICE_READPICO && defined(SAMOS_LEGACY_PRODUCT)
  void prefetchNextChapter(const ReaderPageCacheKey& layout, uint32_t generation);
#endif
  void freePageCache();
#endif

  bool bookmarkRemoved = false;
  std::vector<BookmarkEntry> cachedBookmarks;
  bool recentsEntryRemoved = false;
  unsigned long bookmarkMessageTime = 0UL;
  bool pendingReadFolderMove = false;

#ifdef ENABLE_CHINESE_VERSION
  std::atomic<uint32_t> pendingMissingChineseCodepoint_{0};
  char wereadBookId_[64] = {};
  bool clearInitialProgressAfterSave_ = false;
  bool maybeOfferCompleteChineseFont();
#endif

  // Toolbar reader menu (SETTINGS.readerMenuStyle == READER_MENU_TOOLBAR): drawn
  // over the page instead of pushing the full-screen list menu. Select opens the
  // Toolbar; its tools open the Contents/Text/More bottom-sheet panels.
  // Bookmarks shares tool 0 with Contents: the two are segments of one panel.
  enum class Overlay { None, Toolbar, Contents, Bookmarks, Text, More };
  Overlay overlay = Overlay::None;
  int focusedTool = 0;  // toolbar tool focus: 0=Contents, 1=Text, 2=More
  int panelIndex = 0;   // selected row within the active panel
  // Panel list navigation: a tap steps one row, a hold jumps PANEL_HOLD_STEP rows in one go
  // (a contents list runs to hundreds of chapters). One jump per hold, not a repeat -- every
  // step repaints the panel, so repeating is bounded by the e-ink refresh anyway and reads as
  // sluggish. True once a hold has jumped, so the release that ends it is swallowed.
  static constexpr unsigned long PANEL_HOLD_MS = 1500;
  static constexpr int PANEL_HOLD_STEP = 10;
  bool panelHoldJumped = false;
  // Whether the panel draws its cursor row. Button boards always do; touch
  // boards only once a button has moved it, so a tapped row is not left inverted.
  bool panelCursorShown = false;
  // FreeInkUI chrome + tap targets for the overlay; created when it opens,
  // released when it closes.
  std::unique_ptr<ReaderToolbarUi> toolbarUi;
  // Modal option picker over the panel (same component the Settings screens
  // use), for enum rows: font size / line spacing / alignment / orientation /
  // auto page turn. Toggle rows stay one-tap toggles, as in Settings.
  OptionPopup overlayPopup{true};
  ReaderFontPreview fontPreview;
  enum class FontPromptState { Idle, Asking, Accepted, TooLarge };
  FontPromptState fontPromptState = FontPromptState::Idle;
  unsigned long fontNoticeStartedAt = 0;
  bool fontPromptWaitForBackRelease = false;
  // True while a clean-page snapshot (renderer.storeBwBuffer) backs the open
  // overlay, letting panel->toolbar steps restore the page without a full
  // re-render. Discarded on close / whenever the page under the overlay changes.
  bool overlayPageStored = false;
  // True while a deferred overlay chrome refresh (pushOverlayRefresh) may still
  // be running on the panel. settleOverlayRefresh() must run before the
  // framebuffer is touched or another differential refresh is pushed.
  bool overlayRefreshPending = false;
  void pushOverlayRefresh();
  void settleOverlayRefresh();
  // The More panel's image-scaling row is a one-tap toggle that deliberately
  // does NOT re-render the page: the overlay page snapshot was decoded with the
  // old filter, so it is dropped on close and the page re-decodes once there.
  bool imageScalingDirty = false;
  int autoTurnOption = 0;  // current auto page-turn rate index (More panel)
  std::vector<EpubReaderMenuActivity::MenuItem> moreItems;

  // Footnote support
  FootnoteList currentPageFootnotes;
  PageLinkList currentPageLinks;
  int currentPageLinkMarginLeft = 0;
  int currentPageLinkMarginTop = 0;
  struct SavedPosition {
    int spineIndex;
    int pageNumber;
    // Fixed-size return stack; offsets survive session CSS fallback without heap storage.
    std::optional<uint32_t> visibleTextOffset;
  };
  static constexpr int MAX_FOOTNOTE_DEPTH = 3;
  SavedPosition savedPositions[MAX_FOOTNOTE_DEPTH] = {};
  int footnoteDepth = 0;
  // The back-stack outlives the reader (sleep, home) in links.bin so Back
  // still returns to where a followed link was tapped.
  void saveLinkStack() const;
  void loadLinkStack();

  uint16_t buildViewportWidth = 0;
  uint16_t buildViewportHeight = 0;

  int lastSavedSpineIndex = -1;
  int lastSavedPage = -1;
  int lastSavedPageCount = -1;

  static constexpr int BUILD_PAGES_PER_CHUNK = 8;
  // Cap only: background ticks are time-sliced (BACKGROUND_BUILD_TICK_MS),
  // so a tick lays out as many pages as fit in the slice, up to this many.
  static constexpr int BACKGROUND_BUILD_PAGES_PER_TICK = 16;
  static constexpr unsigned long BACKGROUND_BUILD_TICK_MS = 20;
  // Foreground indexing guard, shared by the percent jump and the
  // page-turn/chapter-open builds: a watermark that stops moving for this
  // long is hung, so the build stops and the reader lands on the furthest
  // page actually built instead of freezing on the indexing popup.
  // v2.7 removed the absolute cap because a far jump in a single-spine
  // book legitimately re-laid the whole prefix and the cap read as
  // "indexing failed". v3.6 bounds the foreground again, but differently:
  // TXT is chapter-spined (a chapter jump builds one chapter, well inside
  // the budget), and for a giant single-spine EPUB the budget expiry is
  // not a failure -- the reader immediately shows the furthest built page
  // while the same build continues in the background and auto-lands on
  // the target (unresolvedRestore_), with saveProgress() refusing to
  // persist the fallback meanwhile. What it must never do again is hold
  // the indexing popup for minutes (10 MB book, ~5 min open) with the
  // reader unable to read anything. Back/touch still cancels outright.
  static constexpr unsigned long FOREGROUND_BUILD_STALL_MS = 15000;
  static constexpr unsigned long FOREGROUND_BUILD_BUDGET_MS = 12000;
  // Ignores the tail of the contact/press that triggered the build (e.g. a
  // long-press chapter skip still held when indexing starts). Short: a tap
  // that turned the page was already released before the build armed.
  static constexpr unsigned long FOREGROUND_BUILD_CANCEL_GRACE_MS = 300;
  static constexpr size_t BACKGROUND_BUILD_MIN_FREE_HEAP = 32 * 1024;
  static constexpr size_t BACKGROUND_BUILD_MIN_MAX_ALLOC = 16 * 1024;
  // Requires the render lock; heap admission is checked separately by the build tick.
  bool backgroundBuildWanted() const;
  bool buildTickHeapGate();
  void prepareChapterBuild();
  bool needsPartialRebuild() const;
  bool updateChapterBuild();
  bool stylesDisabledForSession_ = false;
  int renderedSpineIndex_ = -1;
  int failedBuildSpine_ = -1;
  Section::BuildError failedBuildError_ = Section::BuildError::None;
  ReaderRenderSpec effectiveRenderSpec(uint16_t width, uint16_t height) const;
  bool handleBuildFailure(const char* stage, Section::BuildError error);
  // Chunked foreground build with progress popup, Back/touch cancel and a
  // no-progress stall timeout. Builds one page at a time until the target is
  // readable: an anchor (pendingAnchor) resolved, a visible-text offset
  // reached, or pageCount past targetPage. StoppedEarly means cancel or
  // timeout with the build left alive for the background; the caller lands
  // on the furthest built page. Failed leaves section->buildError() set.
  // Cancelled is split from StoppedEarly (timeout/stall): a user-cancelled
  // jump must not be retained and landed on later by the background build.
  enum class ForegroundBuildResult { Reached, StoppedEarly, Cancelled, Failed };
  // Arm before startBuild so loop()'s gate swallows/cancels input during
  // zip inflation too, not only between layout chunks.
  void armForegroundBuild();
  void disarmForegroundBuild();
  ForegroundBuildResult runForegroundBuild(const char* stage, int targetPage,
                                           const std::optional<uint32_t>& offsetJump, bool popupAlreadyShown);
  bool buildHeapPaused = false;
  // Font caches already shed for the current heap-pause episode, so the
  // gate does not thrash them on every loop tick while still paused.
  bool buildHeapShedDone_ = false;
  static constexpr size_t RENDER_MIN_FREE_HEAP = 24 * 1024;
  static constexpr size_t RENDER_MIN_MAX_ALLOC = 24 * 1024;
  static constexpr int BUILD_WINDOW_AHEAD = 5;
  // Pages the background build keeps laid out ahead of the reader. The old
  // 5-page window meant a fresh large chapter/TXT spine (whose build only
  // ever ran 5 pages ahead, 2 pages per loop tick, and not at all while
  // the heap gate was paused) was outrun by a few page turns, dropping the
  // reader into a synchronous foreground build under a static indexing
  // popup. SamOS on the PSRAM Metalio panel builds far enough ahead that
  // ordinary flipping never reaches the watermark; other boards keep the
  // small window their heap/BLE budget was tuned for.
  static constexpr int BUILD_LOOKAHEAD_PAGES =
#if defined(SAMOS_PRODUCT) && FREEINK_DEVICE_METALIO_EINK4
      48;
#else
      BUILD_WINDOW_AHEAD;
#endif
  static constexpr int PARTIAL_REBUILD_START_MARGIN = 15;
  // Idle prebuild (SamOS Metalio only, where BUILD_LOOKAHEAD_PAGES is the
  // large window): while the reader sits on a page, keep extending the live
  // parser past the lookahead window -- eventually finalizing the spine --
  // so a later chapter/percent jump lands on an already-built watermark
  // instead of foreground-indexing to it. Slices run only after this much
  // input/render idle, yield on the next input edge, and stay heap-gated.
  // v3.5 (stock-speed comparison): idle prebuild DOES count as
  // backgroundBuildWanted(), so the loop neither delays 50 ms between
  // 40 ms slices nor downclocks for power saving while it runs -- that
  // duty cycle (~44% at the reduced clock, HalPowerManager
  // IDLE_POWER_SAVING_MS=3000 vs the old 4000 ms start) meant a 10 MB+
  // single-spine book effectively never finished building in the
  // background, so every far chapter/percent jump paid the prefix layout
  // in the foreground. Stock firmware avoids this by making jumps a
  // table lookup; SamOS keeps its HTML/CSS/TOC reader and instead
  // finishes the spine build once, at full speed, while the reader sits
  // on a page. Auto-sleep timing is untouched (activity time is
  // input-driven; sleep suspends the build as a partial, keeping the
  // watermark). A partial with no live parser is catch-up-started after
  // the longer idle, because that re-lays the watermark prefix.
  static constexpr unsigned long IDLE_PREBUILD_AFTER_MS = 1500;
  static constexpr unsigned long IDLE_PREBUILD_CATCHUP_AFTER_MS = 3000;
  static constexpr unsigned long IDLE_PREBUILD_TICK_MS = 40;
  static constexpr int IDLE_PREBUILD_PAGES_PER_TICK = 32;
  // v3.6: idle prebuild is capped this far ahead of the reader. Building a
  // whole giant spine at full speed while the reader sits on a page made
  // every turn/render compete with layout+SD for the rest of the session
  // (and a partial catch-up re-lays the watermark prefix from the top);
  // chapter-sized spines still finalize, and a far jump past the cap is
  // bounded by FOREGROUND_BUILD_BUDGET_MS + deferred background landing
  // instead of needing the whole book pre-laid.
  static constexpr int IDLE_PREBUILD_MAX_AHEAD_PAGES = 512;
  unsigned long lastReaderInputMs_ = 0;
  // Spine whose idle prebuild failed (OOM/IO): idle work stays off for it
  // for this reader session, instead of retrying every tick and disturbing
  // the page. Normal window/foreground builds are unaffected.
  int idlePrebuildBlockedSpine_ = -1;
  static constexpr int BUILD_POPUP_PAGE_THRESHOLD = 20;
  static constexpr size_t BUILD_POPUP_BYTE_THRESHOLD = 96 * 1024;
  static constexpr unsigned long BUILD_POPUP_DEADLINE_MS = 500;
  // Minimum spacing between indexing-progress redraws (each is a blocking
  // e-ink FAST_REFRESH); see runForegroundBuild().
  static constexpr unsigned long BUILD_POPUP_MIN_INTERVAL_MS = 700;
  bool buildPopupPending = false;
  // v2.5 progress restore / deferred jump target: re-pagination (e.g.
  // v2.4's status-bar lift
  // shrinking the viewport by 8px, invalidating every section cache)
  // makes the saved page/offset unreachable until the spine rebuilds to
  // it. If that foreground build stops early (cancel/timeout/stall, or
  // the partial-too-far landing), the reader shows a fallback early page
  // but the restore is NOT resolved: keep the saved offset/total
  // (cachedVisibleTextOffset/cachedChapterTotalPageCount), keep building
  // toward restoreTargetPage_ in the background, land on the restored
  // page when reachable, and never save the fallback page over
  // progress.bin meanwhile (that turned a displayed 10% into 0-1% on
  // open). A manual page turn/jump cancels the pending restore. The same
  // retention carries an explicit jump whose target is past a large
  // partial watermark (TXT chapter offset, page target, or a percent
  // jump whose foreground build timed out): the fallback is the last
  // readable page and the jump lands once the extension reaches it.
  bool unresolvedRestore_ = false;
  // The deferred target is an exact page (restoreTargetPage_), not an
  // offset or a ratio of cachedChapterTotalPageCount: applyDeferred-
  // Reposition() must land on it verbatim once readable.
  bool deferredExactPage_ = false;
  int restoreTargetPage_ = -1;
  // Deferred anchor jump: a chapter/link anchor the foreground build timed
  // out before reaching. Retained (with unresolvedRestore_ driving the
  // background build past the lookahead window) until the anchor is laid
  // out and landed on, the build settles without it (anchor truly absent),
  // or the reader turns a page / jumps elsewhere. Empty = none.
  std::string unresolvedAnchor_;
  // v2.7: an explicit jump (chapter/percent/bookmark/link) is in flight, or
  // its target is the deferred one above. This is what separates a jump the
  // reader just asked for from a progress restore: a forward page turn at
  // the fallback page must NOT discard an explicit jump target (v2.6 did:
  // jump timed out -> fallback near the origin -> next-page press cleared
  // the deferred target and foreground-indexed one page -> landed back at
  // the pre-jump position, "索引完跳回原本未跳位置"). The turn instead
  // accelerates the build toward the retained target. A reverse turn or a
  // new jump still supersedes it; a restore keeps the old cancel-on-turn.
  bool explicitJumpInFlight_ = false;
  bool deferredExplicitJump_ = false;
  // Bounded auto-retry for a build that failed (OOM/IO) with readable pages
  // and a retained target: handleBuildFailure() sheds font caches and lets
  // the background extension retry this many times before blocking auto
  // retry until the reader turns a page / jumps again (manual retry). The
  // fallback page stays readable throughout instead of the old dead-end
  // "索引失敗" screen whose next-page press did nothing.
  static constexpr int MAX_BUILD_FAILURE_AUTO_RETRIES = 2;
  int buildFailureRetries_ = 0;
  bool buildAutoRetryBlocked_ = false;
  void showBuildPopup(GfxRenderer& renderer, int& pagesUntilFullRefresh);
  bool applyDeferredReposition();
  void clearDeferredReposition();
  // Start an explicit jump: supersede any deferred target, mark the jump
  // explicit, and re-arm build-failure auto-retry for it.
  void beginExplicitJump();
  void rememberCurrentContentOffset();
  bool saveProgress(int spineIndex, int currentPage, int pageCount);
  bool jumpToFraction(float fraction);
  void jumpToPercent(int percent);
  void onReaderMenuConfirm(EpubReaderMenuActivity::MenuAction action);
  // Live section position, or the values cached before a child screen
  // released the section.
  ChapterPosition chapterPosition() const;
  int bookPercentFor(const ChapterPosition& position) const;
  void openReaderMenu();
  // Toolbar reader menu (see Overlay above).
  bool usesToolbarMenu() const;
  void openOverlay(Overlay target);
  void closeOverlayToPage();
  void discardOverlayPage();
  void handleOverlayInput();
  void renderOverlay();
  int currentTocIndex() const;
  std::string currentChapterTitle() const;
  // Text panel rows (font, size, line spacing, alignment, first-line indent).
  std::string textRowName(int row) const;
  std::string textRowValue(int row) const;
  void showTextRowPopup(int row);
  // Line-spacing editor chosen in the chooser popup (0 slider,
  // 1 number input); opened from loop() once the popup dismissed.
  int pendingLineSpacingEditor = -1;
  void openLineSpacingEditor(int mode);
  // Persist + re-paginate + re-render under the open panel (live preview).
  void applyTextSettingLive();
  void paintOverlayPopup();
  // Persist the reader text settings, (re)load the selected SD font, and
  // re-paginate the current chapter so changes apply without re-opening the book.
  void applyReaderTextSettings();
  void finishFontPreview();
  void handleFontPreloadPrompt();

  // More panel rows.
  void buildMoreActions();
  std::string moreRowName(int row) const;
  std::string moreRowValue(int row) const;
  void activateMoreRow(int row);
  void openFootnoteSelect(bool reopenMenuOnCancel);
  void openDictionaryWordSelect();
  bool launchKOReaderSync();
#ifdef ENABLE_CHINESE_VERSION
  bool launchWeReadSync();
#endif
  unsigned long confirmLongPressThreshold() const;
  void toggleAutoPageTurn(uint8_t requestedPageTurnRate);
  void loadCachedBookmarks();
  void addBookmark();
  void updateBookmarkFlag();
  void applyProgressChange(const ProgressChangeResult& sync);
  // Bookmarks panel rows: [add/remove this page] [each bookmark] [manage...].
  int bookmarkRowCount() const;
  std::string bookmarkRowName(int row) const;
  std::string bookmarkRowValue(int row) const;
  void activateBookmarkRow(int row);

  void navigateToHref(const std::string& href, bool savePosition = false);
  void restoreSavedPosition();

  void renderContents(std::unique_ptr<Page> page, int orientedMarginTop, int orientedMarginRight,
                      int orientedMarginBottom, int orientedMarginLeft);
  void renderStatusBar() const;
  void applyOrientation(uint8_t orientation);
  void applyInitialOrientation() override;
  // The orientation the current layout was built for. The control center's
  // orientation tile can move SETTINGS.orientation while this reader sits on
  // the activity stack, and Pop restores it without onEnter(), so the drift has
  // to be noticed here rather than assumed away.
  uint8_t appliedOrientation = 0;
#ifdef SAMOS_PRODUCT
  // SamOS vertical text (直排): the direction the current layout was built
  // for, mirroring appliedOrientation. The reader menu / Text panel change
  // SETTINGS.samReaderVertical; the drift check in loop() re-paginates
  // (keeping the visible-text offset) before the next render.
  bool appliedVertical_ = false;
  bool readerVertical() const;
  // True when a direction change was applied and a re-render is needed.
  bool applyVerticalChangeIfNeeded();
#endif
  // Chapter title/TOC lookup cache. getStatsChapterTitle() otherwise runs
  // on every page turn (saveProgress) and currentTocIndex() on every status
  // bar paint; for a book whose spine entries carry no TOC index that is a
  // full TOC scan of SD reads per turn, and for TXT it re-opens the chapter
  // index files. Keyed by spine, plus the visible offset for TXT (whose
  // chapters live inside one spine). Mutable: filled from const renders.
  mutable int titleCacheSpine_ = -2;
  mutable uint32_t titleCacheOffset_ = 0;
  mutable bool titleCacheHasOffset_ = false;
  // Page within the spine: EPUB chapters sharing one spine are told apart
  // by anchor page, so the cached chapter identity is per page there too.
  mutable int titleCachePage_ = -2;
  // Anchor -> page map of the current spine, refreshed when the build
  // watermark moves; only populated for multi-chapter spines.
  mutable std::vector<std::pair<std::string, uint16_t>> titleAnchorPages_;
  mutable int titleAnchorSpine_ = -2;
  mutable int titleAnchorBuilt_ = -1;
  // This spine's TOC candidates (index + anchor) and nearest preceding
  // entry, cached per spine: the TOC is immutable for the session, and a
  // single-spine book would otherwise rescan hundreds of SD-backed TOC
  // entries on every page turn.
  mutable std::vector<std::pair<int, std::string>> titleCandidates_;
  mutable int titleCandidatesSpine_ = -2;
  mutable int titleNearestPreceding_ = -1;
  mutable int titleCacheTocIndex_ = -1;
  mutable std::string titleCacheTitle_;
  mutable uint8_t titleCacheChapterProgress_ = 0;
  mutable bool titleCacheHasChapterProgress_ = false;
  std::string statsChapterTitle(int spineIndex, std::optional<uint32_t> visibleOffset,
                                uint8_t* chapterProgress) const;

  // Modal shown when a protected book refuses to open (loan expired /
  // date unverified); OK exits, "Sync time" (when offered) verifies the
  // clock over Wi-Fi and reopens the book.
  OptionPopup loadFailurePopup;
  // Protection error captured by loadBook() for handleLoadFailure(); the
  // failed Epub itself does not outlive loadBook().
  std::string loadProtectionError;
  bool legacyProgressPending = false;
#ifdef SAMOS_LEGACY_PRODUCT
  bool markdownProgressPending_ = false;
#endif

  bool loadBook() override;
  bool handleLoadFailure() override;
  // Wi-Fi join + SNTP for a loan whose date could not be verified, then a
  // clean re-open of the book.
  void beginLoanTimeSync();
  std::string getBookTitle() const override { return epub ? epub->getTitle() : ""; }
  std::string getBookAuthor() const override { return epub ? epub->getAuthor() : ""; }
  std::string getBookThumbBmpPath() const override { return epub ? epub->getThumbBmpPath() : ""; }
  int getProgressBasisPoints() const override;
  void renderBook() override;
  void onEndOfBookRendered() override;

 public:
  explicit EpubReaderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string bookPath,
                              bool allowFastInitialRefresh)
      : ReaderActivity("EpubReader", renderer, mappedInput, std::move(bookPath), allowFastInitialRefresh) {}
  ~EpubReaderActivity() override;

  void onExit() override;
  void loop() override;
  void render(RenderLock&& lock) override;

  bool pageTurn(bool isForward) override;
  bool skipPages(int amount) override;
  bool isAtEndOfBook() const override;
  void onReturnFromEndOfBook() override;

  bool skipLoopDelay() override;
  bool preventAutoSleep() override { return automaticPageTurnActive; }
  bool deferBluetoothStart() const override;

  ScreenshotInfo getScreenshotInfo() const override;
  CrossPointPosition getCurrentPosition() const;
};
