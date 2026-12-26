#include "StandbyActivity.h"

#include <Arduino.h>
#include <FsHelpers.h>
#include <HalClock.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <esp_system.h>
#include <esp_wifi.h>

#if CROSSPOINT_EMULATED == 0
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#if FREEINK_DEVICE_METALIO_EINK4
#include <MetalioEink4Board.h>
#endif
#endif

#include <algorithm>
#include <string>

#include "CrossPointSettings.h"
#include "NetworkStartup.h"
#include "ReadingStatsStore.h"
#include "activities/ActivityResult.h"
#include "activities/network/WifiSelectionActivity.h"
#include "util/PaginationDots.h"
#include "util/TimeUtils.h"
#ifdef ENABLE_CHINESE_VERSION
#include "ChineseCalendarFace.h"
#endif
#include "SloppyClockFace.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "CalendarClockFace.h"
#include "KeepPageFace.h"
#include "SamWallpaperDownloadActivity.h"
#include "WallpaperFace.h"
#include "activities/home/FileBrowserActivity.h"
#include "activities/util/ImageViewerActivity.h"
#include "util/SamStorageLayout.h"
#endif
#include "StandbyDiag.h"
#include "sam/SamAlarm.h"
#include "StandbyTime.h"
#include "WifiCredentialStore.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {

constexpr uint32_t kWifiTimeoutMs = 15000u;  // Same as WifiSelectionActivity
constexpr uint32_t kNtpTimeoutMs = 12000u;
constexpr uint32_t kSyncDelayMs = 1500u;
#if CROSSPOINT_EMULATED == 0
constexpr uint32_t kMaxLightSleepSeconds = 60u;
#endif
#ifdef SAMOS_LEGACY_PRODUCT
// v3.43: a standby that stays awake while idle (light sleep blocked by
// a connected page turner, or failing) powers off after this much
// cumulative awake time -- the stock 30-minute standby-to-shutdown --
// instead of sitting at 80/240 MHz for the full auto-off setting
// (default 6 h). Time actually light-sleeping, playing/recording, or
// on USB power does not count against it.
constexpr unsigned long kStandbyAwakeBudgetMs = 30UL * 60UL * 1000UL;
// At or below this displayed level, standby powers off (not on USB /
// charging) rather than draining the pack to the hardware cutoff.
constexpr uint16_t kStandbyLowBatteryPercent = 5;
constexpr unsigned long kBatteryCheckIntervalMs = 30000UL;
#endif

// Face factory table. Add new faces by appending a row here and including the
// corresponding header above. Each entry also declares an isAvailable()
// predicate so faces can be hidden under specific runtime conditions (e.g.
// orientation-only). When a face is unavailable it is skipped during cycling
// and the bottom pager-dot strip collapses accordingly.
struct FaceEntry {
  std::unique_ptr<StandbyFace> (*create)();
  bool (*isAvailable)(int sw, int sh);
};
constexpr FaceEntry kFaces[] = {
#ifdef SAMOS_LEGACY_PRODUCT
    // SamOS Standby is the picture or the book's cover, the desk calendar clock, or
    // the page left as it was (samStandbyFace); the stock clock faces are not offered.
    {[]() -> std::unique_ptr<StandbyFace> {
       switch (SETTINGS.samStandbyFace) {
         case CrossPointSettings::SAM_STANDBY_CALENDAR:
           return makeUniqueNoThrow<CalendarClockFace>();
         case CrossPointSettings::SAM_STANDBY_KEEP_PAGE:
           return makeUniqueNoThrow<KeepPageFace>();
         default:
           return makeUniqueNoThrow<WallpaperFace>();  // the picture, or the cover
       }
     },
     [](int, int) { return true; }},
#else
    {[]() -> std::unique_ptr<StandbyFace> { return makeUniqueNoThrow<SloppyClockFace>(); },
     [](int, int) { return true; }},
#ifdef ENABLE_CHINESE_VERSION
    {[]() -> std::unique_ptr<StandbyFace> { return makeUniqueNoThrow<ChineseCalendarFace>(); },
     [](int sw, int sh) { return sh > sw; }},  // portrait only
#endif
#endif
};
constexpr uint8_t kFaceCount = static_cast<uint8_t>(sizeof(kFaces) / sizeof(kFaces[0]));

uint8_t countAvailableFaces(int sw, int sh) {
  uint8_t n = 0;
  for (uint8_t i = 0; i < kFaceCount; ++i) {
    if (kFaces[i].isAvailable(sw, sh)) ++n;
  }
  return n;
}

// Map a "rank among available faces" (0-based) back to a kFaces[] index.
// Returns kFaceCount if none match (only happens when no face is available,
// which can't currently occur since SloppyClockFace is always available).
uint8_t availableFaceIndexFromRank(int sw, int sh, uint8_t rank) {
  uint8_t seen = 0;
  for (uint8_t i = 0; i < kFaceCount; ++i) {
    if (!kFaces[i].isAvailable(sw, sh)) continue;
    if (seen == rank) return i;
    ++seen;
  }
  return kFaceCount;
}

uint8_t rankOfAvailableFace(int sw, int sh, uint8_t faceIdx) {
  uint8_t seen = 0;
  for (uint8_t i = 0; i < kFaceCount; ++i) {
    if (!kFaces[i].isAvailable(sw, sh)) continue;
    if (i == faceIdx) return seen;
    ++seen;
  }
  return 0;  // faceIdx is unavailable — caller treats it as "use the first"
}

// Once per power-on, Standby may push the WiFi selection UI to help the user
// get online for clock sync. After it has been shown (regardless of whether the
// user connected or cancelled), subsequent Standby entries within the same
// session will not re-prompt — the explicit way to retry is Settings → WiFi.
// This module-scope flag persists across activity destroy/recreate.
bool g_promptedForWifiThisSession = false;

