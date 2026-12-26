#include "WifiSelectionActivity.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <I18n.h>
#include <Logging.h>
#include <TrustedTime.h>
#include <Utf8.h>
#include <WiFi.h>
#if CROSSPOINT_EMULATED == 0
#include <esp_mac.h>
#endif

#include <algorithm>
#include <iterator>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "NetworkStartup.h"
#include "WifiCredentialStore.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/PluginEvents.h"

namespace fui = freeink::ui;

namespace {
constexpr fui::ActionId ACTION_ROW = 1;
constexpr fui::ActionId ACTION_SCAN = 2;
constexpr fui::ActionId ACTION_PROMPT = 3;
constexpr fui::ActionId ACTION_CANCEL = 4;
constexpr fui::ActionId ACTION_RETURN = 5;

bool readStationMac(uint8_t (&mac)[6]) {
#if CROSSPOINT_EMULATED
  return WiFi.macAddress(mac);
#else
  return esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK;
#endif
}
}  // namespace

WifiSelectionActivity::WifiSelectionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                             const bool autoConnect)
    : Activity("WifiSelection", renderer, mappedInput), UiAppHost(renderer), allowAutoConnect(autoConnect) {}

void WifiSelectionActivity::onRowEvent(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<WifiSelectionActivity*>(user);
  if (self->state != WifiSelectionState::NETWORK_LIST) return;
  if (event.value < 0 || event.value >= static_cast<int16_t>(self->networks.size())) return;
  self->selectedNetworkIndex = static_cast<size_t>(event.value);
  // Long-press a saved network to forget it (mirrors the Left-button hold in loop()).
  if (event.longPress) {
    if (self->networks[self->selectedNetworkIndex].hasSavedPassword) {
      self->selectedSSID = self->networks[self->selectedNetworkIndex].ssid;
      self->state = WifiSelectionState::FORGET_PROMPT;
      self->forgetPromptSelection = 0;  // Default to "Cancel"
      self->app.clearTapFlash();
      self->requestUpdate();
    }
    return;
  }
  // Selection leaves this screen (password entry / connecting); a lingering
  // flash would gray an unrelated row.
  self->app.clearTapFlash();
  self->selectNetwork(static_cast<int>(self->selectedNetworkIndex));
}

void WifiSelectionActivity::onScanEvent(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<WifiSelectionActivity*>(user);
  if (self->state != WifiSelectionState::NETWORK_LIST && self->state != WifiSelectionState::CONNECTION_FAILED &&
      self->state != WifiSelectionState::NETWORK_ERROR)
    return;
  self->app.clearTapFlash();
  self->closeRouting();
  self->startWifiScan(self->allowAutoConnect);
}

void WifiSelectionActivity::onCancelEvent(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<WifiSelectionActivity*>(user);
  self->closeRouting();
  self->app.clearTapFlash();
  if (self->state == WifiSelectionState::SCANNING) WiFi.scanDelete();
  if (self->state == WifiSelectionState::CONNECTING || self->state == WifiSelectionState::AUTO_CONNECTING) {
    WiFi.disconnect();
  }
  self->onComplete(false);
}

void WifiSelectionActivity::returnFromFailure() {
  closeRouting();
  app.clearTapFlash();
  if (autoConnecting || usedSavedPassword) {
    autoConnecting = false;
    state = WifiSelectionState::FORGET_PROMPT;
    forgetPromptSelection = 0;
  } else {
    state = WifiSelectionState::NETWORK_LIST;
  }
  requestUpdate();
}

void WifiSelectionActivity::onReturnEvent(const fui::ActionEvent&, void* user) {
  auto* self = static_cast<WifiSelectionActivity*>(user);
  self->closeRouting();
  self->app.clearTapFlash();
  switch (self->state) {
    case WifiSelectionState::SCANNING:
      self->autoConnecting = false;
      self->manualNetworkListRequested = true;
      self->requestUpdate();
      break;
    case WifiSelectionState::AUTO_CONNECTING:
      self->showNetworkListFromAutoConnect();
      break;
    case WifiSelectionState::CONNECTION_FAILED:
      self->returnFromFailure();
      break;
    default:
      break;
  }
}

void WifiSelectionActivity::onPromptEvent(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<WifiSelectionActivity*>(user);
  if (self->state == WifiSelectionState::SAVE_PROMPT) {
    self->savePromptSelection = event.value;
    self->app.clearTapFlash();  // the action leaves this screen
    if (self->savePromptSelection == 0) {
      RenderLock lock(*self);
      WIFI_STORE.addCredential(self->selectedSSID, self->enteredPassword);
    }
    self->onComplete(true);
    return;
  }
  if (self->state == WifiSelectionState::FORGET_PROMPT) {
    self->forgetPromptSelection = event.value;
    self->app.clearTapFlash();  // the action leaves this screen
    if (self->forgetPromptSelection == 1) {
      RenderLock lock(*self);
      WIFI_STORE.removeCredential(self->selectedSSID);
      const auto network = find_if(self->networks.begin(), self->networks.end(),
                                   [self](const WifiNetworkInfo& net) { return net.ssid == self->selectedSSID; });
      if (network != self->networks.end()) {
        network->hasSavedPassword = false;
      }
    }
    self->startWifiScan();
  }
}

void WifiSelectionActivity::onEnter() {
  Activity::onEnter();
  enterTime = millis();
  NetworkStartup::logMemory("WifiSelectionActivity enter");
  NetworkStartup::prepare(renderer);

  // Saved WiFi credentials: boot already loaded wifi.json and every mutation
  // (picker, web server) goes through the store's in-memory copy, so this is
  // a no-op after the first load instead of an SD read + JSON parse on every
  // entry (SamOS v3.6: sync auto-connect felt slow). SD operations need the
  // lock as we use SPI for both.
  {
    RenderLock lock(*this);
    WIFI_STORE.ensureLoaded();
  }

  // Reset state
  selectedNetworkIndex = 0;
  networks.clear();
  networkStatuses.clear();
  networkRowItems.clear();
  realNetworkCount = 0;
  state = WifiSelectionState::SCANNING;
  selectedSSID.clear();
  selectedBssid = {};
  selectedChannel = 0;
  directApAttempt = false;
  connectedIP.clear();
  connectionError.clear();
  enteredPassword.clear();
  usedSavedPassword = false;
  savePromptSelection = 0;
  forgetPromptSelection = 0;
  autoConnecting = false;
  manualNetworkListRequested = false;
  autoAttemptedSsids.clear();

#ifdef SAMOS_PRODUCT
  // v3.9: an auto-connect entry (Home/panel Wi-Fi tile, Settings, sync,
  // ...) that finds the station already joined completes immediately
  // instead of disconnecting to re-join the last network or parking on
  // the scan list until the user backs out by hand. A manual entry
  // (allowAutoConnect=false, e.g. picking/forgetting a network on
  // purpose) still shows the list. Joining from this page already
  // completed on its own (checkConnectionStatus -> onComplete), so with
  // this the page never needs a manual exit once connected.
  if (allowAutoConnect && WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) {
    selectedSSID = WiFi.SSID().c_str();
    const IPAddress ip = WiFi.localIP();
    char ipStr[16];
    snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
    connectedIP = ipStr;
    LOG_INF("WIFI", "Already connected to %s, returning immediately", selectedSSID.c_str());
    onComplete(true);
    return;
  }
#endif

  const size_t savedCredentialCount = WIFI_STORE.getCredentialCount();
  autoAttemptedSsids.reserve(savedCredentialCount);

  // Read the hardware-derived station MAC directly. WiFi.macAddress() depends
  // on the STA netif already existing, but this screen is entered while WiFi
  // is often still off (notably after an X4 Pro WiFi session).
  uint8_t mac[6] = {};
  char macStr[64];
  if (readStationMac(mac)) {
    snprintf(macStr, sizeof(macStr), "%s %02x-%02x-%02x-%02x-%02x-%02x", tr(STR_MAC_ADDRESS), mac[0], mac[1], mac[2],
             mac[3], mac[4], mac[5]);
  } else {
    LOG_ERR("WIFI", "Failed to read station MAC");
    snprintf(macStr, sizeof(macStr), "%s --", tr(STR_MAC_ADDRESS));
  }
  cachedMacAddress = std::string(macStr);

  listNav.reset();
  resetUi();
  app.on(ACTION_ROW, &WifiSelectionActivity::onRowEvent, this);
  app.on(ACTION_SCAN, &WifiSelectionActivity::onScanEvent, this);
  app.on(ACTION_PROMPT, &WifiSelectionActivity::onPromptEvent, this);
  app.on(ACTION_CANCEL, &WifiSelectionActivity::onCancelEvent, this);
  app.on(ACTION_RETURN, &WifiSelectionActivity::onReturnEvent, this);
  app.setScreen(&WifiSelectionActivity::listScreen, this);

  // Trigger first update to show scanning message
  requestUpdate();

  // Attempt to auto-connect to known networks. Try the last successful
  // network first for speed, then scan and try any visible saved networks by
  // signal strength. The user can interrupt this and show the scan result.
  if (allowAutoConnect && savedCredentialCount != 0) {
    const std::string lastSsid = WIFI_STORE.getLastConnectedSsid();
    if (!lastSsid.empty()) {
      const auto cred = WIFI_STORE.findCredential(lastSsid);
      if (cred && tryAutoConnectCredential(*cred)) {
        return;
      }
    }

    startWifiScan(true);
    return;
  }

  // Fallback to scanning
  startWifiScan();
}

