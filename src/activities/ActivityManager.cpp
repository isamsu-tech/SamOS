#include "ActivityManager.h"

#include <BoardConfig.h>
#include <FontCacheManager.h>
#include <FsHelpers.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <Memory.h>
#include <VectorFontSupport.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "NetworkStartup.h"
#include "OpdsServerStore.h"
#ifndef SAMOS_LEGACY_PRODUCT
#include "apps/2048/Game2048Activity.h"
#include "apps/avatar/UglyAvatarActivity.h"
#include "apps/buddy/BuddyActivity.h"
#include "apps/minesweeper/MinesweeperMenuActivity.h"
#include "apps/pixel-switch/PixelSwitchActivity.h"
#include "apps/sokoban/SokobanGameActivity.h"
#include "apps/sudoku/SudokuMenuActivity.h"
#include "apps/woodfish/WoodfishActivity.h"
#ifdef ENABLE_CHINESE_VERSION
#include "apps/chinese-chess/ChineseChessMenuActivity.h"
#endif
#endif
#include "apps/AppsMenuActivity.h"
#ifndef SAMOS_LEGACY_PRODUCT
#include "apps/airpage/AirPageActivity.h"
#endif
#ifdef SAMOS_PRODUCT
#include "apps/dictionary/DictionaryActivity.h"
#include "BleInput.h"
#include "sam/SamAudio.h"
#include "sam/SamRadio.h"
#include "sam/SamBtAudio.h"
#include "apps/music/MusicActivity.h"
#include "apps/pomodoro/PomodoroActivity.h"
#include "apps/recorder/RecorderActivity.h"
#include "apps/sudoku/SudokuMenuActivity.h"
#endif
#include "apps/calculator/CalculatorActivity.h"
#include "components/SubpageLayout.h"
#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
#include "apps/weread/WeReadActivity.h"
#endif
#ifndef SAMOS_PRODUCT
#include "apps/gomoku/GomokuMenuActivity.h"
#endif
#ifndef SAMOS_LEGACY_PRODUCT
// SamOS replaces the stock reading-stats suite with one page; leaving these out
// lets the linker drop about 50 KB of pages nothing on SamOS can reach.
#include "apps/reading-stats/ReadingStatsActivity.h"
#include "apps/reading-stats/ReadingStatsMenuActivity.h"
#endif
#include "apps/standby/StandbyActivity.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "apps/reading-stats/SamReadingStatsActivity.h"
#include "apps/standby/SamStandbySettingsActivity.h"
#endif
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "components/HeaderBackTapTarget.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "home/SamStorageActivity.h"
#endif
#include "home/HomeActivity.h"
#include "home/InxRecentActivity.h"
#include "home/RecentBooksActivity.h"
#include "library/LibraryListActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "network/UsbDriveActivity.h"
#include "plugins/PluginCatalogActivity.h"
#include "reader/ReaderActivity.h"
#include "settings/OpdsServerListActivity.h"
#ifdef SAMOS_PRODUCT
#include "sam/SamAlarm.h"
#include "settings/SamAlarmActivity.h"
#endif
#include "settings/SettingsActivity.h"
#include "util/FrontlightPanelActivity.h"
#include "util/ScreenshotUtil.h"
#include "util/FullScreenMessageActivity.h"
#include "util/ImageViewerActivity.h"
#include "util/UserGuide.h"

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

extern HalGPIO gpio;