// Bottom-center page indicator dots. One dot per face, filled for the current
// face. Drawn only in Normal mode — hidden once we go Immersive. Shares the dot
// style with the Apps menu via drawPaginationDots().
constexpr int kDotBottomInset = 24;  // distance from bottom edge to top of dots

void drawFaceDots(const GfxRenderer& renderer, int sw, int sh, uint8_t total, uint8_t current) {
  drawPaginationDots(renderer, sw, sh - kDotBottomInset, total, current);
}

}  // namespace

void StandbyActivity::onEnter() {
  Activity::onEnter();
#if CROSSPOINT_EMULATED == 0
  HalPowerManager::beginStandbyKeyWatch();
#endif
#ifdef SAMOS_LEGACY_PRODUCT
  // The calendar clock stands on its side, the keys under the screen to the left: the
  // portrait bottom is the panel's right edge, which LandscapeClockwise puts at x = 0
  // (the reader's 横屏（顺时针）). Only Standby turns; the orientation is restored on exit.
  savedOrientation_ = renderer.getOrientation();
  if (SETTINGS.samStandbyFace == CrossPointSettings::SAM_STANDBY_CALENDAR) {
    renderer.setOrientation(GfxRenderer::Orientation::LandscapeClockwise);
  }
#endif
  LOG_DBG("STANDBY", "onEnter free heap=%u", static_cast<unsigned>(ESP.getFreeHeap()));
  // Always default to face 0 (Sloppy Clock). If face 0 is somehow unavailable
  // (currently impossible), fall back to the first available index.
  faceIndex_ = 0;
  if (!kFaces[0].isAvailable(renderer.getScreenWidth(), renderer.getScreenHeight())) {
    const uint8_t idx = availableFaceIndexFromRank(renderer.getScreenWidth(), renderer.getScreenHeight(), 0);
    if (idx < kFaceCount) faceIndex_ = idx;
  }
  inverseMode_ = false;
  currentFace_ = kFaces[faceIndex_].create();
  if (!currentFace_) {
    LOG_ERR("STANDBY", "OOM allocating face");
    activityManager.goToApps();
    return;
  }
  currentFace_->onEnter();
#ifdef SAMOS_LEGACY_PRODUCT
  // The picture is the whole screen from the start: no title, battery or face dots.
  mode_ = DisplayMode::Immersive;
  drewFrame_ = false;
#else
  mode_ = DisplayMode::Normal;
#endif
  lastInputMs_ = millis();
#ifdef SAMOS_LEGACY_PRODUCT
  enteredMs_ = millis();
  touchAsleep_ = false;
  standbyAwakeMs_ = 0;
  lastLoopMs_ = millis();
  lightSleepFailStreak_ = 0;
  nextLightSleepAttemptMs_ = 0;
  lastBatteryCheckMs_ = 0;
  diagBlockedShown_ = 0;
  wifiDisconnectedForStandby_ = false;
  wifiDisconnectDeclined_ = false;
  standby_diag::g_lsBlocked = 0;  // no stale reason from the last Standby in the photo
#endif
  // A face without a clock or date never needs the WiFi sync (nor its prompt).
  if (!TimeUtils::isClockValid() && SETTINGS.clockAutoSync && currentFace_->wantsClock()) {
    syncState_ = SyncState::Delayed;
    syncStartMs_ = millis();
  }
  requestUpdate();
}

void StandbyActivity::onExit() {
  STANDBY_DIAG("standby exit (up %lus)", (millis() - enteredMs_) / 1000);
#ifdef SAMOS_LEGACY_PRODUCT
#if CROSSPOINT_EMULATED == 0
  // Touch slept across light-sleep slices; every exit route (key wake,
  // Back, power-off) restores it here by RST pulse. The alarm ring
  // wakes it in its own onEnter, since Standby stays in the stack
  // under the ring and this onExit does not run for it.
  if (touchAsleep_) {
    gpio.wakeTouchFromStandby();
    touchAsleep_ = false;
  }
#endif
  // v3.49: no WiFi work here. If this Standby disconnected the station,
  // the snapshot SSID is already armed in NetworkStartup; its pump
  // starts the bounded re-join only once Standby is out of the stack
  // (never under the rest picture, never on the shutdown route, where
  // this onExit also runs via goToSleep).
#endif
  switch (syncState_) {
    case SyncState::Idle:
    case SyncState::Delayed:
      break;
    case SyncState::WifiConnecting:
    case SyncState::ClockSyncing:
      stopTimeSyncWifi();
      break;
  }
  syncState_ = SyncState::Idle;
  if (currentFace_) {
    currentFace_->onExit();
    currentFace_.reset();
  }
#ifdef SAMOS_LEGACY_PRODUCT
  // The panel holds a 16-gray picture the B/W proxy only approximates. The next page
  // refreshes differentially against that proxy, so pixels it thinks unchanged would
  // keep the picture's grays under the new page; a full refresh clears them.
  renderer.requestNextRefresh(HalDisplay::FULL_REFRESH);
  renderer.setOrientation(savedOrientation_);
  // Time in Standby is not reading time: the book under it starts its gap afresh.
  READING_STATS.resumeSession();
#endif
  LOG_DBG("STANDBY", "onExit free heap=%u", static_cast<unsigned>(ESP.getFreeHeap()));
  Activity::onExit();
}