void WifiSelectionActivity::onExit() {
  Activity::onExit();
  NetworkStartup::logMemory("WifiSelectionActivity exit begin");

  LOG_DBG("WIFI", "Free heap at onExit start: %d bytes", ESP.getFreeHeap());

  // Stop any ongoing WiFi scan
  LOG_DBG("WIFI", "Deleting WiFi scan...");
  WiFi.scanDelete();
  LOG_DBG("WIFI", "Free heap after scanDelete: %d bytes", ESP.getFreeHeap());

  // Note: We do NOT disconnect WiFi here - the parent activity
  // (CrossPointWebServerActivity) manages WiFi connection state. We just clean
  // up the scan and task.

  NetworkStartup::logMemory("WiFi selection exit end");
  LOG_DBG("WIFI", "Free heap at onExit end: %d bytes", ESP.getFreeHeap());
}

void WifiSelectionActivity::showNetworkError() {
  closeRouting();
  app.clearTapFlash();
  autoConnecting = false;
  realNetworkCount = 0;
  state = WifiSelectionState::NETWORK_ERROR;
  requestUpdate();
}

void WifiSelectionActivity::startWifiScan(const bool autoScan) {
  closeRouting();
  app.clearTapFlash();
  autoConnecting = autoScan;
  manualNetworkListRequested = false;
  listNav.reset();
  state = WifiSelectionState::SCANNING;
  networks.clear();
  // The cached rows point into the cleared networks' strings; drop them too.
  networkStatuses.clear();
  networkRowItems.clear();
  requestUpdate();

  // Set WiFi mode to station
  if (!NetworkStartup::setMode(renderer, WIFI_STA)) {
    LOG_ERR("WIFI", "Station initialization failed");
    showNetworkError();
    return;
  }
  WiFi.disconnect();
  // No settle delay: disconnect() with the radio left on is synchronous
  // (esp_wifi_disconnect), and the old delay(100) here plus the one in
  // attemptConnection() added a fixed 100-200 ms to every join/scan.

  // Start async scan. The Arduino default dwells up to 300 ms per
  // channel; an auto scan only needs to find a saved network, and an
  // active probe is answered well inside 150 ms, so cap the dwell
  // there (roughly halving the worst-case all-channel scan). A manual
  // scan keeps the full dwell so weak networks still list reliably.
  scanStartTime = millis();
  const uint32_t maxMsPerChannel = autoScan ? 150 : 300;
  LOG_INF("WIFI", "Scan start (auto=%d, max %lu ms/channel, %lu ms since enter)", autoScan ? 1 : 0,
          static_cast<unsigned long>(maxMsPerChannel), static_cast<unsigned long>(scanStartTime - enterTime));
  if (WiFi.scanNetworks(true, false, false, maxMsPerChannel) == WIFI_SCAN_FAILED) {
    LOG_ERR("WIFI", "Could not start scan");
    showNetworkError();
  }
}

void WifiSelectionActivity::processWifiScanResults() {
  const int16_t scanResult = WiFi.scanComplete();

  if (scanResult == WIFI_SCAN_RUNNING) {
    // Scan still in progress
    return;
  }

  if (scanResult == WIFI_SCAN_FAILED) {
    LOG_ERR("WIFI", "Scan failed");
    WiFi.scanDelete();
    showNetworkError();
    return;
  }

  // Scan complete, process results — deduplicate in-place, keeping strongest signal
  networks.clear();
  networks.reserve(scanResult);

  for (int i = 0; i < scanResult; i++) {
    char ssid[33];
    strlcpy(ssid, WiFi.SSID(i).c_str(), sizeof(ssid));
    const int32_t rssi = WiFi.RSSI(i);

    // Skip hidden networks (empty SSID)
    if (ssid[0] == '\0') {
      continue;
    }

    auto it =
        std::find_if(networks.begin(), networks.end(), [&ssid](const WifiNetworkInfo& n) { return n.ssid == ssid; });
    if (it == networks.end()) {
      WifiNetworkInfo network;
      network.ssid = ssid;
      network.rssi = rssi;
      network.isEncrypted = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
      network.hasSavedPassword = WIFI_STORE.hasSavedCredential(network.ssid);
      WiFi.BSSID(i, network.bssid.data());
      network.channel = WiFi.channel(i);
      networks.push_back(std::move(network));
    } else if (rssi > it->rssi) {
      it->rssi = rssi;
      it->isEncrypted = (WiFi.encryptionType(i) != WIFI_AUTH_OPEN);
      WiFi.BSSID(i, it->bssid.data());
      it->channel = WiFi.channel(i);
    }
  }

  // Sort: saved-password networks first, then by signal strength (strongest first)
  std::sort(networks.begin(), networks.end(), [](const WifiNetworkInfo& a, const WifiNetworkInfo& b) {
    if (a.hasSavedPassword != b.hasSavedPassword) {
      return a.hasSavedPassword;
    }
    return a.rssi > b.rssi;
  });

  realNetworkCount = networks.size();
  LOG_INF("WIFI", "Scan done in %lu ms: %d APs, %zu SSIDs (auto=%d)",
          static_cast<unsigned long>(millis() - scanStartTime), scanResult, realNetworkCount,
          autoConnecting ? 1 : 0);
  appendHiddenNetworkEntry();
  rebuildNetworkRowItems();

  WiFi.scanDelete();

  if (autoConnecting && !manualNetworkListRequested && tryNextSavedNetworkFromScan()) {
    return;
  }

  autoConnecting = false;
  state = WifiSelectionState::NETWORK_LIST;
  selectedNetworkIndex = 0;
  requestUpdate();
}

void WifiSelectionActivity::appendHiddenNetworkEntry() {
  // Synthetic list entry that lets the user type an SSID that is not broadcast.
  // ESP32 can join hidden APs as long as the SSID is supplied to WiFi.begin().
  WifiNetworkInfo placeholder;
  placeholder.rssi = 0;
  placeholder.isEncrypted = true;  // Treated as encrypted; an empty password still connects open APs
  placeholder.hasSavedPassword = false;
  placeholder.isHiddenPlaceholder = true;
  networks.push_back(std::move(placeholder));
}