void ActivityManager::begin() {
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
#if CROSSPOINT_VECTOR_FONTS || FREEINK_DEVICE_EEGO_A4
  // FreeType rasterization runs on this task, and the deepest observed chain
  // is a glyph fault DURING LAYOUT: expat + parser + line-layout frames
  // (~3.5KB on Xtensa) with the scan converter's FT_RENDER_POOL_SIZE (4KB)
  // stack-resident band pool on top — a measured ~8KB peak that trips the
  // canary on an 8KB stack. Vector-font boards all have PSRAM-class RAM.
  constexpr uint32_t renderTaskStackBytes = 16384;
#else
  constexpr uint32_t renderTaskStackBytes = 8192;
#endif
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          renderTaskStackBytes,  // Stack size
                          this,                  // Parameters
                          1,                     // Priority
                          &renderTaskHandle,     // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
namespace {
// The UI draws in black and white so every touch gets the fast refresh (~230 ms), which
// leaves curves and text edges stepped: a 300 ppi screen that looks like 200 ppi. Once
// input has been quiet this long, the same screen is redrawn into the 16-level frame and
// committed with the no-flash text-turn waveform, so a screen at rest looks like the
// reader's anti-aliased text. The next touch goes back to the fast B/W refresh; the panel
// keeps the 16-level state, so its gray edge pixels are driven back cleanly.
constexpr uint32_t kGraySettleDelayMs = 1500;

// Off for now: on device a settle occasionally left the panel out of step with the
// driver (two screens superimposed until a full refresh), cause not yet found. The
// anti-aliased drawing it uses stays in place for when it returns.
bool graySettleAllowed() { return false; }
}  // namespace
#endif

void ActivityManager::renderTaskLoop() {
  auto waitTicks = portMAX_DELAY;
  auto idleDelayTicks = portMAX_DELAY;
  uint32_t idleGeneration = 0;
  [[maybe_unused]] bool graySettlePending = false;
  while (true) {
    const bool idleArmed = waitTicks != portMAX_DELAY;
    const bool foreground = ulTaskNotifyTake(pdTRUE, waitTicks) != 0;
    waitTicks = portMAX_DELAY;
    // Name why an armed idle pass did not run; a reader page cache that never fills
    // looks the same from outside whichever of these fired.
    if (idleArmed && foreground) {
      LOG_DBG("ACT", "Idle render: preempted by an update");
    } else if (idleArmed && idleRenderCancelled(idleGeneration)) {
      const uint32_t generation = idleRenderGeneration.load(std::memory_order_relaxed);
      const bool byInput = idleGeneration != generation;
      LOG_DBG("ACT", "Idle render: cancelled (%s)",
              byInput ? lastIdleCancel.load(std::memory_order_relaxed)
                      : (isSwitchPending() ? "switch pending" : "update requested"));
      // One idle attempt per render, but a page turn's own touch-up or key release lands
      // during that render and used to spend the attempt: on device the reader's page
      // cache hit about 1 turn in 40. Input that queues no render re-arms the wait, so
      // the pass runs once input has been quiet for the delay. Anything that does render
      // (a turn, a switch, an update) arrives as a foreground wake instead.
      if (byInput && lastIdleCancelRearms.load(std::memory_order_relaxed) && !isSwitchPending() &&
          !requestedUpdate.load()) {
        idleGeneration = generation;
        waitTicks = idleDelayTicks;
        continue;
      }
    }
    RenderLock lock;
    if (currentActivity && pendingAction.load() == PendingAction::None) {
      HalPowerManager::Lock powerLock;
      if (foreground) {
        // Some renderers release the lock, so read activity-owned metadata
        // before calling them. Input during the render also cancels its idle pass.
        auto delayMs = currentActivity->idleRenderDelayMs();
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
        graySettlePending = delayMs == 0 && currentActivity->wantsGraySettle() && graySettleAllowed();
        if (graySettlePending) delayMs = kGraySettleDelayMs;
#endif
        idleGeneration = idleRenderGeneration.load(std::memory_order_relaxed);
        display.setInverted(SETTINGS.screenInverted != 0);
        currentActivity->render(std::move(lock));
        idleDelayTicks = delayMs != 0 ? pdMS_TO_TICKS(delayMs) : portMAX_DELAY;
        waitTicks = idleDelayTicks;
      } else if (!idleRenderCancelled(idleGeneration)) {
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
        if (graySettlePending) {
          graySettlePending = false;
          settleToGray(std::move(lock), idleGeneration);
        } else {
          currentActivity->renderIdle(idleGeneration);
        }
#else
        currentActivity->renderIdle(idleGeneration);
#endif
      }
    }
    // An idle timeout must never acknowledge requestUpdateAndWait(): its
    // notification may have arrived while the idle callback was cancelling.
    if (!foreground) continue;
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerSpinlock);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO
void ActivityManager::settleToGray(RenderLock&& lock, const uint32_t generation) {
  if (!renderer.beginGrayscale16()) return;
  const unsigned long started = millis();
  renderer.setDisplayCapture(true);
  currentActivity->render(std::move(lock));
  renderer.setDisplayCapture(false);
  if (!renderer.isGrayscale16Active()) return;
  if (idleRenderCancelled(generation)) {
    // Input arrived while drawing: the B/W frame on the glass is still current.
    renderer.cancelGrayscale16();
    LOG_DBG("ACT", "Gray settle: cancelled by input");
    return;
  }
#if !defined(SIMULATOR)
  // The text-turn waveform only drives pixels it believes changed, so small errors in
  // the panel's real state build up across fast refreshes and settles (old screens show
  // through). Every few settles is a full GC16 clean instead.
  static uint8_t settles = 0;
  constexpr uint8_t kCleanEvery = 8;
  settles = static_cast<uint8_t>((settles + 1) % kCleanEvery);
  display.setNextGray16Profile(settles == 0 ? 2 : 1);
#endif
  const bool committed = renderer.commitGrayscale16();
  LOG_DBG("ACT", "Gray settle: %s in %lu ms", committed ? "done" : "failed", millis() - started);
}
#endif

void ActivityManager::loop() {
#if defined(SAMOS_LEGACY_PRODUCT) && FREEINK_DEVICE_READPICO && !defined(SIMULATOR)
  {
    // Page turns and UI frames leave the panel rails up so the next frame starts at once;
    // held up while nothing is driven, they let charge build in the film until old pages
    // show through new ones. Drop them once frames have stopped for a few seconds (the
    // PMIC's own 500 ms off-hold falls in the idle time). Never during a frame push.
    RenderLock railsLock(RenderLock::Mode::Try);
    if (railsLock.ownsLock()) display.railsOffIfIdle(3000);
  }
#endif
  if (mappedInput.consumeSuppressedRelease()) {
    resetHomeStandbyInput();
    return;
  }

  if (currentActivity && currentActivity->requiresExclusiveStorageLoop()) {
    currentActivity->loop();
    // An exclusive-storage activity must restart rather than navigate away:
    // processing a pending action here could re-enable filesystem users while
    // the USB host still owns the raw SD card.
    if (requestedUpdate.exchange(false) && renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
    return;
  }

  if (currentActivity && pendingAction.load() == PendingAction::None) {
#ifdef SAMOS_LEGACY_PRODUCT
    // Standby WiFi restore (v3.49): Standby disconnected the station
    // for light sleep and armed the snapshot SSID; the bounded re-join
    // starts only once Standby is out of the stack entirely (the alarm
    // ring over Standby must not rejoin under the rest picture) and
    // never on the Sleep/Boot screens (shutdown route). Monitoring an
    // already-started join continues regardless, so its deadline
    // teardown still runs if Standby is re-entered mid-join.
    {
      bool standbyInStack = standbyShowing();
      for (const auto& activity : stackActivities) {
        if (activity->name == "Standby") standbyInStack = true;
      }
      const bool mayStartRestore =
          !standbyInStack && currentActivity->name != "Sleep" && currentActivity->name != "Boot";
      // A network page opened inside the restore window owns the radio
      // join now; cancel so the restore deadline cannot tear its join
      // down. Radio counts only while a stream is actually live, so
      // local music playback keeps the bounded restore.
      const std::string& currentName = currentActivity->name;
      bool radioOwnsWifi = false;
#ifdef SAMOS_PRODUCT
      const auto radioState = sam::SamRadio::instance().state();
      radioOwnsWifi = radioState == sam::RadioState::Connecting || radioState == sam::RadioState::Buffering ||
                      radioState == sam::RadioState::Playing;
#endif
      if (radioOwnsWifi || currentName == "WifiSelection" || currentName == "NetworkModeSelection" ||
          currentName == "CrossPointWebServer" || currentName == "CalibreConnect" ||
          currentName == "SamWebDavSync" || currentName == "Xiaozhi" || currentName == "KOReaderSync" ||
          currentName == "ClockSync" || currentName == "FontDownload" || currentName == "DictionaryDownload" ||
          currentName == "OtaUpdate" || currentName == "WallpaperDownload") {
        NetworkStartup::cancelStandbyWifiRestore();
      } else {
        NetworkStartup::pumpStandbyWifiRestore(renderer, mayStartRestore);
      }
    }
#endif
#ifdef SAMOS_PRODUCT
    // Daily alarm: checked every main-loop pass while awake. The ring
    // screen is pushed over the current activity (reader, standby, home)
    // and pops back to it when stopped. Never over Boot/Sleep, and deep
    // sleep is not woken for it (see sam/SamAlarm.h).
    if (currentActivity->name != "Boot" && currentActivity->name != "Sleep" &&
        currentActivity->name != "SamAlarmRing" && sam::alarmDue()) {
      auto ring = makeUniqueNoThrow<SamAlarmRingActivity>(renderer, mappedInput);
      if (ring) {
        pushActivity(std::move(ring));
        return;
      }
      LOG_ERR("ACT", "OOM: alarm ring activity");
    }
#endif
    if (handleMainTabInput()) {
      resetHomeStandbyInput();
      return;
    }
#ifdef SAMOS_LEGACY_PRODUCT
    // Standby is the screen at rest: only the side key (or Back) leaves it. Edge swipes
    // must not pull the control center or Home over it.
    const bool atRest = standbyShowing();
#else
    constexpr bool atRest = false;
#endif
    if (!atRest && !currentActivity->isHomeActivity() && mappedInput.wasHomeGesture()) {
      resetHomeStandbyInput();
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goHome();
      return;
    }

    // Touch users can also open the global control center from the status bar.
    bool statusBarTap = false;
#ifdef SAMOS_LEGACY_PRODUCT
    const bool statusTapOpensPanel = SETTINGS.samGestureStatus != 0;  // Settings -> Gestures
#else
    constexpr bool statusTapOpensPanel = true;
#endif
    if (mappedInput.hasTouch() && statusTapOpensPanel) {
      int tx = 0;
      int ty = 0;
      if (currentActivity->usesMainTabBar()) {
        const Rect status = currentActivity->mainTabLayout().statusBar;
        statusBarTap = mappedInput.wasScreenTapped(tx, ty) && tx >= status.x && tx < status.x + status.width &&
                       ty >= status.y && ty < status.y + status.height;
      } else if (currentActivity->name == "Home" || currentActivity->name == "FileBrowser" ||
                 currentActivity->name == "Settings" || currentActivity->name == "NetworkModeSelection") {
        statusBarTap =
            mappedInput.wasScreenTapped(tx, ty) && ty >= 0 && ty < 44 && !HeaderBackTapTarget::contains(tx, ty);
      }
    }
    if (!atRest && currentActivity->name != "FrontlightPanel" && (statusBarTap || mappedInput.wasLightPanelGesture())) {
      resetHomeStandbyInput();
      // Over a book the panel adds its reading controls.
      const bool overReader = currentActivity->name == "EpubReader" || currentActivity->name == "XtcReader";
      auto panel = makeUniqueNoThrow<FrontlightPanelActivity>(renderer, mappedInput, overReader);
      if (!panel) {
        LOG_ERR("ACT", "OOM: frontlight panel (%u bytes)", static_cast<unsigned>(sizeof(FrontlightPanelActivity)));
        return;
      }
      pushActivity(std::move(panel));
      return;
    }

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    if (!handleHomeStandbyInput()) currentActivity->loop();
  }

  while (pendingAction.load() != PendingAction::None) {
    if (pendingAction.load() == PendingAction::Pop) {
      if (RenderLock::peek()) break;
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction.store(PendingAction::None);
        continue;
      }

      ActivityResult pendingResult = std::move(currentActivity->result);

      // Destroy the current activity
      exitActivity(lock);
      pendingAction.store(PendingAction::None);

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goHome();
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        resetHomeStandbyInput();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // The popped screen owned the framebuffer; incremental renderers
        // underneath (SamOS Home) must redraw in full, not just their delta.
        currentActivity->onReturnFromPushedActivity();

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction.load() == PendingAction::None) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      if (RenderLock::peek()) break;
      RenderLock lock;

      if (pendingAction.load() == PendingAction::Replace) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction.load() == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        // The parent's header back rect must not route taps on the pushed
        // screen (which may draw no header of its own).
        HeaderBackTapTarget::clear();
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
      }
      pendingAction.store(PendingAction::None);
      currentActivity = std::move(pendingActivity);
      resetHomeStandbyInput();

      // Drop any one-shot tap/release edge events the outgoing activity already
      // consumed this frame. The SDK's InputManager clears these in update(),
      // but a pushActivity runs mid-frame; without this, the incoming activity
      // re-reads the same tap and double-activates (observed crash with WeRead:
      // the second activation hit WiFi/render-lock interleaving and tripped
      // FreeRTOS xTaskPriorityDisinherit on the rendering mutex).
#if !defined(SIMULATOR)
      gpio.clearTouchTapEvent();
#endif

      lock.unlock();  // onEnter may acquire its own lock
      currentActivity->onEnter();

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  if (pendingAction.load() == PendingAction::None && requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }

  // Control-center screenshot: the panel armed this and closed. Only capture
  // once the panel is really gone (not merely pop-pending) and the screen
  // underneath has repainted into the framebuffer, so the image is the
  // restored page, not the panel. v1.4 captured the panel on device: a
  // single requestUpdateAndWait() can return on a stale task notification
  // left in this task's count before the repaint runs. Waiting twice makes
  // the second wait either ride the in-flight repaint's completion or queue
  // a fresh repaint and wait for that, so the framebuffer is the underlying
  // screen either way. The saved/failed popup is drawn after the file is
  // written and restored away, so it is never part of the image.
  if (pendingAction.load() == PendingAction::None && currentActivity &&
      currentActivity->name != "FrontlightPanel" && ScreenshotUtil::deferredScreenshotPending() &&
      ScreenshotUtil::consumeDeferredScreenshot()) {
    requestUpdateAndWait();
    requestUpdateAndWait();
    ScreenshotUtil::takeScreenshot(renderer, /*messageFeedback=*/true);
  }
}

void ActivityManager::resetHomeStandbyInput() {
  standbyBackState = mappedInput.isPressed(MappedInputManager::Button::Back) ? StandbyBackState::WaitingForRelease
                                                                             : StandbyBackState::Idle;
}

bool ActivityManager::handleHomeStandbyInput() {
  const bool eligible =
      currentActivity && (currentActivity->isHomeActivity() ||
                          (currentActivity->usesMainTabBar() && currentActivity->mainTab() == MainTab::Recent &&
                           mainTabFocus == MainTabFocus::Tabs));
  if (!eligible || !SETTINGS.standbyShortcutEnabled) {
    resetHomeStandbyInput();
    return false;
  }

  const bool pressed = mappedInput.wasPressed(MappedInputManager::Button::Back);
  const bool released = mappedInput.wasReleased(MappedInputManager::Button::Back);
#ifdef SAMOS_LEGACY_PRODUCT
  // Standby is never a touch gesture on Home: a rightward swipe from the left quarter
  // of the screen counts as Back, and turning the 最近翻过 page from its left book put
  // the device into Standby, whose brand screen reads as a reboot. Standby stays on
  // its own entries (Apps -> Standby, the physical keys).
  if (mappedInput.hasTouch() && mappedInput.wasBackGesture()) {
    resetHomeStandbyInput();
    return false;
  }
#endif
  // Touch Back gestures publish a complete pair in one frame, independent of
  // an inherited physical hold. They remain usable through the release barrier.
  if (pressed && released) {
    standbyBackState = StandbyBackState::Idle;
    goToStandby();
    return true;
  }

  switch (standbyBackState) {
    case StandbyBackState::Idle:
      if (pressed) standbyBackState = StandbyBackState::Pressed;
      break;
    case StandbyBackState::Pressed:
      if (released) {
        standbyBackState = StandbyBackState::Idle;
        goToStandby();
        return true;
      }
      if (!mappedInput.isPressed(MappedInputManager::Button::Back)) standbyBackState = StandbyBackState::Idle;
      break;
    case StandbyBackState::WaitingForRelease:
      if (!mappedInput.isPressed(MappedInputManager::Button::Back)) standbyBackState = StandbyBackState::Idle;
      break;
  }
  // Home Activities no longer handle Back themselves; ignored releases must
  // still allow independent touch input, including on the release frame.
  return false;
}

bool ActivityManager::handleMainTabInput() {
  if (!currentActivity || !currentActivity->usesMainTabBar()) return false;

  const MainTab currentTab = currentActivity->mainTab();
  const Rect tabBar = currentActivity->mainTabLayout().tabBar;
  const auto insideTabs = [&tabBar](const int x, const int y) {
    return x >= tabBar.x && x < tabBar.x + tabBar.width && y >= tabBar.y && y < tabBar.y + tabBar.height;
  };

  int x = 0;
  int y = 0;
  if (mappedInput.wasScreenTapped(x, y)) {
    if (insideTabs(x, y)) {
      const MainTab target = MainTabs::fromX(x - tabBar.x, tabBar.width);
      if (target != MainTab::None) {
        mainTabFocus = MainTabFocus::Content;
        if (target != currentTab)
          goToMainTab(target);
        else
          requestUpdate();
      }
      return true;
    }
    if (mainTabFocus == MainTabFocus::Tabs) {
      mainTabFocus = MainTabFocus::Content;
      requestUpdate();
    }
    return false;
  }

  if (mainTabFocus == MainTabFocus::Tabs && mappedInput.wasScreenTouchDown(x, y) && !insideTabs(x, y)) {
    mainTabFocus = MainTabFocus::Content;
    requestUpdate();
    return false;
  }

  if (mainTabEntryReleasePending) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
        mappedInput.wasReleased(MappedInputManager::Button::Down))
      mainTabEntryReleasePending = false;
    return true;
  }

  switch (mainTabFocus) {
    case MainTabFocus::Tabs:
      if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
        goToMainTab(MainTabs::adjacent(currentTab, -1));
        return true;
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
        goToMainTab(MainTabs::adjacent(currentTab, 1));
        return true;
      }
      if (mappedInput.isPressed(MappedInputManager::Button::Left) ||
          mappedInput.isPressed(MappedInputManager::Button::Right)) {
        return true;
      }

      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        mainTabFocus = MainTabFocus::Content;
        requestUpdate();
        return true;
      }
      if (mappedInput.isPressed(MappedInputManager::Button::Confirm)) return true;

      if (mappedInput.wasPressed(MappedInputManager::Button::Down)) {
        mainTabFocus = MainTabFocus::Content;
        mainTabEntryReleasePending = true;
        currentActivity->selectMainTabContentEdge(MainTabContentEdge::First);
        requestUpdate();
        return true;
      }
      if (mappedInput.wasPressed(MappedInputManager::Button::Up)) {
        mainTabFocus = MainTabFocus::Content;
        mainTabEntryReleasePending = true;
        currentActivity->selectMainTabContentEdge(MainTabContentEdge::Last);
        requestUpdate();
        return true;
      }

      // Recent's Back is owned by the shared home Standby handler.
      if (currentTab == MainTab::Recent) return false;
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        goToMainTab(MainTabs::backTarget(currentTab));
        return true;
      }
      return mappedInput.isPressed(MappedInputManager::Button::Back);

    case MainTabFocus::Content:
      if (!currentActivity->mainTabBackReturnsToTabs()) return false;
      if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        mainTabFocus = MainTabFocus::Tabs;
        requestUpdate();
        return true;
      }
      return mappedInput.isPressed(MappedInputManager::Button::Back);
  }
  return false;
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
    currentActivity->onExit();
    currentActivity.reset();
  }
  // The outgoing screen's header back button must not eat taps on the next
  // screen; the next header draw re-records it.
  HeaderBackTapTarget::clear();
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  cancelIdleRender();
  mappedInput.resetHomeButtonInput();
  standbyBackState = StandbyBackState::Idle;
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    resetHomeStandbyInput();
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer() { goToFileTransfer(/*wifiOrHotspotOnly=*/false); }