void StandbyActivity::switchFace(int8_t delta) {
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  const uint8_t avail = countAvailableFaces(sw, sh);
  if (avail <= 1) return;

  const uint8_t curRank = rankOfAvailableFace(sw, sh, faceIndex_);
  const uint8_t newRank = static_cast<uint8_t>((curRank + avail + delta) % avail);
  const uint8_t newIdx = availableFaceIndexFromRank(sw, sh, newRank);
  if (newIdx >= kFaceCount || newIdx == faceIndex_) return;

  if (currentFace_) currentFace_->onExit();
  currentFace_.reset();
  faceIndex_ = newIdx;
  currentFace_ = kFaces[faceIndex_].create();
  if (!currentFace_) {
    LOG_ERR("STANDBY", "OOM switching face");
    activityManager.goToApps();
    return;
  }
  currentFace_->onEnter();
  requestUpdate();
}

void StandbyActivity::startTimeSync() {
  if (TimeUtils::isClockValid() || !SETTINGS.clockAutoSync) return;

  // Another activity (e.g. Settings → WiFi) may have already connected the
  // device. Skip our own WiFi.begin in that case and request a clock sync.
  if (WiFi.status() == WL_CONNECTED) {
    NetworkStartup::prepare(renderer);
    LOG_DBG("STANDBY", "WiFi already connected, skipping silent attempt");
    beginClockSync();
    return;
  }

  // Default path: try the saved "last connected" credentials silently.
  if (trySilentWifiConnect()) {
    return;
  }

  // No credentials available to try. Push the WiFi selection UI (once per
  // session) so the user can connect manually.
  if (!g_promptedForWifiThisSession) {
    promptForWifi();
  }
}

bool StandbyActivity::trySilentWifiConnect() {
  // SD I/O shares SPI with the e-ink panel, so we hold a RenderLock for the
  // duration of the credential file access.
  std::string ssid;
  std::string pass;
  {
    RenderLock lock(*this);
    if (WIFI_STORE.getCredentialCount() == 0) WIFI_STORE.loadFromFile();
    const std::string last = WIFI_STORE.getLastConnectedSsid();
    if (last.empty()) {
      LOG_DBG("STANDBY", "No lastConnectedSsid for silent connect");
      return false;
    }
    const auto cred = WIFI_STORE.findCredential(last);
    if (!cred) {
      LOG_DBG("STANDBY", "lastConnectedSsid '%s' has no saved credential", last.c_str());
      return false;
    }
    ssid = cred->ssid;
    pass = cred->password;
  }

  WiFi.persistent(false);
  NetworkStartup::setMode(renderer, WIFI_STA);
  // Fresh-slate disconnect (radio off + erase cached AP) so the next begin()
  // latches the exact creds we just loaded, not whatever the radio retained
  // from a previous session. The disconnect(false) form used by the teardown
  // paths is deliberately different — there we want to keep the AP cached
  // for the next silent-connect attempt.
  WiFi.disconnect(true, true);
  delay(100);
  if (pass.empty()) {
    WiFi.begin(ssid.c_str());
  } else {
    WiFi.begin(ssid.c_str(), pass.c_str());
  }
  syncState_ = SyncState::WifiConnecting;
  syncStartMs_ = millis();
  LOG_DBG("STANDBY", "Silent WiFi connect start: %s", ssid.c_str());
  return true;
}

void StandbyActivity::promptForWifi() {
  // Set the flag before pushing so a synchronous edge-case completion can't
  // re-prompt. autoConnect=false: the UI must not retry the same credential
  // we just failed on; let the user pick.
  g_promptedForWifiThisSession = true;
  LOG_DBG("STANDBY", "Prompting WiFi selection UI");
  // ActivityManager owns the picker across frames; stack lifetime is insufficient.
  auto activity = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput, /*autoConnect=*/false);
  if (!activity) {
    LOG_ERR("STANDBY", "OOM: WifiSelectionActivity (%u bytes)", static_cast<unsigned>(sizeof(WifiSelectionActivity)));
    return;
  }
  startActivityForResult(std::move(activity), [this](const ActivityResult& result) { onWifiResult(result); });
}

void StandbyActivity::onWifiResult(const ActivityResult& result) {
  if (result.isCancelled) {
    LOG_DBG("STANDBY", "WiFi UI cancelled; clock remains unavailable");
    stopTimeSyncWifi();
    syncState_ = SyncState::Idle;
    return;
  }
  if (TimeUtils::isClockValid()) {
    LOG_DBG("STANDBY", "WiFi UI returned with a trustworthy clock");
    completeTimeSync();
    return;
  }

  LOG_DBG("STANDBY", "WiFi UI returned connected; requesting clock sync");
  beginClockSync();
  requestUpdate();  // refresh header back to "Syncing…"
}

void StandbyActivity::beginClockSync() {
  if (!halClock.requestSync()) {
    LOG_ERR("STANDBY", "Clock sync could not start");
    stopTimeSyncWifi();
    syncState_ = SyncState::Idle;
    return;
  }
  syncState_ = SyncState::ClockSyncing;
  syncStartMs_ = millis();
  LOG_DBG("STANDBY", "Clock sync started");
}