// Derives networkStatuses/networkRowItems from `networks`. Called whenever
// `networks` changes (both branches of processWifiScanResults()) so
// buildListScreen() reuses the cached rows on every repaint instead of
// re-deriving a "+ * ||||" status string per network each time.
void WifiSelectionActivity::rebuildNetworkRowItems() {
  networkStatuses.assign(networks.size(), std::string());
  networkRowItems.clear();
  networkRowItems.reserve(networks.size());
  for (size_t i = 0; i < networks.size(); i++) {
    const auto& network = networks[i];
    if (!network.isHiddenPlaceholder) {
      networkStatuses[i] = std::string(network.hasSavedPassword ? "+ " : "") + (network.isEncrypted ? "* " : "") +
                           getSignalStrengthIndicator(network.rssi);
    }
    fui::ListItem item;
    item.label = network.isHiddenPlaceholder ? tr(STR_ADD_HIDDEN_NETWORK) : network.ssid.c_str();
    if (!networkStatuses[i].empty()) item.value = networkStatuses[i].c_str();
    item.actionValue = static_cast<int16_t>(i);
    networkRowItems.push_back(item);
  }
}

void WifiSelectionActivity::selectNetwork(const int index) {
  if (index < 0 || index >= static_cast<int>(networks.size())) {
    return;
  }

  const auto& network = networks[index];

  // Synthetic "Add hidden network..." entry: prompt the user to type the SSID first
  if (network.isHiddenPlaceholder) {
    promptHiddenSsid();
    return;
  }

  selectedSSID = network.ssid;
  selectedRequiresPassword = network.isEncrypted;
  // The scan already found the strongest AP for this SSID; associate
  // with it directly instead of scanning channels again in begin().
  selectedBssid = network.bssid;
  selectedChannel = network.channel;
  usedSavedPassword = false;
  enteredPassword.clear();
  autoConnecting = false;

  // Check if we have saved credentials for this network
  const auto savedCred = WIFI_STORE.findCredential(selectedSSID);
  if (savedCred && !savedCred->password.empty()) {
    // Use saved password - connect directly
    enteredPassword = savedCred->password;
    usedSavedPassword = true;
    LOG_DBG("WiFi", "Using saved password for %s, length: %zu", selectedSSID.c_str(), enteredPassword.size());
    attemptConnection();
    return;
  }

  if (selectedRequiresPassword) {
    promptPasswordEntry();
  } else {
    // Connect directly for open networks
    attemptConnection();
  }
}

void WifiSelectionActivity::promptPasswordEntry() {
  // Show password entry
  state = WifiSelectionState::PASSWORD_ENTRY;
  // Don't allow screen updates while changing activity
  startActivityForResultWith<KeyboardEntryActivity>(
      [this](const ActivityResult& result) {
        if (result.isCancelled) {
          state = WifiSelectionState::NETWORK_LIST;
        } else {
          enteredPassword = std::get<KeyboardResult>(result.data).text;
          // state will be updated in next loop iteration
        }
      },
      tr(STR_ENTER_WIFI_PASSWORD), "", 64, InputType::Text);
}

void WifiSelectionActivity::promptHiddenSsid() {
  selectedSSID.clear();
  selectedBssid = {};
  selectedChannel = 0;
  selectedRequiresPassword = true;  // Hidden networks are usually encrypted; empty password still joins open APs
  usedSavedPassword = false;
  enteredPassword.clear();
  autoConnecting = false;

  // Suppress rendering during the activity transition (see render()).
  state = WifiSelectionState::HIDDEN_SSID_ENTRY;
  startActivityForResultWith<KeyboardEntryActivity>(
      [this](const ActivityResult& result) {
        if (result.isCancelled) {
          state = WifiSelectionState::NETWORK_LIST;
          return;
        }
        selectedSSID = std::get<KeyboardResult>(result.data).text;
        if (selectedSSID.empty()) {
          state = WifiSelectionState::NETWORK_LIST;
        }
        // Otherwise stay in HIDDEN_SSID_ENTRY; loop() continues the flow.
      },
      tr(STR_ENTER_WIFI_SSID), "", 32, InputType::Text);
}

bool WifiSelectionActivity::hasAttemptedAutoSsid(const std::string& ssid) const {
  return std::find(autoAttemptedSsids.begin(), autoAttemptedSsids.end(), ssid) != autoAttemptedSsids.end();
}

bool WifiSelectionActivity::tryAutoConnectCredential(const WifiCredential& cred,
                                                      const std::array<uint8_t, 6>* apBssid, const int32_t apChannel) {
  if (hasAttemptedAutoSsid(cred.ssid)) {
    return false;
  }

  autoAttemptedSsids.push_back(cred.ssid);
  selectedSSID = cred.ssid;
  enteredPassword = cred.password;
  selectedRequiresPassword = !cred.password.empty();
  // Fresh scan AP info wins over the stored hint; with neither, the
  // join scans for the SSID (fast scan) and records the AP it lands on.
  if (apBssid && apChannel > 0) {
    selectedBssid = *apBssid;
    selectedChannel = apChannel;
  } else if (cred.hasApInfo()) {
    selectedBssid = cred.bssid;
    selectedChannel = cred.channel;
  } else {
    selectedBssid = {};
    selectedChannel = 0;
  }
  LOG_INF("WIFI", "Attempting saved network: %s (path=%s, channel=%ld, %lu ms since enter)", cred.ssid.c_str(),
          selectedChannel > 0 ? "direct-bssid" : "ssid-fast-scan", static_cast<long>(selectedChannel),
          static_cast<unsigned long>(millis() - enterTime));
  usedSavedPassword = true;
  autoConnecting = true;
  manualNetworkListRequested = false;
  attemptConnection();
  requestUpdate();
  return true;
}

bool WifiSelectionActivity::tryNextSavedNetworkFromScan() {
  for (const auto& network : networks) {
    if (!network.hasSavedPassword || hasAttemptedAutoSsid(network.ssid)) {
      continue;
    }

    const auto cred = WIFI_STORE.findCredential(network.ssid);
    if (cred && tryAutoConnectCredential(*cred, &network.bssid, network.channel)) {
      return true;
    }
  }
  return false;
}

void WifiSelectionActivity::handleAutoConnectFailure(const bool staleApRetryable) {
  LOG_INF("WIFI", "Saved network failed: %s (directAp=%d, staleRetryable=%d, %lu ms since enter)",
          selectedSSID.c_str(), directApAttempt ? 1 : 0, staleApRetryable ? 1 : 0,
          static_cast<unsigned long>(millis() - enterTime));
  WiFi.disconnect();

  // The stored/scanned BSSID+channel may be stale (AP moved channel,
  // mesh node replaced): retry the same network once by SSID fast scan
  // before paying for a full scan / showing the list. The SSID stays in
  // autoAttemptedSsids, so this cannot loop; a second failure falls
  // through to the scan/list path below.
  if (directApAttempt && staleApRetryable) {
    selectedBssid = {};
    selectedChannel = 0;
    directApAttempt = false;
    LOG_INF("WIFI", "Retrying %s by SSID fast scan (stale AP info?)", selectedSSID.c_str());
    attemptConnection();
    requestUpdate();
    return;
  }
  directApAttempt = false;

  if (!networks.empty()) {
    if (tryNextSavedNetworkFromScan()) {
      return;
    }
    autoConnecting = false;
    state = WifiSelectionState::NETWORK_LIST;
    selectedNetworkIndex = 0;
    requestUpdate();
    return;
  }

  startWifiScan(true);
}

