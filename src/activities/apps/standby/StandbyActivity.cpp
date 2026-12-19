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

void StandbyActivity::processFaceTick(const bool waitForUpdate) {
  if (!currentFace_) return;

  switch (currentFace_->tick()) {
    case StandbyFace::TickResult::None:
      return;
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
}

bool StandbyActivity::tryLightSleep(const uint32_t idleMs) {
#if CROSSPOINT_EMULATED == 0
  if (mode_ != DisplayMode::Immersive || !currentFace_) return false;
  // Touch does not wake light sleep: stay awake while waiting for a picture to be picked.
  if (currentFace_->needsPicture()) return false;

  const bool syncActive = syncState_ != SyncState::Idle;
  const bool wifiActive = WiFi.getMode() != WIFI_MODE_NULL;
  const bool hardwareAllowed = powerManager.canStandbyLightSleep(gpio);
#ifdef SAMOS_STANDBY_DIAG
  const bool usbBlocks = false;  // diag: light-sleep with the cable in, to watch the wake
#else
  const bool usbBlocks = gpio.isUsbConnected();
#endif
  if (!standby_time::shouldLightSleep(idleMs, syncActive, wifiActive, usbBlocks, hardwareAllowed)) {
    return false;
  }

  const uint32_t seconds = std::clamp<uint32_t>(currentFace_->secondsUntilNextWake(), 1, kMaxLightSleepSeconds);
  HalPowerManager::LightSleepWakeReason wakeReason;
  {
    RenderLock lock;
    wakeReason = powerManager.lightSleepFor(seconds);
  }
  switch (wakeReason) {
    case HalPowerManager::LightSleepWakeReason::Timer:
      STANDBY_DIAG("wake: timer");
      processFaceTick(true);
      return true;
    case HalPowerManager::LightSleepWakeReason::PowerButton:
#ifdef SAMOS_LEGACY_PRODUCT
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
      lastInputMs_ = millis();
      requestUpdate();
      return true;
    case HalPowerManager::LightSleepWakeReason::Failed:
      // Not the key: the PMU's 30 s battery sample or another expander input. Sleep
      // again after a short pause instead of treating it as input (StandbyTime.h).
      STANDBY_DIAG("wake: other, sleep again in %ums", standby_time::kResleepAfterOtherWakeMs);
      lastInputMs_ = millis() - (standby_time::kLightSleepIdleMs - standby_time::kResleepAfterOtherWakeMs);
      return true;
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
  if (tryLightSleep(millis() - lastInputMs_)) return;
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