void ActivityManager::goToFileTransfer(const bool wifiOrHotspotOnly) {
  replaceActivityWith<CrossPointWebServerActivity>(/*startInJoinNetwork=*/false, wifiOrHotspotOnly);
}

void ActivityManager::goToJoinNetwork() {
  // Post heap-defrag reboot: enter the web-server activity straight in Join
  // Network mode (skips mode selection, does not reboot again).
  replaceActivityWith<CrossPointWebServerActivity>(/*startInJoinNetwork=*/true);
}

void ActivityManager::goToUsbDrive() {
#if FREEINK_CAP_USB_MSC
  auto activity = makeUniqueNoThrow<UsbDriveActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: USB Drive activity");
    return;
  }
  replaceActivity(std::move(activity));
#else
  LOG_ERR("ACT", "USB Drive requested in a build without USB Drive capability");
#endif
}

void ActivityManager::goToSettings() { replaceActivityWith<SettingsActivity>(); }

#ifndef SAMOS_LEGACY_PRODUCT
void ActivityManager::goToUglyAvatar() { replaceActivityWith<UglyAvatarActivity>(); }
#endif

void ActivityManager::goToFileBrowser(std::string path) { replaceActivityWith<FileBrowserActivity>(std::move(path)); }

void ActivityManager::goToRecentBooks() { replaceActivityWith<RecentBooksActivity>(); }

