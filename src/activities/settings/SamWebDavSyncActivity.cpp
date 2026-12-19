#ifdef SAMOS_PRODUCT
#include "SamWebDavSyncActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>
#include <Logging.h>
#include <WiFi.h>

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
  SAM_WEBDAV_STORE.ensureLoaded();
  if (!SAM_WEBDAV_STORE.isConfigured()) {
    state_ = Failed;
    result_.error = sam::progress_sync::Error::NotConfigured;
    detail_ = errorDetail(result_);
    requestUpdate();
    return;
  }
  wifiWasConnected_ = WiFi.status() == WL_CONNECTED;
  if (wifiWasConnected_) {
    NetworkStartup::prepare(renderer);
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
  requestUpdate();
  performSync();
}

void SamWebDavSyncActivity::performSync() {
  usedNetwork_ = true;
  result_ = sam::progress_sync::syncNow();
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
  }
  requestUpdate();
}

void SamWebDavSyncActivity::onExit() {
  Activity::onExit();
  // Only tear down a connection this activity brought up; a join the user
  // made in Settings stays up, as everywhere else in SamOS.
  if (usedNetwork_ && !wifiWasConnected_ && WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(false);
    delay(30);
    silentRestartToSettings();
  }
}

void SamWebDavSyncActivity::loop() {
  if (state_ == Syncing) return;
  int x = 0;
  int y = 0;
  if (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
      mappedInput.wasPressed(MappedInputManager::Button::Confirm) || mappedInput.wasScreenTapped(x, y)) {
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
  const int top = SubpageLayout::centeredTop(content, titleHeight + relatedGap + lineHeight * 2);
  UITheme::drawCenteredText(renderer, textBounds, UI_12_FONT_ID, top, title, true, EpdFontFamily::BOLD);
  if (state_ != Syncing && !detail_.empty()) {
    UITheme::drawCenteredWrappedText(
        renderer, Rect{textBounds.x, top + titleHeight + relatedGap, textBounds.width, lineHeight * 2}, UI_10_FONT_ID,
        detail_.c_str(), 2, true, EpdFontFamily::REGULAR, UITheme::TextVerticalAlignment::TOP);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer();
}
#endif  // SAMOS_PRODUCT
