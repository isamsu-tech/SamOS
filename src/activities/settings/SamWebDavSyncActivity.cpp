#ifdef SAMOS_PRODUCT
#include "SamWebDavSyncActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdio>

#include "MappedInputManager.h"
#include "NetworkStartup.h"
#include "SilentRestart.h"
#include "activities/network/WifiSelectionActivity.h"
#include "components/SubpageLayout.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "sam/SamWebDavStore.h"

namespace {
std::string errorDetail(const sam::progress_sync::Result& result) {
  using sam::progress_sync::Error;
  char buffer[128];
  switch (result.error) {
    case Error::NotConfigured:
      return tr(STR_SAM_WEBDAV_ERR_NOT_SET);
    case Error::Auth:
      snprintf(buffer, sizeof(buffer), tr(STR_SAM_WEBDAV_ERR_AUTH), result.httpCode);
      return buffer;
    case Error::Http:
      snprintf(buffer, sizeof(buffer), tr(STR_SAM_WEBDAV_ERR_HTTP), result.httpCode);
      return buffer;
    case Error::BadData:
      return tr(STR_SAM_WEBDAV_ERR_BAD_DATA);
    case Error::LowMemory:
      return tr(STR_SAM_WEBDAV_ERR_LOW_MEMORY);
    case Error::Network:
    case Error::Ok:
    default:
      return tr(STR_SAM_WEBDAV_ERR_NETWORK);
  }
}
}  // namespace

void SamWebDavSyncActivity::onEnter() {
  Activity::onEnter();
  enterMs_ = millis();
  // Paint the Syncing screen first, before any store/Wi-Fi/sync work:
  // the tap must visibly land on the sync page at once (v3.20).
  state_ = Syncing;
  requestUpdate(true);
  SAM_WEBDAV_STORE.ensureLoaded();
  if (!SAM_WEBDAV_STORE.isConfigured()) {
    state_ = Failed;
    result_.error = sam::progress_sync::Error::NotConfigured;
    detail_ = errorDetail(result_);
    requestUpdate();
    return;
  }
  wifiWasConnected_ = WiFi.status() == WL_CONNECTED;
  LOG_INF("SYNC", "WebDAV sync enter: returnToReader=%d wifiAlreadyConnected=%d", returnToReader_ ? 1 : 0,
          wifiWasConnected_ ? 1 : 0);
  if (wifiWasConnected_) {
    // Already connected: use the live link directly, no reconnect
    // (v3.19 behaviour, device-confirmed -- do not regress). The
    // font-reclaim prepare() runs on the sync worker, not here, so
    // entry never blocks the UI task.
    onWifiReady(true);
    return;
  }
  // Auto-connects to the last saved network; falls back to the picker.
  if (!startActivityForResultWith<WifiSelectionActivity>(
          [this](const ActivityResult& result) { onWifiReady(!result.isCancelled); })) {
    state_ = Failed;
    detail_ = tr(STR_MEMORY_ERROR);
    requestUpdate();
  }
}

void SamWebDavSyncActivity::onWifiReady(const bool success) {
  LOG_INF("SYNC", "Wi-Fi %s after %lu ms (path=%s)", success ? "ready" : "failed",
          static_cast<unsigned long>(millis() - enterMs_), wifiWasConnected_ ? "already-connected" : "wifi-selection");
  if (!success) {
    {
      RenderLock lock(*this);
      state_ = Failed;
      detail_ = tr(STR_WIFI_CONN_FAILED);
    }
    requestUpdate();
    return;
  }
  {
    RenderLock lock(*this);
    state_ = Syncing;
  }
  requestUpdate(true);
  startSync();
}

void SamWebDavSyncActivity::syncWorkerEntry(void* self) {
  auto* activity = static_cast<SamWebDavSyncActivity*>(self);
  activity->performSync();
  activity->syncWorkerRunning_.store(false, std::memory_order_release);
  if (activity->syncWorkerStackPsram_) {
    vTaskDeleteWithCaps(nullptr);
  } else {
    vTaskDelete(nullptr);
  }
}