void ActivityManager::goToInxRecent() { replaceActivityWith<InxRecentActivity>(); }

void ActivityManager::goToMainTab(const MainTab tab) {
  mainTabEntryReleasePending = false;
  switch (tab) {
    case MainTab::Recent:
      goToInxRecent();
      return;
    case MainTab::Library:
#ifdef SAMOS_LEGACY_PRODUCT
      goToLibrary();
#else
      goToFileBrowser();
#endif
      return;
    case MainTab::StorageFiles:
#ifdef SAMOS_LEGACY_PRODUCT
      replaceActivityWith<SamStorageActivity>();
#endif
      return;
    case MainTab::Settings:
      goToSettings();
      return;
    case MainTab::Statistics:
      goToReadingStats();
      return;
    case MainTab::Apps:
      goToApps();
      return;
    case MainTab::None:
      return;
  }
}

void ActivityManager::goToLibrary() {
  auto activity = makeUniqueNoThrow<LibraryListActivity>(renderer, mappedInput);
  if (!activity) {
    LOG_ERR("ACT", "OOM: library activity");
    return;
  }
  replaceActivity(std::move(activity));
}

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivityWith<OpdsBookBrowserActivity>(servers[0]);
  } else {
    replaceActivityWith<OpdsServerListActivity>(true);
  }
}