void StandbyActivity::pumpTimeSync() {
  if (syncState_ == SyncState::Idle) return;
  const uint32_t elapsed = millis() - syncStartMs_;

  switch (syncState_) {
    case SyncState::Idle:
      return;
    case SyncState::Delayed:
      if (elapsed < kSyncDelayMs) return;
      syncState_ = SyncState::Idle;
      startTimeSync();
      return;
    case SyncState::WifiConnecting: {
      const wl_status_t status = WiFi.status();
      if (status == WL_CONNECTED) {
        beginClockSync();
        return;
      }
      if (status != WL_CONNECT_FAILED && status != WL_NO_SSID_AVAIL && elapsed < kWifiTimeoutMs) return;

      LOG_DBG("STANDBY", "Silent WiFi sync failed (status=%d, t=%ums)", static_cast<int>(status),
              static_cast<unsigned>(elapsed));
      stopTimeSyncWifi();
      syncState_ = SyncState::Idle;
      if (!g_promptedForWifiThisSession)
        promptForWifi();
      else
        requestUpdate();
      return;
    }
    case SyncState::ClockSyncing:
      switch (halClock.syncState()) {
        case ClockSyncState::Succeeded:
          g_promptedForWifiThisSession = false;
          LOG_DBG("STANDBY", "Clock synchronized");
          completeTimeSync();
          return;
        case ClockSyncState::Failed:
          LOG_DBG("STANDBY", "Clock sync failed");
          stopTimeSyncWifi();
          syncState_ = SyncState::Idle;
          return;
        case ClockSyncState::Idle:
          if (elapsed < kNtpTimeoutMs) return;
          LOG_DBG("STANDBY", "Clock sync stopped");
          stopTimeSyncWifi();
          syncState_ = SyncState::Idle;
          return;
        case ClockSyncState::Syncing:
          if (elapsed < kNtpTimeoutMs) return;
          LOG_DBG("STANDBY", "Clock sync timed out");
          stopTimeSyncWifi();
          syncState_ = SyncState::Idle;
          return;
      }
      break;
  }
}

void StandbyActivity::stopTimeSyncWifi() {
  WiFi.disconnect(false);
  delay(100);
  WiFi.mode(WIFI_OFF);
  // Fully release the WiFi driver so HalPowerManager::setPowerSaving() can
  // actually drop the CPU to LOW_POWER_FREQ — it short-circuits while WiFi is
  // active (see HalPowerManager.cpp). Return value is ignored;
  // ESP_ERR_WIFI_NOT_INIT is fine if we never connected.
  esp_wifi_deinit();
}

void StandbyActivity::completeTimeSync() {
  stopTimeSyncWifi();
  syncState_ = SyncState::Idle;
  lastInputMs_ = millis();
  requestUpdate();
}

bool StandbyActivity::processFaceTick(const bool waitForUpdate) {
  if (!currentFace_) return false;

  switch (currentFace_->tick()) {
    case StandbyFace::TickResult::None:
      return false;
    case StandbyFace::TickResult::Redraw:
      break;
    case StandbyFace::TickResult::RedrawWithGhostCleanup:
#if CROSSPOINT_EMULATED == 0
      if (gpio.isXteinkDevice()) renderer.requestNextRefresh(HalDisplay::HALF_REFRESH);
#endif
      break;
  }

  if (waitForUpdate)
    requestUpdateAndWait();
  else
    requestUpdate();
  return true;
}

#ifdef SAMOS_LEGACY_PRODUCT
bool StandbyActivity::disconnectWifiForStandby() {
  // Caller has already established: Metalio, idle gate reached, nothing
  // blocks light sleep (no playback/radio/recording/Xiaozhi session/
  // Pomodoro/pairing/connected page turner/alarm ringing), no clock
  // sync in flight, not on USB. Here: only a plain connected station
  // is disconnected -- never AP/hotspot mode, never a join in flight.
  const wifi_mode_t mode = WiFi.getMode();
  if ((mode & WIFI_MODE_STA) == 0 || (mode & WIFI_MODE_AP) != 0 || WiFi.status() != WL_CONNECTED) return false;
  const std::string ssid = WiFi.SSID().c_str();
  if (ssid.empty()) return false;
  {
    // SD shares SPI with the panel; credential lookup under the render
    // lock, like trySilentWifiConnect. Only disconnect when the wake
    // re-join can actually run: a link with no saved credential would
    // be stranded off, so that standby stays awake (awake budget)
    // with the link up instead.
    RenderLock lock(*this);
    WIFI_STORE.ensureLoaded();
    if (!WIFI_STORE.hasSavedCredential(ssid)) {
      LOG_ERR("STANDBY", "WiFi %s has no saved credential; not disconnecting for standby", ssid.c_str());
      wifiDisconnectDeclined_ = true;
      return false;
    }
  }
  // Arm the restore before touching the radio, and stop the driver
  // rejoining on its own between light-sleep slices; setMode on wake
  // re-enables auto-reconnect for the live link.
  NetworkStartup::armStandbyWifiRestore(ssid);
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false);
  delay(100);
  WiFi.mode(WIFI_OFF);
  // Fully release the driver, like stopTimeSyncWifi: canStandbyLightSleep
  // (Metalio) requires WIFI_MODE_NULL, and a deinitialised radio holds
  // no modem power domain across the manual light sleep.
  esp_wifi_deinit();
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    LOG_ERR("STANDBY", "WiFi disconnect for standby did not reach WIFI_MODE_NULL (mode=%d)",
            static_cast<int>(WiFi.getMode()));
    wifiDisconnectDeclined_ = true;  // restore stays armed for wake; do not retry every loop
    return false;
  }
  wifiDisconnectedForStandby_ = true;
  standby_diag::g_lsBlocked = 5;  // diag "WiFi-off": disconnected on purpose, LS is running
  LOG_INF("STANDBY", "WiFi %s disconnected for standby light sleep; restore armed", ssid.c_str());
  return true;
}
#endif