void WifiSelectionActivity::showNetworkListFromAutoConnect() {
  LOG_DBG("WIFI", "User requested manual network list");
  WiFi.disconnect();
  autoConnecting = false;
  manualNetworkListRequested = true;

  if (networks.empty()) {
    startWifiScan(false);
    manualNetworkListRequested = true;
    return;
  }

  state = WifiSelectionState::NETWORK_LIST;
  selectedNetworkIndex = 0;
  requestUpdate();
}

void WifiSelectionActivity::attemptConnection() {
  state = autoConnecting ? WifiSelectionState::AUTO_CONNECTING : WifiSelectionState::CONNECTING;
  connectionStartTime = millis();
  connectedIP.clear();
  connectionError.clear();
  requestUpdate();

  WiFi.persistent(false);  // Credentials are managed by WifiCredentialStore; suppress SDK NVS auto-connect
  if (!NetworkStartup::setMode(renderer, WIFI_STA)) {
    LOG_ERR("WIFI", "Station initialization failed");
    showNetworkError();
    return;
  }
  // Abort any in-progress join / auto-reconnect to a previous network
  // and clear its config, but keep the radio on. The old
  // disconnect(true, true) + delay(100) stopped the STA interface
  // (STA.end()) right after setMode() had started it, then begin()
  // started it again -- a fixed 100 ms delay plus a full radio
  // stop/start cycle on every attempt, including the sync-triggered
  // auto-connect. disconnect(false, true) is esp_wifi_disconnect() +
  // clear config with the interface left up; begin() below overwrites
  // the config with the target network either way. Auto-reconnect is
  // held off across the switch so a disconnect event for the old
  // network cannot race a reconnect to it, then restored (NetworkStartup
  // and the Arduino default both keep it on).
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, true);

  // Auto-connect joins a known saved network (e.g. tapping WebDAV sync with
  // Wi-Fi off): fast-scan stops at the first matching AP, so association
  // starts as soon as the AP's channel is reached. The all-channel scan
  // visits every channel before associating, which added seconds to every
  // sync-triggered join (SamOS v3.6 report). A manual pick keeps the
  // all-channel scan so multi-AP networks use the strongest matching BSSID
  // instead of the first match. Set explicitly every attempt: the scan
  // method is sticky STA config, not per-begin.
  WiFi.setScanMethod(autoConnecting ? WIFI_FAST_SCAN : WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);

  // Set hostname so routers show "CrossPoint-Reader-AABBCCDDEEFF" instead of "esp32-XXXXXXXXXXXX"
  uint8_t mac[6] = {};
  if (readStationMac(mac)) {
    char hostname[sizeof("CrossPoint-Reader-") + 12];
    snprintf(hostname, sizeof(hostname), "CrossPoint-Reader-%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3],
             mac[4], mac[5]);
    WiFi.setHostname(hostname);
  } else {
    LOG_ERR("WIFI", "Failed to read station MAC for hostname");
  }

  const char* passphrase = (selectedRequiresPassword && !enteredPassword.empty()) ? enteredPassword.c_str() : nullptr;
  directApAttempt = selectedChannel > 0 && selectedBssid != std::array<uint8_t, 6>{};
  if (directApAttempt) {
    // Known AP: channel + BSSID go into the STA config, so
    // esp_wifi_connect() associates directly without first scanning
    // channels for the SSID (the slow part of a sync-triggered join
    // when the AP sits on a late channel). If the hint is stale, the
    // failure path retries once by SSID (handleAutoConnectFailure).
    WiFi.begin(selectedSSID.c_str(), passphrase, selectedChannel, selectedBssid.data());
  } else if (passphrase) {
    WiFi.begin(selectedSSID.c_str(), passphrase);
  } else {
    WiFi.begin(selectedSSID.c_str());
  }
  WiFi.setAutoReconnect(true);
  LOG_INF("WIFI", "Join started: %s path=%s channel=%ld setup=%lu ms (auto=%d)", selectedSSID.c_str(),
          directApAttempt ? "direct-bssid" : (autoConnecting ? "ssid-fast-scan" : "ssid-all-channel"),
          static_cast<long>(selectedChannel), static_cast<unsigned long>(millis() - connectionStartTime),
          autoConnecting ? 1 : 0);
}