void ActivityManager::goToPlugins(bool showOpds) {
  replaceActivityWith<PluginCatalogActivity>(showOpds, /*rootMode=*/true);
}

void ActivityManager::goToReader(std::string path, const bool allowFastInitialRefresh) {
  if (path.empty()) {
    goToFileBrowser("/");
    return;
  }
  if (FsHelpers::hasImageExtension(path)) {
    replaceActivityWith<ImageViewerActivity>(std::move(path));
    return;
  }
  auto activity = ReaderActivity::create(renderer, mappedInput, std::move(path), allowFastInitialRefresh);
  if (activity) replaceActivity(std::move(activity));
}

void ActivityManager::goToSleep(bool fromTimeout) {
  if (replaceActivityWith<SleepActivity>(fromTimeout)) {
    loop();  // The caller sleeps immediately after this returns, so render now.
  }
}

void ActivityManager::goToBoot() { replaceActivityWith<BootActivity>(); }

bool ActivityManager::goToPostOtaBoot(bool allowAutoPreload) {
  return replaceActivityWith<BootActivity>(BootActivity::Mode::PostOta, allowAutoPreload);
}

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style) {
  replaceActivityWith<FullScreenMessageActivity>(std::move(message), style);
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem) {
  if (!CrossPointSettings::requiresOnboarding(SETTINGS.onboardingVersion)) {
#ifdef SAMOS_PRODUCT
    // The bundled Chinese guide is Simplified content; it displays correctly
    // with the SamOS font union. A Traditional guide is later content work.
    UserGuide::installIfPending(true);
#else
    UserGuide::installIfPending(static_cast<Language>(SETTINGS.language) == Language::ZH_CN);
#endif
  }
  if (SETTINGS.uiTheme == CrossPointSettings::UI_THEME::INX) {
    mainTabFocus = MainTabFocus::Tabs;
    mainTabEntryReleasePending = false;
    goToInxRecent();
    return;
  }
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "Library") {
      initialMenuItem = HomeMenuItem::LIBRARY;
    } else if (activityName == "OpdsBookBrowser") {
      initialMenuItem = HomeMenuItem::OPDS_BROWSER;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
    } else if (activityName == "Settings") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    }
  }
  replaceActivityWith<HomeActivity>(initialMenuItem);
}
void ActivityManager::goToCrashReport() { replaceActivityWith<CrashActivity>(); }