bool StandbyActivity::tryLightSleep(const uint32_t idleMs) {
#if CROSSPOINT_EMULATED == 0
  if (mode_ != DisplayMode::Immersive || !currentFace_) return false;
  // Touch does not wake light sleep: stay awake while waiting for a picture to be picked.
  if (currentFace_->needsPicture()) return false;
#ifdef SAMOS_LEGACY_PRODUCT
  // Playback/recording/radio/Xiaozhi/hotspot/Pomodoro/pairing/connected
  // page turner under the rest picture: stay awake (the current
  // behaviour), the awake budget in loop() bounds the drain.
  if (activityManager.standbyLightSleepBlocked()) {
    // Stay awake with the radio as it is: nothing here disconnects
    // WiFi or sleeps touch under playback/radio/alarm. (If an earlier
    // slice already disconnected/slept touch and something then
    // started under Standby, e.g. music from a headphone key, touch
    // stays asleep until exit/alarm and local playback needs no WiFi;
    // radio re-joins WiFi itself and then blocks here as Connecting.)
    standby_diag::g_lsBlocked = 2;
    if (diagBlockedShown_ != 2 && millis() - lastInputMs_ >= 35000) {
      diagBlockedShown_ = 2;
      requestUpdate();  // show the blocked reason once, for the photo
    }
    return false;
  }
  if (static_cast<long>(millis() - nextLightSleepAttemptMs_) < 0) return false;
#endif

  const bool syncActive = syncState_ != SyncState::Idle;
#ifdef SAMOS_STANDBY_DIAG
  const bool usbBlocks = false;  // diag: light-sleep with the cable in, to watch the wake
#else
  const bool usbBlocks = gpio.isUsbConnected();
#endif
#ifdef SAMOS_LEGACY_PRODUCT
#if FREEINK_DEVICE_METALIO_EINK4
  // v3.49 WiFi-off standby, replacing v3.47 modem sleep + v3.48 PM
  // auto light sleep (connected standby still measured ~3%/h): at
  // the same 35 s idle gate that starts light sleep, snapshot and
  // disconnect a connected station so the slices below are the
  // verified v3.46 WiFi-off manual light sleep (GPIO3 + timer).
  // Only here -- not on Standby entry -- so a short standby, the
  // clock sync, and every blocked state above keep the live link.
  // disconnectWifiForStandby() itself refuses AP/hotspot mode, a
  // join in flight, and a link with no saved credential to restore.
  if (!wifiDisconnectDeclined_ && idleMs >= standby_time::kLightSleepIdleMs && !syncActive && !usbBlocks) {
    disconnectWifiForStandby();
  }
#endif
#endif
  // WiFi up blocks manual light sleep (IDF does not maintain the
  // association across esp_light_sleep_start(); see
  // HalPowerManager::canStandbyLightSleep). Recomputed after the
  // disconnect above so this same pass can sleep.
  const bool wifiActive = WiFi.getMode() != WIFI_MODE_NULL;
#ifdef SAMOS_LEGACY_PRODUCT
  if (wifiActive) {
    standby_diag::g_lsBlocked = 1;
    if (diagBlockedShown_ != standby_diag::g_lsBlocked && millis() - lastInputMs_ >= 35000) {
      diagBlockedShown_ = standby_diag::g_lsBlocked;
      requestUpdate();  // WiFi-blocked, for the photo
    }
  }
#endif
  const bool hardwareAllowed = powerManager.canStandbyLightSleep(gpio);
  if (!standby_time::shouldLightSleep(idleMs, syncActive, wifiActive, usbBlocks, hardwareAllowed)) {
    return false;
  }

  // Slice length: the nearest of the face's next redraw (minute tick),
  // the auto power-off deadline, and the alarm, capped at 60 s like
  // stock so battery/auto-off/alarm checks run at least every minute.
  uint32_t seconds = std::clamp<uint32_t>(currentFace_->secondsUntilNextWake(), 1, kMaxLightSleepSeconds);
#ifdef SAMOS_LEGACY_PRODUCT
  const unsigned long powerOffMs = SETTINGS.getStandbyPowerOffMs();
  if (powerOffMs > 0) {
    const unsigned long elapsed = millis() - enteredMs_;
    if (elapsed < powerOffMs) {
      const uint32_t untilOff = static_cast<uint32_t>((powerOffMs - elapsed + 999) / 1000);
      seconds = std::min(seconds, std::max<uint32_t>(untilOff, 1));
    }
  }
#ifdef SAMOS_PRODUCT
  const uint32_t untilAlarm = sam::alarmSecondsUntil();
  if (untilAlarm > 0) seconds = std::min(seconds, std::max<uint32_t>(untilAlarm, 1));
#endif
  // v3.49: sleep the CST816S touch for the slices (stock 0xA5=0x03
  // deep sleep, IRQ detached; wake is the expander RST pulse in
  // onExit / alarm ring onEnter). Idempotent: already-asleep returns
  // at once with no I2C, and a touch the alarm ring woke is re-slept
  // here on the next slice. Touch never wakes light sleep, and at
  // rest nothing answers it, so it only drew current. A failed sleep
  // command still leaves touchDataEnabled false in the driver, so
  // the RST wake on exit is required either way: record asleep and
  // sleep anyway rather than staying awake for the touch.
#if FREEINK_DEVICE_METALIO_EINK4
  if (!gpio.sleepTouchForStandby()) {
    LOG_ERR("STANDBY", "touch sleep command failed; continuing to light sleep");
  }
  touchAsleep_ = true;
#endif
  // Keep the WiFi-off marker through the slices so a timer-wake photo
  // shows the disconnect happened, not just that slices ran.
  standby_diag::g_lsBlocked = wifiDisconnectedForStandby_ ? 5 : 0;
  diagBlockedShown_ = 0;
  standby_diag::g_lsLastSliceSec = seconds;
  ++standby_diag::g_lsSleeps;
#endif
  HalPowerManager::LightSleepWakeReason wakeReason;
  {
    RenderLock lock;
#ifdef SAMOS_LEGACY_PRODUCT
    // v3.46: sleep from the normal clock, like stock (idle_mhz default
    // 240; esp_pm_configure min=max). SamOS idle-downclocks to 80 MHz
    // after 3 s, so v3.45 entered light sleep at 80 MHz -- one of the
    // remaining stock differences. The main loop re-applies the idle
    // downclock after wake; the awake slices stay short.
    powerManager.setPowerSaving(false);
#endif
    wakeReason = powerManager.lightSleepFor(seconds);
  }
  switch (wakeReason) {
    case HalPowerManager::LightSleepWakeReason::Timer:
      STANDBY_DIAG("wake: timer");
#ifdef SAMOS_LEGACY_PRODUCT
      lightSleepFailStreak_ = 0;
      ++standby_diag::g_lsTimerWakes;
      standby_diag::g_lsLastReason = 1;
      // Redraw even when the face itself has no minute tick, so the
      // overlay wake count in a photo proves the slices are running.
      if (!processFaceTick(true)) requestUpdateAndWait();
      return true;
#else
      processFaceTick(true);
      return true;
#endif
    case HalPowerManager::LightSleepWakeReason::PowerButton:
#ifdef SAMOS_LEGACY_PRODUCT
      ++standby_diag::g_lsKeyWakes;
      standby_diag::g_lsLastReason = 2;
      // A short press, already over before main.cpp's key poll could see it: leave
      // Standby, as that press does while awake.
      lastInputMs_ = millis();
      STANDBY_DIAG("close: light-sleep wake read as a short press");
      activityManager.closeStandby();
      return true;
#endif
    case HalPowerManager::LightSleepWakeReason::PowerButtonHeld:
#ifndef SAMOS_LEGACY_PRODUCT
      mode_ = DisplayMode::Normal;
#endif
      // Still down: main.cpp finishes it (release = leave Standby, hold = power off).
      STANDBY_DIAG("wake: key still down");
#ifdef SAMOS_LEGACY_PRODUCT
      ++standby_diag::g_lsKeyWakes;
      standby_diag::g_lsLastReason = 3;
#endif
      lastInputMs_ = millis();
      requestUpdate();
      return true;
    case HalPowerManager::LightSleepWakeReason::Failed:
#ifdef SAMOS_LEGACY_PRODUCT
      // Back off: a modem/BLE refusal must not become a 500 ms retry
      // loop at full clock. 0.5 s, then 5 s, then 30 s between tries;
      // the awake budget still powers the device off in 30 minutes.
      ++standby_diag::g_lsFailWakes;
      standby_diag::g_lsLastReason = 4;
      requestUpdate();  // overlay shows the failure count in a photo
      if (lightSleepFailStreak_ < 3) ++lightSleepFailStreak_;
      nextLightSleepAttemptMs_ =
          millis() + (lightSleepFailStreak_ <= 1 ? 500UL : lightSleepFailStreak_ == 2 ? 5000UL : 30000UL);
      STANDBY_DIAG("wake: light sleep failed x%u, retry in %lums", lightSleepFailStreak_,
                   nextLightSleepAttemptMs_ - millis());
      return true;
#else
      // Not the key: the PMU's 30 s battery sample or another expander input. Sleep
      // again after a short pause instead of treating it as input (StandbyTime.h).
      STANDBY_DIAG("wake: other, sleep again in %ums", standby_time::kResleepAfterOtherWakeMs);
      lastInputMs_ = millis() - (standby_time::kLightSleepIdleMs - standby_time::kResleepAfterOtherWakeMs);
      return true;
#endif
  }
#else
  (void)idleMs;
#endif
  return false;
}