void WifiSelectionActivity::checkConnectionStatus() {
  if (state != WifiSelectionState::CONNECTING && state != WifiSelectionState::AUTO_CONNECTING) {
    return;
  }

  const wl_status_t status = WiFi.status();

  if (status == WL_CONNECTED) {
    // Successfully connected
    IPAddress ip = WiFi.localIP();
    char ipStr[16];
    snprintf(ipStr, sizeof(ipStr), "%d.%d.%d.%d", ip[0], ip[1], ip[2], ip[3]);
    connectedIP = ipStr;
    LOG_INF("WIFI", "Connected to %s in %lu ms attempt / %lu ms since enter (%s, path=%s)", selectedSSID.c_str(),
            millis() - connectionStartTime, millis() - enterTime, autoConnecting ? "auto" : "manual",
            directApAttempt ? "direct-bssid" : "ssid-scan");
    autoConnecting = false;
    directApAttempt = false;

#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
    uint8_t connectedBssid[6] = {};
    WiFi.BSSID(connectedBssid);
    LOG_DBG("WIFI", "Connected BSSID: %02x:%02x:%02x:%02x:%02x:%02x, channel: %d, RSSI: %d dBm",
            static_cast<unsigned>(connectedBssid[0]), static_cast<unsigned>(connectedBssid[1]),
            static_cast<unsigned>(connectedBssid[2]), static_cast<unsigned>(connectedBssid[3]),
            static_cast<unsigned>(connectedBssid[4]), static_cast<unsigned>(connectedBssid[5]), WiFi.channel(),
            WiFi.RSSI());
#endif

    // Sync RTC from NTP on the first successful WiFi connection only. The DS3231
    // drifts ~2 ppm so one sync is enough; users can force a re-sync from
    // Settings > System > Clock > Sync clock now. Only block on it when the
    // clock is not yet trustworthy (TLS in the caller needs a sane time);
    // with a valid RTC time the main loop's halClock.update() auto-sync
    // refines it in the background, and waiting here (syncNow blocks up to
    // 10 s) just delayed whatever the join was for, e.g. WebDAV sync.
    if (halClock.isAvailable() && !SETTINGS.clockHasBeenSynced && !halClock.hasValidTime()) {
      if (halClock.syncFromNTP()) {
        SETTINGS.clockHasBeenSynced = 1;
        SETTINGS.saveToFile();
      }
    }

    // Every station join is a chance to snap the loan-clock floor to real
    // time (non-blocking; see TrustedTime).
    trustedtime::startSync();

    // Save this as the last connected network - SD card operations need lock as
    // we use SPI for both
#ifdef SAMOS_PRODUCT
    {
      // SamOS: a verified join is saved immediately (credential +
      // lastConnectedSsid + AP BSSID/channel in one write), before any
      // prompt, disconnect, or the settings flow's silent restart can
      // intervene. Previously only lastConnectedSsid was written here
      // and the password waited for the SAVE_PROMPT, so wifi.json could
      // name a network with no credential and Home then reported "no
      // saved Wi-Fi network" (report #8). The recorded BSSID/channel is
      // what lets the next join associate directly. When the record is
      // already current (re-joining the same AP, the usual sync case)
      // skip both the SD rewrite and waiting on the render lock for it.
      uint8_t connectedBssid[6] = {};
      WiFi.BSSID(connectedBssid);
      std::array<uint8_t, 6> apBssid{};
      std::copy(std::begin(connectedBssid), std::end(connectedBssid), apBssid.begin());
      const int32_t apChannel = WiFi.channel();
      const uint8_t channel = (apChannel >= 1 && apChannel <= 14) ? static_cast<uint8_t>(apChannel) : 0;
      if (!WIFI_STORE.isRecordCurrent(selectedSSID, enteredPassword, apBssid, channel)) {
        RenderLock lock(*this);
        WIFI_STORE.recordConnected(selectedSSID, enteredPassword, apBssid, channel);
      }
    }
#else
    {
      RenderLock lock(*this);
      WIFI_STORE.setLastConnectedSsid(selectedSSID);
    }
#endif

    // Every station join is a window where plugin senders are deliverable, so
    // drain the plugin outboxes here (web server up and sleep entry are the
    // other such moments). Cheap no-op when nothing is queued.
    pluginevents::drain(&renderer);

    // If we entered a new password, ask if user wants to save it
    // Otherwise, immediately complete so parent can start web server.
    // SamOS already saved on connect above, so no prompt (also covers open
    // networks, which previously were never saved at all).
#ifndef SAMOS_PRODUCT
    if (!usedSavedPassword && !enteredPassword.empty()) {
      state = WifiSelectionState::SAVE_PROMPT;
      savePromptSelection = 0;  // Default to "Yes"
      requestUpdate();
    } else {
      // Using saved password or open network - complete immediately
      LOG_DBG("WIFI",
              "Connected with saved/open credentials, "
              "completing immediately");
      onComplete(true);
    }
#else
    onComplete(true);
#endif
    return;
  }

  if (status == WL_CONNECT_FAILED || status == WL_NO_SSID_AVAIL) {
    connectionError = tr(STR_ERROR_GENERAL_FAILURE);
    if (status == WL_NO_SSID_AVAIL) {
      connectionError = tr(STR_ERROR_NETWORK_NOT_FOUND);
    }
    LOG_INF("WIFI", "Join failed: %s status=%d after %lu ms (directAp=%d, auto=%d)", selectedSSID.c_str(),
            static_cast<int>(status), millis() - connectionStartTime, directApAttempt ? 1 : 0,
            autoConnecting ? 1 : 0);
    if (autoConnecting) {
      // NO_SSID_AVAIL can mean stale BSSID/channel; CONNECT_FAILED is
      // an auth failure, which an SSID retry with the same password
      // would only repeat.
      handleAutoConnectFailure(status == WL_NO_SSID_AVAIL);
      return;
    }
    directApAttempt = false;
    state = WifiSelectionState::CONNECTION_FAILED;
    requestUpdate();
    return;
  }

  // Check for timeout. A direct BSSID/channel attempt gets the short
  // budget so stale AP info falls back to the SSID retry quickly --
  // unless the station already associated and only DHCP is still
  // pending (WiFi.SSID() reads the associated AP), in which case it
  // keeps the full budget: killing a slow-DHCP join mid-flight and
  // rescanning was the v3.6 regression the 10 s auto budget fixed.
  const unsigned long fullTimeoutMs = autoConnecting ? AUTO_CONNECTION_TIMEOUT_MS : CONNECTION_TIMEOUT_MS;
  const unsigned long elapsedMs = millis() - connectionStartTime;
  if (elapsedMs > fullTimeoutMs ||
      (directApAttempt && elapsedMs > DIRECT_CONNECTION_TIMEOUT_MS && WiFi.SSID().length() == 0)) {
    LOG_INF("WIFI", "Join timed out: %s after %lu ms (directAp=%d, auto=%d, status=%d)", selectedSSID.c_str(),
            elapsedMs, directApAttempt ? 1 : 0, autoConnecting ? 1 : 0, static_cast<int>(status));
    WiFi.disconnect();
    connectionError = tr(STR_ERROR_CONNECTION_TIMEOUT);
    if (autoConnecting) {
      handleAutoConnectFailure(true);
      return;
    }
    directApAttempt = false;
    state = WifiSelectionState::CONNECTION_FAILED;
    requestUpdate();
    return;
  }
}

void WifiSelectionActivity::loop() {
  switch (state) {
    case WifiSelectionState::NETWORK_ERROR:
    case WifiSelectionState::SCANNING:
    case WifiSelectionState::AUTO_CONNECTING:
    case WifiSelectionState::CONNECTING:
    case WifiSelectionState::CONNECTION_FAILED: {
      const auto touch = routeTouch(mappedInput);
      if (touch.routed && app.invalidated()) requestUpdate();
      if (touch) return;
      break;
    }
    default:
      break;
  }
  if (state == WifiSelectionState::NETWORK_ERROR) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      closeRouting();
      onComplete(false);
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      startWifiScan(allowAutoConnect);
    }
    return;
  }

  // Check scan progress
  if (state == WifiSelectionState::SCANNING) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      WiFi.scanDelete();
      onComplete(false);
      return;
    }
    if (autoConnecting && mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      autoConnecting = false;
      manualNetworkListRequested = true;
      requestUpdate();
    }
    processWifiScanResults();
    return;
  }

  // Check connection progress
  if (state == WifiSelectionState::CONNECTING || state == WifiSelectionState::AUTO_CONNECTING) {
    if (state == WifiSelectionState::AUTO_CONNECTING) {
      if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
        WiFi.disconnect();
        onComplete(false);
        return;
      }
      if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
        showNetworkListFromAutoConnect();
        return;
      }
    }
    checkConnectionStatus();
    return;
  }

  // Reached once the hidden-network SSID has been entered (and was non-empty).
  if (state == WifiSelectionState::HIDDEN_SSID_ENTRY) {
    const auto savedCred = WIFI_STORE.findCredential(selectedSSID);
    if (savedCred && !savedCred->password.empty()) {
      // We already know this hidden network - connect with the saved password
      enteredPassword = savedCred->password;
      usedSavedPassword = true;
      LOG_DBG("WiFi", "Using saved password for hidden network %s", selectedSSID.c_str());
      attemptConnection();
    } else {
      // Prompt for the password (empty password connects to open hidden APs)
      promptPasswordEntry();
    }
    return;
  }

  if (state == WifiSelectionState::PASSWORD_ENTRY) {
    // Reach here once password entry finished in subactivity
    attemptConnection();
    return;
  }

  // Handle save prompt state
  if (state == WifiSelectionState::SAVE_PROMPT) {
    // Touch goes through the FreeInkApp: render() registered the dialog
    // button hit rects; route the snapshot and let onPromptEvent dispatch.
    const auto route = routeTouch(mappedInput);
    if (route.routed && app.invalidated()) requestUpdate();
    if (route) return;  // dispatched to onPromptEvent

    if (mappedInput.wasPressed(MappedInputManager::Button::Up) ||
        mappedInput.wasPressed(MappedInputManager::Button::Left)) {
      if (savePromptSelection > 0) {
        savePromptSelection--;
        requestUpdate();
      }
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Down) ||
               mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      if (savePromptSelection < 1) {
        savePromptSelection++;
        requestUpdate();
      }
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      if (savePromptSelection == 0) {
        // User chose "Yes" - save the password
        RenderLock lock(*this);
        WIFI_STORE.addCredential(selectedSSID, enteredPassword);
      }
      // Complete - parent will start web server
      onComplete(true);
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      // Skip saving, complete anyway
      onComplete(true);
    }
    return;
  }

  // Handle forget prompt state (connection failed with saved credentials)
  if (state == WifiSelectionState::FORGET_PROMPT) {
    // Touch goes through the FreeInkApp: render() registered the dialog
    // button hit rects; route the snapshot and let onPromptEvent dispatch.
    const auto route = routeTouch(mappedInput);
    if (route.routed && app.invalidated()) requestUpdate();
    if (route) return;  // dispatched to onPromptEvent

    if (mappedInput.wasPressed(MappedInputManager::Button::Up) ||
        mappedInput.wasPressed(MappedInputManager::Button::Left)) {
      if (forgetPromptSelection > 0) {
        forgetPromptSelection--;
        requestUpdate();
      }
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Down) ||
               mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      if (forgetPromptSelection < 1) {
        forgetPromptSelection++;
        requestUpdate();
      }
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      if (forgetPromptSelection == 1) {
        RenderLock lock(*this);
        // User chose "Forget network" - forget the network
        WIFI_STORE.removeCredential(selectedSSID);
        // Update the network list to reflect the change
        const auto network = find_if(networks.begin(), networks.end(),
                                     [this](const WifiNetworkInfo& net) { return net.ssid == selectedSSID; });
        if (network != networks.end()) {
          network->hasSavedPassword = false;
        }
      }
      // Go back to network list (whether Cancel or Forget network was selected)
      startWifiScan();
    } else if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      // Skip forgetting, go back to network list
      startWifiScan();
    }
    return;
  }

  // Handle connected state (should not normally be reached - connection
  // completes immediately)
  if (state == WifiSelectionState::CONNECTED) {
    // Safety fallback - immediately complete
    onComplete(true);
    return;
  }

  // Handle connection failed state
  if (state == WifiSelectionState::CONNECTION_FAILED) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
        mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      returnFromFailure();
      return;
    }
  }

  // Handle network list state
  if (state == WifiSelectionState::NETWORK_LIST) {
    if (manualNetworkListRequested) {
      if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
        manualNetworkListRequested = false;
      }
      return;
    }

    // Check for Back button to exit (cancel)
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      onComplete(false);
      return;
    }

    // Check for Confirm button to select network or rescan
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      if (!networks.empty()) {
        selectNetwork(selectedNetworkIndex);
      } else {
        startWifiScan(allowAutoConnect);
      }
      return;
    }

    if (mappedInput.wasPressed(MappedInputManager::Button::Right)) {
      startWifiScan(allowAutoConnect);
      return;
    }

    const bool leftPressed = mappedInput.wasPressed(MappedInputManager::Button::Left);
    if (leftPressed) {
      const bool hasSavedPassword = !networks.empty() && networks[selectedNetworkIndex].hasSavedPassword;
      if (hasSavedPassword) {
        selectedSSID = networks[selectedNetworkIndex].ssid;
        state = WifiSelectionState::FORGET_PROMPT;
        forgetPromptSelection = 0;  // Default to "Cancel"
        requestUpdate();
        return;
      }
    }

    // Touch goes through the FreeInkApp: render() registered the row hit
    // rects; route the snapshot and let onRowEvent dispatch. Long-press on a
    // network row fires "forget" while the finger is down.
    const auto route = routeTouch(mappedInput, /*withLongPress=*/true);
    if (route.routed && app.invalidated()) requestUpdate();
    if (route) return;  // dispatched to onRowEvent

    if (!networks.empty()) {
      // Swipes scroll the viewport; the selection stays put and button
      // navigation pulls the view back to it.
      const auto swipe = mappedInput.wasSwipe();
      if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
        const int delta = swipe == MappedInputManager::SwipeDir::Up ? listNav.visibleRows : -listNav.visibleRows;
        if (listNav.scrollBy(delta, static_cast<int>(networks.size()))) requestUpdate();
        return;
      }
    }

    const auto moveSelection = [this](const int index) {
      selectedNetworkIndex = static_cast<size_t>(index);
      listNav.selected = index;
      listNav.follow(static_cast<int>(networks.size()));
      requestUpdate();
    };
    buttonNavigator.onNext(
        [this, &moveSelection] { moveSelection(ButtonNavigator::nextIndex(selectedNetworkIndex, networks.size())); });
    buttonNavigator.onPrevious([this, &moveSelection] {
      moveSelection(ButtonNavigator::previousIndex(selectedNetworkIndex, networks.size()));
    });
  }
}