void ActivityManager::goToApps() { replaceActivityWith<AppsMenuActivity>(); }

#ifdef SAMOS_LEGACY_PRODUCT
void ActivityManager::goToReadingStatsMenu() { goToSamReadingStats(); }
#else
void ActivityManager::goToReadingStatsMenu() { replaceActivityWith<ReadingStatsMenuActivity>(); }
#endif
#ifdef SAMOS_LEGACY_PRODUCT
void ActivityManager::goToSamReadingStats() { replaceActivityWith<SamReadingStatsActivity>(); }
#endif

#ifdef SAMOS_LEGACY_PRODUCT
void ActivityManager::goToReadingStats() { goToSamReadingStats(); }
#else
void ActivityManager::goToReadingStats() { replaceActivityWith<ReadingStatsActivity>(true); }
#endif

#ifndef SAMOS_PRODUCT
void ActivityManager::goToGomoku() { replaceActivityWith<GomokuMenuActivity>(); }
#endif

#if !defined(SAMOS_LEGACY_PRODUCT) || defined(SAMOS_PRODUCT)
void ActivityManager::goToSudoku() { replaceActivityWith<SudokuMenuActivity>(); }
#endif

#ifdef SAMOS_PRODUCT
void ActivityManager::goToDictionary() { replaceActivityWith<DictionaryActivity>(); }
void ActivityManager::goToPomodoro() { replaceActivityWith<PomodoroActivity>(); }
void ActivityManager::goToMusic(bool autoPlay) {
  replaceActivityWith<MusicActivity>(std::string{}, false, autoPlay);
}
void ActivityManager::pushMusicFile(std::string path) {
  auto activity = makeUniqueNoThrow<MusicActivity>(renderer, mappedInput, std::move(path), /*returnToCaller=*/true);
  if (!activity) {
    LOG_ERR("ACT", "OOM: music activity");
    return;
  }
  pushActivity(std::move(activity));
}
void ActivityManager::pushMusic() {
  // Empty initialPath + autoPlay=false: MusicActivity neither starts nor
  // restarts a track on entry, so a track already playing (or paused)
  // carries on untouched; returnToCaller makes Back pop back to the
  // reader underneath instead of replacing it via Apps.
  pushMusicFile(std::string{});
}
void ActivityManager::goToRecorder(bool autoRecord) { replaceActivityWith<RecorderActivity>(autoRecord); }
#endif

#ifndef SAMOS_LEGACY_PRODUCT

void ActivityManager::goToSokoban() { replaceActivityWith<SokobanGameActivity>(); }

void ActivityManager::goToMinesweeper() { replaceActivityWith<MinesweeperMenuActivity>(); }

void ActivityManager::goToGame2048() { replaceActivityWith<Game2048Activity>(); }

void ActivityManager::goToPixelSwitch() { replaceActivityWith<PixelSwitchActivity>(); }