void SamWebDavSyncActivity::startSync() {
  usedNetwork_ = true;
  if (syncWorkerRunning_.exchange(true, std::memory_order_acq_rel)) return;
  // 16 KB stack, same as the Arduino loop task syncNow() used to run
  // on (CONFIG_ARDUINO_LOOP_STACK_SIZE), in PSRAM first so it does
  // not compete with the TLS heap syncNow checks. Core 0 keeps the
  // UI/render tasks (core 1) responsive; priority above the BT
  // worker (4), below audio playback (10). The activity cannot be
  // finished while Syncing (loop ignores input, auto-sleep is
  // prevented), so the worker never outlives the activity.
  syncWorkerStackPsram_ = true;
  if (xTaskCreatePinnedToCoreWithCaps(syncWorkerEntry, "sam_sync", 16384, this, 5, nullptr, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    syncWorkerStackPsram_ = false;
    if (xTaskCreatePinnedToCore(syncWorkerEntry, "sam_sync", 16384, this, 5, nullptr, 0) != pdPASS) {
      syncWorkerRunning_.store(false, std::memory_order_release);
      LOG_ERR("SYNC", "sync worker create failed; deferring sync to loop after Syncing frame");
      syncDeferredToLoop_ = true;  // loop() runs it once the frame is up
      return;
    }
  }
  LOG_INF("SYNC", "sync worker started (%s stack)", syncWorkerStackPsram_ ? "PSRAM" : "internal");
}

void SamWebDavSyncActivity::performSync() {
  // Background worker: reclaim render/font memory for the TLS heap
  // here (was on the UI task in onEnter when Wi-Fi was already up).
  if (wifiWasConnected_) NetworkStartup::prepare(renderer);
  const uint32_t syncStartMs = millis();
  result_ = sam::progress_sync::syncNow();
  LOG_INF("SYNC", "syncNow took %lu ms, error=%d (total since enter %lu ms)",
          static_cast<unsigned long>(millis() - syncStartMs), static_cast<int>(result_.error),
          static_cast<unsigned long>(millis() - enterMs_));
  char buffer[128];
  {
    RenderLock lock(*this);
    if (result_.error == sam::progress_sync::Error::Ok) {
      state_ = Done;
      snprintf(buffer, sizeof(buffer), tr(STR_SAM_WEBDAV_DONE_DETAIL), result_.uploadedBooks, result_.appliedBooks);
      detail_ = buffer;
    } else {
      state_ = Failed;
      detail_ = errorDetail(result_);
    }
    // 靜讀天下 write-back state on its own line, separate from the
    // upload/local-update counts above: matched .po files, verified
    // writes, or the concrete skip/failure reason. Shown on failure
    // too -- a write-back that did not happen must not be silent.
    if (!result_.moonStatus.empty()) {
      detail_ += "\n";
      detail_ += result_.moonStatus;
    }
  }
  requestUpdate();
}

void SamWebDavSyncActivity::onExit() {
  Activity::onExit();
  // Only tear down a connection this activity brought up; a join the user
  // made in Settings stays up, as everywhere else in SamOS.
  if (usedNetwork_ && returnToReader_) {
    // Reopen the book so a newer synced position applies. The silent
    // reboot captures the live WiFi session and re-joins in the
    // background at boot (v3.19), so the next sync does not reconnect
    // from scratch; no explicit disconnect here.
    silentRestartToReader();
  } else if (usedNetwork_ && !wifiWasConnected_ && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestartToSettings();
  }
}

void SamWebDavSyncActivity::loop() {
  if (syncDeferredToLoop_ && state_ == Syncing) {
    // Worker creation failed: the Syncing frame has had a loop turn
    // to render; run inline as the last resort (v3.19 behaviour).
    syncDeferredToLoop_ = false;
    performSync();
    return;
  }
  if (state_ == Syncing || finishRequested_) return;
  int x = 0;
  int y = 0;
  if (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
      mappedInput.wasPressed(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
    finishRequested_ = true;
    finish();
    return;
  }
  // Success only: return to the previous screen once the result message
  // has been visible for kDoneAutoReturnMs. finish() runs the same
  // onExit() as a manual dismissal -- reader path silent-restarts into
  // the book so a newer synced position applies on reopen, Settings
  // path silent-restarts/pops back to Settings. Failures never
  // auto-return: the reason stays until the user dismisses it.
  if (state_ == Done && doneRendered_.load() && millis() - doneShownAtMs_.load() >= kDoneAutoReturnMs) {
    LOG_INF("SYNC", "Sync done, auto-returning to previous screen (returnToReader=%d)", returnToReader_ ? 1 : 0);
    finishRequested_ = true;
    finish();
  }
}

void SamWebDavSyncActivity::render(RenderLock&&) {
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  GUI.drawHeader(renderer, Rect{safeArea.x, safeArea.y + metrics.topPadding, safeArea.width, metrics.headerHeight},
                 tr(STR_SAM_WEBDAV_SYNC));
  const Rect content = SubpageLayout::contentRect(safeArea, metrics);
  const Rect textBounds = SubpageLayout::insetHorizontal(content, metrics.contentSidePadding);
  const int titleHeight = renderer.getLineHeight(UI_12_FONT_ID);
  const int lineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const int relatedGap = SubpageLayout::relatedGap(metrics);

  const char* title = state_ == Syncing ? tr(STR_SAM_WEBDAV_SYNCING)
                      : state_ == Done  ? tr(STR_SAM_WEBDAV_DONE)
                                        : tr(STR_SAM_WEBDAV_FAILED);
  // Detail is up to two logical lines (counts + 靜讀天下 write-back
  // state), each of which may wrap: reserve five text lines. Draw
  // each logical line separately -- GfxRenderer::wrappedText breaks
  // only on spaces, so one wrapped blob glued the counts line's
  // trailing 本 onto the next line ("本靜讀天下：配對 1 檔，寫回 0 /
  // 本；模型不合未寫 1" on device) instead of honouring the newline.
  const int top = SubpageLayout::centeredTop(content, titleHeight + relatedGap + lineHeight * 5);
  UITheme::drawCenteredText(renderer, textBounds, UI_12_FONT_ID, top, title, true, EpdFontFamily::BOLD);
  if (state_ != Syncing && !detail_.empty()) {
    int y = top + titleHeight + relatedGap;
    int linesLeft = 5;
    size_t begin = 0;
    while (begin <= detail_.size() && linesLeft > 0) {
      const size_t newline = detail_.find('\n', begin);
      const std::string line =
          detail_.substr(begin, newline == std::string::npos ? std::string::npos : newline - begin);
      if (!line.empty()) {
        const int wrapped = static_cast<int>(
            renderer.wrappedText(UI_10_FONT_ID, line.c_str(), textBounds.width, linesLeft, EpdFontFamily::REGULAR)
                .size());
        const int used = wrapped > 0 ? wrapped : 1;
        UITheme::drawCenteredWrappedText(renderer, Rect{textBounds.x, y, textBounds.width, lineHeight * used},
                                         UI_10_FONT_ID, line.c_str(), used, true, EpdFontFamily::REGULAR,
                                         UITheme::TextVerticalAlignment::TOP);
        y += lineHeight * used;
        linesLeft -= used;
      }
      if (newline == std::string::npos) break;
      begin = newline + 1;
    }
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
  // Start the auto-return countdown only once the Done frame is on the
  // panel; later repaints must not restart it.
  if (state_ == Done && !doneRendered_.load()) {
    doneShownAtMs_.store(millis());
    doneRendered_.store(true);
  }
}
#endif  // SAMOS_PRODUCT