void StandbyActivity::loop() {
  // wasReleased(Back) also folds in the touch Back gesture (left-edge swipe /
  // header tap): at rest a screen touch must not leave Standby, only a real
  // Back key (physical or BLE) does, alongside the side power key in main.cpp.
  if (!mappedInput.wasBackGesture() && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
#ifdef SAMOS_LEGACY_PRODUCT
    // The middle-key shortcut controls both entry and exit. Consume a disabled
    // Back release here; the independent side power key can still wake Standby.
    if (SETTINGS.standbyShortcutEnabled) {
      STANDBY_DIAG("close: Back released");
      finish();
    }
#else
    activityManager.goHome();
#endif
    return;
  }

#ifdef SAMOS_LEGACY_PRODUCT
  // One picture, always full screen: no face switching, paging or inverse. A tap
  // or Confirm only matters while there is no picture yet.
  int tapX = 0;
  int tapY = 0;
  const bool tapped = mappedInput.wasScreenTapped(tapX, tapY);
  if (tapped || mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    lastInputMs_ = millis();
    if (currentFace_ && currentFace_->needsPicture()) {
      const auto action = tapped ? currentFace_->pictureActionAt(tapX, tapY) : StandbyFace::PictureAction::Choose;
      if (action == StandbyFace::PictureAction::Choose) openPicturePicker();
      // The downloader restarts to Home when it is done, like the font downloader.
      if (action == StandbyFace::PictureAction::Download &&
          !startActivityForResultWith<SamWallpaperDownloadActivity>([this](const ActivityResult&) {
            if (currentFace_) currentFace_->onEnter();
            requestUpdate();
          })) {
        LOG_ERR("STANDBY", "Cannot open the picture downloader");
      }
    }
    return;
  }
  // Any other input at rest (bottom touch keys, screen swipes) is inert and
  // deliberately does not reset lastInputMs_: it must not postpone light
  // sleep or keep the device awake behind the standby picture.
  pumpTimeSync();
  // Standby left alone long enough powers off (Settings -> Display & Standby).
  const unsigned long powerOffMs = SETTINGS.getStandbyPowerOffMs();
  if (powerOffMs > 0 && millis() - enteredMs_ >= powerOffMs) {
    activityManager.requestPowerOff();
    return;
  }
#if CROSSPOINT_EMULATED == 0
  {
    const unsigned long now = millis();
    // Awake-but-idle budget (v3.43): accumulate loop time that was not
    // spent light-sleeping, but only while nothing legitimate keeps
    // the device awake (playback/recording/radio/Xiaozhi/hotspot/
    // Pomodoro/connected turner) and not on USB power. A standby that
    // cannot sleep therefore powers off in 30 awake minutes instead
    // of draining for the full auto-off setting; a standby that does
    // light-sleep is bounded only by that setting and low battery.
    const unsigned long loopDelta = now - lastLoopMs_;
    lastLoopMs_ = now;
    // Light-sleep slices are not awake time: tryLightSleep() returning
    // true resets lastLoopMs_ below, so a sleeping standby (WiFi-off
    // since v3.49) never accrues against the budget; only a standby
    // kept awake -- blocked, WiFi up and not disconnectable, failing
    // slices -- does.
    if (loopDelta < 5000 && !gpio.isUsbConnected() && !activityManager.standbyAwakeBudgetExempt()) {
      standbyAwakeMs_ += loopDelta;
    }
    if (standbyAwakeMs_ >= kStandbyAwakeBudgetMs && !gpio.isUsbConnected() &&
        !activityManager.standbyAwakeBudgetExempt()) {
      LOG_INF("STANDBY", "awake budget reached (%lu ms), powering off", standbyAwakeMs_);
      activityManager.requestPowerOff();
      return;
    }
    // Low-battery protection: poll slowly (also runs right after each
    // timer wake, since loop() resumes here).
    if (now - lastBatteryCheckMs_ >= kBatteryCheckIntervalMs) {
      lastBatteryCheckMs_ = now;
      if (!gpio.isUsbConnected() && powerManager.batteryDisplaySeeded() &&
          !powerManager.isChargingForDisplay() &&
          powerManager.getBatteryPercentage() <= kStandbyLowBatteryPercent) {
        LOG_INF("STANDBY", "battery <= %u%%, powering off", kStandbyLowBatteryPercent);
        activityManager.requestPowerOff();
        return;
      }
    }
  }
#endif
  if (tryLightSleep(millis() - lastInputMs_)) {
    lastLoopMs_ = millis();  // the sleep slice is not awake time
    return;
  }
  processFaceTick(false);
  return;
#endif

  const auto swipe = mappedInput.wasSwipe();
  if (swipe != MappedInputManager::SwipeDir::None) {
    lastInputMs_ = millis();
    if (mode_ == DisplayMode::Immersive) {
      mode_ = DisplayMode::Normal;
      requestUpdate();
      return;
    }
    if (swipe == MappedInputManager::SwipeDir::Left) {
      switchFace(1);
    } else if (swipe == MappedInputManager::SwipeDir::Right) {
      switchFace(-1);
    } else if (currentFace_) {
      if (swipe == MappedInputManager::SwipeDir::Up) {
        currentFace_->onPageNext();
      } else {
        currentFace_->onPagePrev();
      }
      requestUpdate();
    }
    return;
  }

  int touchX = 0;
  int touchY = 0;
  if (mappedInput.wasScreenTapped(touchX, touchY)) {
    lastInputMs_ = millis();
    if (mode_ == DisplayMode::Immersive) {
      mode_ = DisplayMode::Normal;
    } else {
      inverseMode_ = !inverseMode_;
    }
    requestUpdate();
    return;
  }

  // Up/Down: page navigation, dispatched to the current face.
  //   - SloppyClock: each press rerolls the style (treated as a shake).
  //   - ChineseCalendar: Up = previous day, Down = next day.
  // Pressing either button from Immersive wakes back to Normal first.
  const bool upPressed = mappedInput.wasReleased(MappedInputManager::Button::Up);
  const bool downPressed = mappedInput.wasReleased(MappedInputManager::Button::Down);
  if (upPressed || downPressed) {
    lastInputMs_ = millis();
    if (mode_ == DisplayMode::Immersive) {
      mode_ = DisplayMode::Normal;
      requestUpdate();
    } else if (currentFace_) {
      if (upPressed) {
        currentFace_->onPagePrev();
      } else {
        currentFace_->onPageNext();
      }
      requestUpdate();
    }
    return;
  }

  // Left/Right: cycle through faces. With only one face installed this is a
  // silent no-op (the keystroke is consumed but nothing visible changes).
  if (mappedInput.wasReleased(MappedInputManager::Button::Left) ||
      mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    lastInputMs_ = millis();
    if (mode_ == DisplayMode::Immersive) {
      mode_ = DisplayMode::Normal;
      requestUpdate();
      return;
    }
    const int8_t delta = mappedInput.wasReleased(MappedInputManager::Button::Right) ? +1 : -1;
    switchFace(delta);
    return;
  }

  // Power short-press: dedicated wake from Immersive back to Normal. Long-
  // press is handled by main.cpp's global shutdown path.
  if (mappedInput.wasReleased(MappedInputManager::Button::Power)) {
    lastInputMs_ = millis();
    if (mode_ == DisplayMode::Immersive) {
      mode_ = DisplayMode::Normal;
      requestUpdate();
    }
    return;
  }

  // Confirm toggles inverse (black background / white content) regardless of
  // Normal vs. Immersive.
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    lastInputMs_ = millis();
    inverseMode_ = !inverseMode_;
    requestUpdate();
    return;
  }

  pumpTimeSync();

  const uint32_t idle = millis() - lastInputMs_;
  if (mode_ == DisplayMode::Normal && idle >= 5000u) {
    mode_ = DisplayMode::Immersive;
    requestUpdate();
    return;
  }

  if (tryLightSleep(idle)) return;

  processFaceTick(false);
}

