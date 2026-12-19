#pragma once

#include <BoardConfig.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>
#ifdef SAMOS_PRODUCT
#include <atomic>
#endif

#include "InxRecentLayout.h"
#include "RecentBooksStore.h"
#include "activities/Activity.h"
#ifdef SAMOS_PRODUCT
#include "sam/SamData.h"
#endif

#ifdef SAMOS_LEGACY_PRODUCT
#include "Memory.h"
#include "components/SamHomeUi.h"
#endif

#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
#include <cstddef>

#include "Memory.h"
#endif

struct ReadingBookStats;
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
class HalFile;
#endif

class InxRecentActivity final : public Activity {
  enum class CoverCacheState : uint8_t { Unchecked, Ready, Missing, Unavailable };
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  enum class CoverCacheLoadResult : uint8_t { Loaded, Stream, Invalid };

  struct CoverRamCache {
    memory::ByteBuffer bytes;
    size_t size = 0;
    bool attempted = false;
  };

  static constexpr size_t MAX_CACHED_COVER_FILE_BYTES = 64 * 1024;
  static constexpr size_t MAX_COVER_CACHE_BYTES = 512 * 1024;
  static constexpr size_t COVER_CACHE_MAX_ALLOC_RESERVE = 8 * 1024;
#endif

  const std::vector<RecentBook>* books = nullptr;
  std::array<const ReadingBookStats*, RecentBooksStore::MAX_RECENT_BOOKS> bookStats{};
  std::array<CoverCacheState, RecentBooksStore::MAX_RECENT_BOOKS> targetCoverStates{};
  std::array<CoverCacheState, RecentBooksStore::MAX_RECENT_BOOKS> fallbackCoverStates{};
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  std::array<CoverRamCache, RecentBooksStore::MAX_RECENT_BOOKS> targetCoverCaches{};
  std::array<CoverRamCache, RecentBooksStore::MAX_RECENT_BOOKS> fallbackCoverCaches{};
  size_t cachedCoverBytes = 0;
#endif
  int selected = 0;
  int thumbnailHeight = 0;
#ifdef SAMOS_LEGACY_PRODUCT
  std::unique_ptr<SamHomeUi> samHome;
#endif