std::string WifiSelectionActivity::getSignalStrengthIndicator(const int32_t rssi) {
  // Convert RSSI to signal bars representation
  if (rssi >= -50) {
    return "||||";  // Excellent
  }
  if (rssi >= -60) {
    return " |||";  // Good
  }
  if (rssi >= -70) {
    return "  ||";  // Fair
  }
  return "   |";  // Very weak
}

void WifiSelectionActivity::render(RenderLock&&) {
  // Don't render if we're in a keyboard-entry state - we're just transitioning
  // from the keyboard subactivity back to the main activity
  if (state == WifiSelectionState::PASSWORD_ENTRY || state == WifiSelectionState::HIDDEN_SSID_ENTRY) {
    return;
  }

  renderer.clearScreen();

  auto& theme = UITheme::getInstance();
  auto metrics = theme.getMetrics();
  Rect screen = theme.getScreenSafeArea(renderer, true, false);

  // Draw header
  // STR_NETWORKS_FOUND is ~37 bytes once the Arabic translation is substituted,
  // so 32 truncated it. See ClockSyncActivity for the same class of bug.
  char countStr[64];
  snprintf(countStr, sizeof(countStr), tr(STR_NETWORKS_FOUND), realNetworkCount);
  GUI.drawHeader(renderer, Rect{screen.x, screen.y + metrics.topPadding, screen.width, metrics.headerHeight},
                 tr(STR_WIFI_NETWORKS), UITheme::getInstance().hasMainTabs() ? nullptr : countStr);
  const int subHeight = subtitleHeight();
  const Rect subtitle{screen.x, screen.y + metrics.topPadding + metrics.headerHeight, screen.width, subHeight};
  if (subHeight > metrics.tabBarHeight) {
    // The same measured band is reserved by buildListScreen, keeping rows and
    // their hit regions clear of translated MAC/count text.
    GUI.drawSubHeader(renderer, subtitle, nullptr, nullptr);
    const int padding = UiHighDpiProfile::enabled ? UiHighDpiProfile::contentPadding : 20;
    const int width = std::max(1, subtitle.width - 2 * padding);
    fui::TextStyle text;
    text.font = fui::GfxRendererTarget::FONT_BODY;
    text.maxLines = 4;
    text.bold = true;
    const int macHeight = fui::measureWrappedText(uiTarget, cachedMacAddress.c_str(), text, width).height;
    uiTarget.text(fui::Rect{static_cast<int16_t>(subtitle.x + padding), static_cast<int16_t>(subtitle.y),
                            static_cast<int16_t>(width), static_cast<int16_t>(macHeight)},
                  cachedMacAddress.c_str(), text);
    text.bold = false;
    text.align = fui::TextAlign::Right;
    const int countY = subtitle.y + macHeight + std::max(6, metrics.verticalSpacing);
    uiTarget.text(fui::Rect{static_cast<int16_t>(subtitle.x + padding), static_cast<int16_t>(countY),
                            static_cast<int16_t>(width), static_cast<int16_t>(subtitle.y + subHeight - countY)},
                  countStr, text);
  } else {
    GUI.drawSubHeader(renderer, subtitle, cachedMacAddress.c_str(),
                      UITheme::getInstance().hasMainTabs() ? countStr : nullptr);
  }

  if (mappedInput.hasTouch() &&
      (state == WifiSelectionState::SCANNING || state == WifiSelectionState::AUTO_CONNECTING ||
       state == WifiSelectionState::CONNECTING || state == WifiSelectionState::CONNECTION_FAILED)) {
    renderUi();
    renderer.displayBuffer();
    return;
  }

  switch (state) {
    case WifiSelectionState::NETWORK_ERROR: {
      renderUi();
      const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_RETRY), "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      break;
    }
    case WifiSelectionState::AUTO_CONNECTING:
      renderConnecting(&screen, &metrics);
      break;
    case WifiSelectionState::SCANNING:
      renderConnecting(&screen, &metrics);  // Reuse connecting screen with different message
      break;
    case WifiSelectionState::NETWORK_LIST:
      renderNetworkList(&screen, &metrics);
      break;
    case WifiSelectionState::HIDDEN_SSID_ENTRY:
      // Transitioning to/from the SSID keyboard subactivity - nothing to draw
      break;
    case WifiSelectionState::CONNECTING:
      renderConnecting(&screen, &metrics);
      break;
    case WifiSelectionState::CONNECTED:
      renderConnected(&screen, &metrics);
      break;
    case WifiSelectionState::SAVE_PROMPT:
    case WifiSelectionState::FORGET_PROMPT: {
      // The app's screen builder draws the option dialog panel itself.
      renderUi();
      const auto labels =
          mappedInput.mapLabels(state == WifiSelectionState::SAVE_PROMPT ? tr(STR_CANCEL) : tr(STR_BACK),
                                tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      break;
    }
    case WifiSelectionState::CONNECTION_FAILED:
      renderConnectionFailed(&screen, &metrics);
      break;
  }

  renderer.displayBuffer();
}