void StandbyActivity::render(RenderLock&&) {
  if (!currentFace_) return;
#ifdef SAMOS_LEGACY_PRODUCT
  {
    int top = 0, right = 0, bottom = 0, left = 0;
    renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
    const Rect viewport{left, top, renderer.getScreenWidth() - left - right, renderer.getScreenHeight() - top - bottom};
    if (currentFace_->renderNative(renderer, viewport)) return;
    renderer.clearScreen();
    {
      const GfxRenderer::ClipScope clip(renderer, viewport.x, viewport.y, viewport.width, viewport.height);
      currentFace_->render(renderer, viewport);
    }
    // The rest screen is pure B/W: a clean first frame, then quiet minute updates.
    renderer.displayBuffer(drewFrame_ ? HalDisplay::FAST_REFRESH : HalDisplay::HALF_REFRESH);
    drewFrame_ = true;
    return;
  }
#endif

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  int viewTop = 0;
  int viewRight = 0;
  int viewBottom = 0;
  int viewLeft = 0;
  renderer.getOrientedViewableTRBL(&viewTop, &viewRight, &viewBottom, &viewLeft);
  const Rect faceViewport{viewLeft, viewTop, sw - viewLeft - viewRight, sh - viewTop - viewBottom};
  const int overlayTop = std::max(metrics.topPadding, viewTop);

  renderer.clearScreen();

  // Face renders inside the physically viewable screen regardless of mode. Normal
  // chrome is overlaid without reflow; the unsynced warning remains in Immersive.
  {
    const GfxRenderer::ClipScope clip(renderer, faceViewport.x, faceViewport.y, faceViewport.width,
                                      faceViewport.height);
    currentFace_->render(renderer, faceViewport);
  }

  const bool clockValid = TimeUtils::isClockValid();
  if (!clockValid) {
    UITheme::drawCenteredText(renderer, faceViewport, SMALL_FONT_ID, overlayTop, tr(STR_STANDBY_SYNCING));
  }

  if (mode_ != DisplayMode::Normal) {
    if (inverseMode_) renderer.invertScreen();
    renderer.displayBuffer();
    // Opt-in faces (老黄历) get a 4-level gray LUT enhancement layered on the BW
    // image. Only fires in Immersive — Normal-mode navigation needs the
    // ~300-500ms FAST_REFRESH and can't afford the ~2s gray LUT. inverseMode_
    // short-circuits because invertScreen is BW-only and mixes poorly with gray.
    if (currentFace_->wantsGrayscale() && !inverseMode_) applyGrayscalePass(faceViewport);
    return;
  }

  // Top-center face title (or sync state). Small font, no chrome container,
  // no separator line — Apple Standby-style minimal overlay.
  if (clockValid) {
    UITheme::drawCenteredText(renderer, faceViewport, SMALL_FONT_ID, overlayTop,
                              I18n::getInstance().get(currentFace_->titleId()));
  }

  // Top-right battery icon (no percentage text). Reuses BaseTheme::drawBatteryRight.
  constexpr int kBatW = 16;
  constexpr int kBatH = 12;
  GUI.drawBatteryRight(renderer, Rect{sw - viewRight - kBatW - metrics.contentSidePadding, overlayTop, kBatW, kBatH},
                       /*showPercentage=*/false);

  const uint8_t availFaces = countAvailableFaces(sw, sh);
  const uint8_t curRank = rankOfAvailableFace(sw, sh, faceIndex_);
  drawFaceDots(renderer, sw, sh, availFaces, curRank);

  // Standby stays on FAST_REFRESH end-to-end — no full/half waveform flashes.
  // We accept some long-term ghosting in exchange for a calm, non-blinking face.
  if (inverseMode_) renderer.invertScreen();
  renderer.displayBuffer();
}