  InxRecentLayout layout() const;
  Rect contentRect() const;
  const ReadingBookStats* statsAt(int index) const;
  int indexFromPoint(int x, int y) const;
  void openSelected();
  void setThumbnailHeight(int displayHeight);
#if defined(BOARD_HAS_PSRAM) && !defined(SIMULATOR) && !defined(CROSSPOINT_EMULATED)
  void clearCoverCaches();
  CoverCacheLoadResult tryLoadCoverCache(HalFile& file, CoverRamCache& cache);
  bool tryDrawBookCover(const std::string& path, const Rect& bounds, CoverCacheState& state, CoverRamCache& cache);
#else
  bool tryDrawBookCover(const std::string& path, const Rect& bounds, CoverCacheState& state);
#endif
  bool drawBookCover(int bookIndex, const Rect& bounds);
  bool prepareNextMissingCover();

#ifdef SAMOS_PRODUCT
  // SamOS home (home-mockup): focus ring over Wi-Fi / page turner / music /
  // recorder tiles, the reading card, the vocabulary card and the clock
  // (index 6, opens the alarm). `selected` holds the focus index while
  // this layout is active.
  // Dirty regions are a bitmask, merged with fetch_or and consumed with
  // exchange by the render task: marks arrive from the loop task (input,
  // minute/Wi-Fi/BLE polls) while a render may still be pending, so a plain
  // assignment let a later partial mark overwrite a queued Full. That
  // presented a top-band-only frame over whatever the framebuffer then held
  // — all white after a cover-generation FrameBufferLoan (returnBuildStorage
  // memsets it), or a pushed screen's remains after a pop — leaving the
  // cards and dock blank (v1.7 report). Full must stay sticky until drawn,
  // and partials must union instead of replacing each other. Every mark
  // site pairs with requestUpdate() (or a caller that does), so bits marked
  // during a render are consumed by the render that request queues.
  enum class SamDirty : uint8_t {
    Focus = 1 << 0,
    ClockBand = 1 << 1,
    Notice = 1 << 2,
    VocabCard = 1 << 3,
    Full = 1 << 4,
  };
  static constexpr int kSamFocusCount = 7;
  std::atomic<uint8_t> samDirtyMask{static_cast<uint8_t>(SamDirty::Full)};
  void markSamDirty(const SamDirty dirty) {
    samDirtyMask.fetch_or(static_cast<uint8_t>(dirty), std::memory_order_relaxed);
  }
  int samRenderedFocus = -1;
  bool samRenderedShowFocus = false;
  int samRenderedMinute = -1;
  int samWifiState = -1;  // 0 off, 1 on/connecting, 2..5 connected (bars = state - 1)
  bool samBleConnected = false;
  bool samBleEnabled = false;
  bool samBleStartPending = false;
  char samNotice[96]{};
  unsigned long samNoticeUntil = 0;
  bool samNoticeShown = false;
  void samHomeLoop();
  void samActivate(int focus);
  void samShowNotice(const char* text);
  void samToggleWifi();
  void renderSamHome();
  Rect samContentRect() const;
  struct SamLayout;
  SamLayout samLayout() const;
  void drawSamStatus(const SamLayout& layout);
  void drawSamClock(const SamLayout& layout);
  void drawSamTile(const SamLayout& layout, int index, bool focused);
  void drawSamNickname(const SamLayout& layout);
  void drawSamReadingCard(const SamLayout& layout, bool focused);
  void drawSamVocabCard(const SamLayout& layout, bool focused);
  void drawSamNotice(const SamLayout& layout);
  void drawSamFocusItem(const SamLayout& layout, int index, bool focused);
  sam::SamVocab samVocab;
  int samVocabIndex = -1;
  // Daily-word anchor (v2.7): local day number the shown index belongs
  // to, persisted with the index in /samos/vocab_daily.txt. -1 while
  // the clock has never given a valid date this boot.
  int64_t samVocabDay = -1;
  // Resolve today's index from the persisted anchor (advancing one word
  // per elapsed day, wrapping in file order) and persist the result.
  void samLoadDailyVocab();
  void samSaveDailyVocab() const;
  // Midnight rollover while Home stays up: true when the word changed.
  bool samRefreshDailyVocab();
  void samCycleVocab(int delta);
  // 發音 button on the vocab card: plays the current English word via
  // the dictionary pronunciation pack (same path as DictionaryActivity).
  void samPlayVocabPronunciation();
#endif
  void drawFlow(const Rect& content);
  void drawGrid(const Rect& content);
  void drawList(const Rect& content);
  void drawIcons(const Rect& content);
  void drawCover(const Rect& content);

 public:
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
  // render() redraws the whole home screen from state; a cover still to prepare queues
  // its own update, which cancels the settle.
  bool wantsGraySettle() const override { return true; }
#endif
  explicit InxRecentActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("InxRecent", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
#ifdef SAMOS_PRODUCT
  void prepareForSleep() override;
  // Standby (or any pushed screen) replaced the framebuffer while Home sat
  // on the stack: without this the pop-back render drew only its partial
  // delta and re-presented the pushed picture until a Home-key tap rebuilt
  // Home from scratch (SamOS v1.3 report). The Full bit is sticky in the
  // dirty mask, so a minute/Wi-Fi/BLE poll or focus key landing before the
  // pop-back render runs can no longer downgrade it to a partial redraw
  // over the pushed screen's remains (v1.7 report).
  void onReturnFromPushedActivity() override { markSamDirty(SamDirty::Full); }
#endif
#ifdef SAMOS_PRODUCT
  // The home tile shows the page-turner link, so keep BLE alive here (the
  // reader is the other surface that does); explicit start in onEnter.
  bool keepsBluetoothAlive() const override { return true; }
#endif
  void loop() override;
  void render(RenderLock&&) override;
  MainTab mainTab() const override { return MainTab::Recent; }
  void selectMainTabContentEdge(MainTabContentEdge edge) override;
};