void WifiSelectionActivity::listScreen(UiScreen& screen, void* user) {
  static_cast<WifiSelectionActivity*>(user)->buildListScreen(screen);
}

int WifiSelectionActivity::subtitleHeight() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  if (!UITheme::getInstance().hasMainTabs()) return metrics.tabBarHeight;
  char count[64];
  snprintf(count, sizeof(count), tr(STR_NETWORKS_FOUND), realNetworkCount);
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int padding = UiHighDpiProfile::enabled ? UiHighDpiProfile::contentPadding : 20;
  const int width = std::max(1, safe.width - 2 * padding);
  fui::TextStyle text;
  text.font = fui::GfxRendererTarget::FONT_BODY;
  text.maxLines = 4;
  const int countWidth = uiTarget.measureText(text.font, count, text).width;
  text.bold = true;
  if (uiTarget.measureText(text.font, cachedMacAddress.c_str(), text).width + countWidth + 10 <= width) {
    return metrics.tabBarHeight;
  }
  const int macHeight = fui::measureWrappedText(uiTarget, cachedMacAddress.c_str(), text, width).height;
  text.bold = false;
  const int countHeight = fui::measureWrappedText(uiTarget, count, text, width).height;
  return std::max(metrics.tabBarHeight + 1, macHeight + countHeight + std::max(6, metrics.verticalSpacing));
}

void WifiSelectionActivity::buildListScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  // Content below the header + MAC sub-band, above the legend line.
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight + subtitleHeight() +
                                       metrics.verticalSpacing),
                  static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                  static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height) +
                                       renderer.getLineHeight(SMALL_FONT_ID) + metrics.verticalSpacing * 2),
                  static_cast<int16_t>(safe.x)});

  if (state == WifiSelectionState::SAVE_PROMPT || state == WifiSelectionState::FORGET_PROMPT) {
    buildPromptDialog(screen);
    return;
  }

  if (state == WifiSelectionState::NETWORK_ERROR) {
    if (mappedInput.hasTouch()) addTouchControls(screen, tr(STR_RETRY), ACTION_SCAN);
    screen.centeredText(tr(STR_ERROR_GENERAL_FAILURE), screen.theme().bodyText);
    return;
  }

  if (mappedInput.hasTouch()) {
    switch (state) {
      case WifiSelectionState::SCANNING:
      case WifiSelectionState::AUTO_CONNECTING:
      case WifiSelectionState::CONNECTING: {
        addTouchControls(screen, autoConnecting ? tr(STR_SHOW_NETWORKS) : nullptr, ACTION_RETURN);
        const auto body = screen.contentRect();
        const Rect bounds{body.x, body.y, body.width, body.height};
        renderConnecting(&bounds, &metrics);
        return;
      }
      case WifiSelectionState::CONNECTION_FAILED: {
        addTouchControls(screen, tr(STR_RETRY), ACTION_SCAN);
        auto text = screen.theme().bodyText;
        text.maxLines = 3;
        fui::TextAreaProps heading;
        heading.text = tr(STR_CONNECTION_FAILED);
        heading.style = text;
        heading.showCaret = false;
        heading.style.maxLines = 2;
        screen.textArea(heading, screen.target().lineHeight(text.font) * 2);
        text.align = fui::TextAlign::Center;
        text.maxLines = std::max(1, std::min(3, screen.contentRect().height / screen.target().lineHeight(text.font)));
        screen.target().text(screen.contentRect(), connectionError.c_str(), text);
        return;
      }
      case WifiSelectionState::NETWORK_LIST:
        addTouchControls(screen, tr(STR_RETRY), ACTION_SCAN);
        break;
      default:
        break;
    }
  }

  if (networks.empty()) {
    screen.centeredText(tr(STR_NO_NETWORKS), screen.theme().bodyText);
    return;
  }

  // networkStatuses/networkRowItems are built once per processWifiScanResults()
  // call (see rebuildNetworkRowItems()) and reused here on every repaint.
  fui::ListProps props;
  props.items = networkRowItems.data();
  props.count = static_cast<uint16_t>(networkRowItems.size());
  props.action = ACTION_ROW;
  // Tap opens; long-press a saved network forgets it (physical buttons stay in loop()).
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  props.valueInset = 8;  // air between the signal bars and the row edge
  // Long SSIDs grow their row to a second line; the trailing value is
  // just the short status glyphs, so skip the balanced 60%-band wrap cap.
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 2;
  props.balanceWrappedLabelWithValue = false;
  listNav.selected = static_cast<int>(selectedNetworkIndex);
  props.partialTrailingRow = true;
  screen.syncListViewport(listNav, props, static_cast<int>(networks.size()));
  screen.list(props);
}

void WifiSelectionActivity::addTouchControls(UiScreen& screen, const char* label, const fui::ActionId action) {
  const auto& theme = screen.theme();
  const int gap = std::max(6, UiHighDpiProfile::enabled ? UiHighDpiProfile::controlGap : theme.spaceLg);
  const int height =
      UiHighDpiProfile::enabled ? UiHighDpiProfile::buttonHeight : std::max(theme.rowHeight, theme.minTouchSize);
  const fui::Rect band = screen.takeBottom(height, gap);
  const int width = label ? (band.width - gap) / 2 : band.width;
  fui::ButtonProps cancel;
  cancel.label = state == WifiSelectionState::NETWORK_ERROR ? tr(STR_BACK) : tr(STR_CANCEL);
  cancel.action = ACTION_CANCEL;
  cancel.inputMask = fui::InputTouch;
  cancel.minTouchSize = static_cast<int16_t>(height);
  cancel.text = theme.bodyText;
  fui::button(screen.frame(), fui::Rect{band.x, band.y, static_cast<int16_t>(width), band.height}, cancel);
  if (label) {
    fui::ButtonProps confirm = cancel;
    confirm.label = label;
    confirm.action = action;
    fui::button(screen.frame(),
                fui::Rect{static_cast<int16_t>(band.x + width + gap), band.y, static_cast<int16_t>(width), band.height},
                confirm);
  }
}