// Two extra renders (LSB then MSB) into scratch buffers, composited with the BW
// backup by the gray LUT waveform. Mirrors EpubReaderActivity.cpp:813-837. The
// caller gates invocation (passive Immersive vs interactive on-demand); this
// just runs the pass unconditionally.
void StandbyActivity::applyGrayscalePass(const Rect& viewport) {
  if (!renderer.storeBwBuffer()) {
    LOG_ERR("STANDBY", "Grayscale pass skipped: storeBwBuffer failed");
    return;
  }

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_LSB);
  {
    const GfxRenderer::ClipScope clip(renderer, viewport.x, viewport.y, viewport.width, viewport.height);
    currentFace_->render(renderer, viewport);
  }
  renderer.copyGrayscaleLsbBuffers();

  renderer.clearScreen(0x00);
  renderer.setRenderMode(GfxRenderer::GRAYSCALE_MSB);
  {
    const GfxRenderer::ClipScope clip(renderer, viewport.x, viewport.y, viewport.width, viewport.height);
    currentFace_->render(renderer, viewport);
  }
  renderer.copyGrayscaleMsbBuffers();

  renderer.displayGrayBuffer();
  renderer.setRenderMode(GfxRenderer::BW);
  renderer.restoreBwBuffer();
}

#ifdef SAMOS_LEGACY_PRODUCT
// Same flow as Settings → Power & Standby → Choose Standby Image: an image picker
// in /images, then a preview whose Set action installs /sleep.bmp.
void StandbyActivity::openPicturePicker(const std::string& folder) {
  const auto reload = [this](const ActivityResult& result) {
    // Back from the preview returns to the list it was opened from.
    const auto* entry = std::get_if<FilePathResult>(&result.data);
    if (result.isCancelled && entry) {
      openPicturePicker(FsHelpers::extractFolderPath(entry->path));
      return;
    }
    if (currentFace_) currentFace_->onEnter();
    lastInputMs_ = millis();
    requestUpdate();
  };
  const bool opened = startActivityForResultWith<FileBrowserActivity>(
      [this, reload](const ActivityResult& result) {
        const auto* entry = std::get_if<FilePathResult>(&result.data);
        if (result.isCancelled || !entry ||
            !startActivityForResultWith<ImageViewerActivity>(reload, entry->path, true)) {
          reload(ActivityResult{});
        }
      },
      folder, FileBrowserActivity::Mode::PickWallpaper);
  if (!opened) LOG_ERR("STANDBY", "Cannot open the picture picker");
}
#endif