void ActivityManager::goToWoodfish() { replaceActivityWith<WoodfishActivity>(); }

void ActivityManager::goToBuddy() { replaceActivityWith<BuddyActivity>(); }

#ifdef ENABLE_CHINESE_VERSION
void ActivityManager::goToChineseChess() { replaceActivityWith<ChineseChessMenuActivity>(); }
#endif
#endif

void ActivityManager::goToCalculator() { replaceActivityWith<CalculatorActivity>(); }

#ifndef SAMOS_LEGACY_PRODUCT
void ActivityManager::goToAirPage() { replaceActivityWith<AirPageActivity>(); }
#endif

void ActivityManager::goToStandby() { replaceActivityWith<StandbyActivity>(); }

bool ActivityManager::atRestShowing() const {
  return currentActivity && (currentActivity->name == "Standby" || currentActivity->name == "Sleep");
}

#ifdef SAMOS_LEGACY_PRODUCT
bool ActivityManager::standbyShowing() const { return currentActivity && currentActivity->name == "Standby"; }

void ActivityManager::openStandby() {
  if (standbyShowing() || isSwitchPending()) return;
  auto standby = makeUniqueNoThrow<StandbyActivity>(renderer, mappedInput);
  if (!standby) {
    LOG_ERR("ACT", "OOM: standby");
    return;
  }
  pushActivity(std::move(standby));
}

void ActivityManager::closeStandby(const bool wakeToHome) {
  if (!standbyShowing() || isSwitchPending()) return;
  // Wake over the reader returns to the book (SamOS v2.5 report: reading ->
  // Standby -> power woke on Home instead of the page left open, a v1.8
  // side effect). openStandby() pushed Standby over the reader, so the
  // ReaderActivity -- book, section, page, overlay state -- is still alive
  // on the stack; popping Standby restores that exact screen with no saved
  // state to reload. This is the same pop the Back key in Standby already
  // does (StandbyActivity::loop finish()). It cannot repeat the v1.8
  // flash-only wake: that was popping to an incremental page (Home with
  // samRenderedFocus already set drew nothing/partial and spent the FULL
  // override on that frame), while the reader's render() always redraws
  // the whole page from state. Standby::onExit() arms the one-shot FULL
  // override under the RenderLock while the pop is processed, so no Standby
  // render can spend it first and the reader's first frame goes out FULL.
  // Only the reader itself qualifies, by name like the control-center
  // overReader check: a dialog/panel pushed over the book (slider,
  // FrontlightPanel) draws over the framebuffer underneath, which Standby
  // owns now, so those keep the Home wake below. Music qualifies too
  // (v3.38 user report: standby over the music page woke on Home):
  // its render() redraws the whole page once the partial-progress
  // flags are cleared in onReturnFromPushedActivity().
  if (!wakeToHome && !stackActivities.empty() &&
      (stackActivities.back()->name == "EpubReader" || stackActivities.back()->name == "XtcReader" ||
       stackActivities.back()->name == "Music")) {
    LOG_DBG("ACT", "Wake from Standby back to %s", stackActivities.back()->name.c_str());
    popActivity();
    return;
  }
  // Wake over anything else lands on Home, with a complete redraw (SamOS
  // v1.8 report: power in Standby only flashed and never reached the main
  // screen). Popping back to the page underneath made the wake frame depend
  // on that page's incremental state: a Home under Standby had
  // samRenderedFocus already set, so its full redraw went out FAST unless
  // Standby::onExit's one-shot FULL override survived until that exact
  // displayBuffer(). Replacing with a fresh Home clears the stack and
  // re-runs onEnter(), which queues the sticky Full dirty bit with
  // samRenderedFocus = -1, so the first Home frame is drawn whole and
  // presented FULL no matter what consumed the override. The override
  // itself is only armed in Standby::onExit(), which runs under the
  // RenderLock while the replace is processed, so no Standby render can
  // spend it on a flash of the rest picture first.
  goHome();
  if (!isSwitchPending() && standbyShowing()) {
    // Home allocation failed (logged in replaceActivityWith): still leave
    // Standby rather than strand the wake press on the rest picture.
    LOG_ERR("ACT", "Wake-to-Home failed; popping Standby instead");
    popActivity();
  }
}
#endif
#ifdef SAMOS_LEGACY_PRODUCT
void ActivityManager::goToStandbySettings() { replaceActivityWith<SamStandbySettingsActivity>(); }
#endif

#if defined(ENABLE_CHINESE_VERSION) && !defined(SAMOS_PRODUCT)
void ActivityManager::goToWeRead() { replaceActivityWith<WeReadActivity>(); }
#endif

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  cancelIdleRender();
  mappedInput.resetHomeButtonInput();
  standbyBackState = StandbyBackState::Idle;
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  cancelIdleRender();
  mappedInput.resetHomeButtonInput();
  standbyBackState = StandbyBackState::Idle;
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

bool ActivityManager::preventAutoSleep() const {
#ifdef SAMOS_PRODUCT
  // Background music/recording must not be cut by the idle timeout even
  // when the foreground page (e.g. the reader) does not opt out itself.
  if (sam::SamAudio::instance().busyForSleep()) return true;
#endif
  return currentActivity && currentActivity->preventAutoSleep();
}