void WifiSelectionActivity::buildPromptDialog(UiScreen& screen) {
  const bool isForget = state == WifiSelectionState::FORGET_PROMPT;

  // Owned for the duration of the draw; the dialog wraps long SSIDs itself.
  const std::string ssidInfo = std::string(tr(STR_NETWORK_PREFIX)) + selectedSSID;

  const int selection = isForget ? forgetPromptSelection : savePromptSelection;
  fui::DialogOption options[2];
  options[0].label = isForget ? tr(STR_CANCEL) : tr(STR_YES);
  options[1].label = isForget ? tr(STR_FORGET_NETWORK) : tr(STR_NO);
  for (int i = 0; i < 2; i++) {
    options[i].action = ACTION_PROMPT;
    options[i].value = static_cast<int16_t>(i);
    options[i].state = selection == i ? fui::StateFocused : fui::StateNormal;
  }

  fui::OptionDialogProps props;
  props.title = isForget ? tr(STR_FORGET_NETWORK) : tr(STR_CONNECTED);
  props.headline = ssidInfo.c_str();
  props.message = isForget ? tr(STR_FORGET_AND_REMOVE) : tr(STR_SAVE_PASSWORD);
  props.options = options;
  props.optionCount = 2;
  // Stacked full-width options (matching OptionPopup): side-by-side halves
  // truncate the long "Forget network" label.
  props.verticalOptions = true;
  props.titleText = screen.theme().smallText;
  props.titleText.bold = true;
  // TextStyle defaults to maxLines=1 (ellipsis truncation); let the SSID
  // headline and the question wrap. optionDialogHeight measures with the same
  // styles, so the dialog grows to fit the wrapped lines.
  props.headlineText = screen.theme().bodyText;
  props.headlineText.maxLines = 2;
  props.messageText = screen.theme().smallText;
  props.messageText.maxLines = 3;
  props.buttonText = screen.theme().smallText;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  // defaultPopupStyles() (fui::optionDialog's fallback when styles is left
  // unset) has no border; opt one in explicitly using the theme's popup frame
  // metrics, matching OptionPopup::render().
  const auto& metrics = UITheme::getInstance().getMetrics();
  props.styles = fui::defaultPopupStyles();
  props.styles.normal.border = fui::Paint::solid(fui::Color::Black);
  props.styles.normal.borderWidth = static_cast<uint8_t>(metrics.popupFrameThickness);
  props.styles.normal.radius = static_cast<uint8_t>(metrics.popupCornerRadius);
  props.styles.selected = props.styles.normal;
  props.styles.focused = props.styles.normal;
  props.styles.active = props.styles.normal;
  props.styles.disabled = props.styles.normal;

  const fui::Rect body = screen.body();
  int16_t width = static_cast<int16_t>(renderer.getScreenWidth() * 3 / 4);
  if (width > body.width) width = body.width;
  const int16_t height = fui::optionDialogHeight(screen.target(), props, width);
  fui::optionDialog(screen.frame(), fui::centeredRect(body, fui::Size{width, height}), props);
}

void WifiSelectionActivity::renderNetworkList(const Rect* screen, const ThemeMetrics* metrics) {
  renderUi();
  if (networks.empty() && !mappedInput.hasTouch()) {
    // Below the centered "no networks" line the app drew. Touch boards get an
    // on-screen Retry button from the screen builder instead of this hint.
    const auto height = renderer.getLineHeight(UI_10_FONT_ID);
    const auto top = screen->y + (screen->height - height) / 2;
    UITheme::drawCenteredText(renderer, *screen, SMALL_FONT_ID, top + height + 10, tr(STR_PRESS_OK_SCAN));
  }

  GUI.drawHelpText(renderer,
                   Rect{screen->x, screen->y + screen->height - renderer.getLineHeight(SMALL_FONT_ID), screen->width,
                        renderer.getLineHeight(SMALL_FONT_ID)},
                   tr(STR_NETWORK_LEGEND));

  const bool hasSavedPassword = !networks.empty() && networks[selectedNetworkIndex].hasSavedPassword;
  const char* forgetLabel = hasSavedPassword ? tr(STR_FORGET_BUTTON) : "";

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_CONNECT), forgetLabel, tr(STR_RETRY));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void WifiSelectionActivity::renderConnecting(const Rect* screen, const ThemeMetrics* metrics) const {
  constexpr int MAX_STATUS_LINES = 2;
  const auto height = renderer.getLineHeight(UI_10_FONT_ID);
  const auto top = screen->y + (screen->height - height) / 2;
  const int statusX = screen->x + metrics->contentSidePadding;
  const int statusWidth = screen->width - metrics->contentSidePadding * 2;
  if (statusWidth <= 0 || screen->height < height) return;

  if (state == WifiSelectionState::SCANNING) {
    const char* statusText = autoConnecting ? tr(STR_FINDING_SAVED_WIFI) : tr(STR_SCANNING);
    const Rect statusBounds{statusX, screen->y, statusWidth, screen->height};
    UITheme::drawCenteredWrappedText(renderer, statusBounds, UI_10_FONT_ID, statusText, MAX_STATUS_LINES);
  } else {
    const char* statusText = autoConnecting ? tr(STR_CONNECTING_SAVED_WIFI) : tr(STR_CONNECTING);
    const Rect statusBounds{statusX, screen->y, statusWidth, top - metrics->verticalSpacing - screen->y};
    UITheme::drawCenteredWrappedText(renderer, statusBounds, UI_12_FONT_ID, statusText, MAX_STATUS_LINES, true,
                                     EpdFontFamily::BOLD, UITheme::TextVerticalAlignment::BOTTOM);

    char ssidInfo[26];
    if (snprintf(ssidInfo, sizeof(ssidInfo), "%s%s", tr(STR_TO_PREFIX), selectedSSID.c_str()) > 25) {
      const int length = utf8SafeTruncateBuffer(ssidInfo, 22);
      snprintf(ssidInfo + length, sizeof(ssidInfo) - length, "...");
    }
    const Rect ssidBounds{statusX, top, statusWidth, height};
    {
      const GfxRenderer::ClipScope clip(renderer, ssidBounds.x, ssidBounds.y, ssidBounds.width, ssidBounds.height);
      UITheme::drawCenteredText(renderer, ssidBounds, UI_10_FONT_ID, top, ssidInfo);
    }
  }
  if (autoConnecting && !mappedInput.hasTouch()) {
    const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_SHOW_NETWORKS), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
}

void WifiSelectionActivity::renderConnected(const Rect* screen, const ThemeMetrics* metrics) const {
  const auto height = renderer.getLineHeight(UI_10_FONT_ID);
  const auto top = screen->y + (screen->height - height * 4) / 2;

  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top - 30, tr(STR_CONNECTED), true, EpdFontFamily::BOLD);

  std::string ssidInfo = std::string(tr(STR_NETWORK_PREFIX)) + selectedSSID;
  if (ssidInfo.length() > 28) {
    ssidInfo.replace(25, ssidInfo.length() - 25, "...");
  }
  UITheme::drawCenteredText(renderer, *screen, UI_10_FONT_ID, top + 10, ssidInfo.c_str());

  const std::string ipInfo = std::string(tr(STR_IP_ADDRESS_PREFIX)) + connectedIP;
  UITheme::drawCenteredText(renderer, *screen, UI_10_FONT_ID, top + 40, ipInfo.c_str());

  // Use centralized button hints
  const auto labels = mappedInput.mapLabels("", tr(STR_DONE), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void WifiSelectionActivity::renderConnectionFailed(const Rect* screen, const ThemeMetrics* metrics) const {
  const auto height = renderer.getLineHeight(UI_10_FONT_ID);
  const auto top = screen->y + (screen->height - height * 2) / 2;

  UITheme::drawCenteredText(renderer, *screen, UI_12_FONT_ID, top - 20, tr(STR_CONNECTION_FAILED), true,
                            EpdFontFamily::BOLD);
  UITheme::drawCenteredText(renderer, *screen, UI_10_FONT_ID, top + 20, connectionError.c_str());

  // Use centralized button hints
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_DONE), "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void WifiSelectionActivity::onComplete(const bool connected) {
  ActivityResult result;
  result.isCancelled = !connected;
  if (connected) {
    result.data = WifiResult{true, selectedSSID, connectedIP};
  }
  setResult(std::move(result));
  finish();
}