#ifdef SAMOS_LEGACY_PRODUCT
bool ActivityManager::standbyLightSleepBlocked() const {
#ifdef SAMOS_PRODUCT
  // Music/radio playback and recording keep running under Standby by
  // design (wake retains the music page); light sleep would stall the
  // I2S/DMA feed and the radio worker, so those standbys stay awake.
  if (sam::SamAudio::instance().busyForSleep()) return true;
  // Radio Error is terminal (worker exited); only a live stream blocks.
  const auto radioState = sam::SamRadio::instance().state();
  if (radioState == sam::RadioState::Connecting || radioState == sam::RadioState::Buffering ||
      radioState == sam::RadioState::Playing) {
    return true;
  }
  if (sam::alarmRinging()) return true;
#endif
  // A connected page turner would be dropped by controller sleep and
  // its reconnect is the turner's choice, not ours; stay awake while
  // it is connected. Scanning-not-connected may sleep: the lifecycle
  // in main.cpp re-checks on wake.
  if (bleinput::isConnected()) return true;
  // Anything under Standby that asked not to auto-sleep (Xiaozhi
  // session, web server/hotspot, Pomodoro running, pairing view,
  // file copy, USB drive...) keeps the device awake the same way.
  for (const auto& activity : stackActivities) {
    if (activity->preventAutoSleep()) return true;
  }
  return false;
}
bool ActivityManager::standbyAwakeBudgetExempt() const {
#ifdef SAMOS_PRODUCT
  if (sam::SamAudio::instance().busyForSleep()) return true;
  const auto radioState = sam::SamRadio::instance().state();
  if (radioState == sam::RadioState::Connecting || radioState == sam::RadioState::Buffering ||
      radioState == sam::RadioState::Playing) {
    return true;
  }
  if (sam::alarmRinging()) return true;
#endif
  for (const auto& activity : stackActivities) {
    if (!activity->preventAutoSleep()) continue;
    if (activity->name == "Xiaozhi" || activity->name == "CrossPointWebServer" ||
        activity->name == "Pomodoro" || activity->name == "UsbDrive") {
      return true;
    }
  }
  return false;
}
#endif

bool ActivityManager::requiresExclusiveStorageLoop() const {
  return currentActivity && currentActivity->requiresExclusiveStorageLoop();
}

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

bool ActivityManager::keepsBluetoothAlive() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->keepsBluetoothAlive(); }) ||
         (currentActivity && currentActivity->keepsBluetoothAlive());
}

bool ActivityManager::deferBluetoothStart() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->deferBluetoothStart(); }) ||
         (currentActivity && currentActivity->deferBluetoothStart());
}

bool ActivityManager::handleForcedRefresh() {
  cancelIdleRender();
  return currentActivity && currentActivity->handleForcedRefresh();
}

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

void ActivityManager::prepareForSleep() {
  RenderLock lock;
  for (const auto& activity : stackActivities) activity->prepareForSleep();
  if (currentActivity) currentActivity->prepareForSleep();
}

void ActivityManager::requestUpdate(bool immediate) {
  cancelIdleRender();
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestUpdateAndWait() {
  cancelIdleRender();
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  bool holdingRenderLock = (xSemaphoreGetMutexHolder(renderingMutex) == currTaskHandler);
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Re-entrant / misplaced calls must not freeze the whole system: waiting
  // here while holding the RenderLock (or from the render task itself, or
  // behind another waiter) can never be satisfied, because the render that
  // would notify us needs the lock / this task. Degrade to a plain update
  // request instead of asserting (release builds have no assert) and then
  // blocking forever on portMAX_DELAY.
  if (isRenderTask || holdingRenderLock || alreadyWaiting) {
    LOG_ERR("ACT", "requestUpdateAndWait re-entered (render=%d lock=%d waiting=%d); queueing update only",
            static_cast<int>(isRenderTask), static_cast<int>(holdingRenderLock), static_cast<int>(alreadyWaiting));
    requestUpdate(true);
    return;
  }

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  // Bounded wait: a foreground chapter build may legitimately hold the
  // render task for up to FOREGROUND_BUILD_MAX_MS (120 s in the reader), so
  // the cap sits above that. On timeout, clear our waiter slot -- leaving it
  // set would make every later requestUpdateAndWait() degrade forever and
  // the render task would notify a task that is no longer waiting.
  if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(150000)) == 0) {
    taskENTER_CRITICAL(&activityManagerSpinlock);
    if (waitingTaskHandle == currTaskHandler) waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    LOG_ERR("ACT", "requestUpdateAndWait timed out; continuing without the render");
  }
}

// RenderLock

RenderLock::RenderLock(Mode mode) {
  // Recursive take: nesting RenderLock on the holding task (overlay paint
  // helpers, bookmark flag updates inside a render) must succeed at once,
  // not self-deadlock. Cross-task exclusion is unchanged.
  isLocked =
      xSemaphoreTakeRecursive(activityManager.renderingMutex, mode == Mode::Try ? 0 : portMAX_DELAY) == pdTRUE;
  assert((mode == Mode::Try || isLocked) && "Blocking render lock acquisition failed");
}

RenderLock::RenderLock(Activity&) : RenderLock(Mode::Blocking) {}

RenderLock::~RenderLock() {
  if (isLocked) {
    xSemaphoreGiveRecursive(activityManager.renderingMutex);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    xSemaphoreGiveRecursive(activityManager.renderingMutex);
    isLocked = false;
  }
}

/**
 *
 * Checks if renderingMutex is busy.
 *
 * @return true if renderingMutex is busy, otherwise false.
 *
 */
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingMutex, NULL, 0) != pdTRUE; };
