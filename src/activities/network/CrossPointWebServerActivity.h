#pragma once

#include <functional>
#include <memory>
#include <string>

#include "NetworkModeSelectionActivity.h"
#include "activities/Activity.h"
#include "network/CrossPointWebServer.h"

// Web server activity states
enum class WebServerActivityState {
  MODE_SELECTION,  // Showing NetworkModeSelectionActivity (Join / Calibre / Hotspot)
  WIFI_SELECTION,  // WifiSelectionActivity is active
  AP_STARTING,     // Starting Access Point mode
  SERVER_RUNNING,  // Web server is running and handling requests
  MEMORY_ERROR,    // Controlled stop, no panic/reboot on low internal RAM
  SHUTTING_DOWN    // Shutting down server and WiFi
};

/**
 * CrossPointWebServerActivity owns the device-side flow for bringing up the
 * built-in file-transfer web server.
 *
 * Shared lifecycle:
 *  - Connect WiFi (STA or AP), with mDNS for crosspoint.local resolution.
 *  - Construct CrossPointWebServer and run handleClient() from loop().
 *  - On Back, shut down WiFi and reboot via silentRestart() to release the
 *    networking stack cleanly.
 */
class CrossPointWebServerActivity final : public Activity {
  WebServerActivityState state = WebServerActivityState::MODE_SELECTION;

  // Network mode
  NetworkMode networkMode = NetworkMode::JOIN_NETWORK;
  bool isApMode = false;
  bool wifiWasConnected = false;  // pre-existing link: keep it up on exit (v3.19)
  std::string priorWifiSsid;      // SSID of that link, restored after hotspot (v3.42)
  // Set when re-entered after the heap-defrag reboot: skip mode selection, go
  // straight to Join Network, and don't reboot again.
  bool startInJoinNetwork = false;
  // Storage network transfer: mode selection lists Join Network / Create
  // Hotspot only (no Calibre / USB Drive rows).
  bool wifiOrHotspotOnly = false;

  // Web server - owned by this activity
  std::unique_ptr<CrossPointWebServer> webServer;

  // Server status
  std::string connectedIP;
  std::string connectedSSID;  // For STA mode: network name, For AP mode: AP name

  // Performance monitoring
  unsigned long lastHandleClientTime = 0;

  // Set when Back or Home is seen while an upload holds handleClient().
  bool leaveRequested = false;

  // Sustained WiFi-loss tracking; abandon only after WIFI_ABANDON_MS.
  int consecutiveDisconnects = 0;
  unsigned long firstDisconnectAt = 0;
  static constexpr unsigned long WIFI_ABANDON_MS = 5UL * 60UL * 1000UL;

  // Cached signal-strength bracket (0..4) for the WiFi indicator.
  int lastWifiBars = 0;

  void renderServerRunning() const;
  void renderWifiIndicator(int subHeaderTop) const;
  const char* headerTitle() const;

  void onNetworkModeSelected(NetworkMode mode);
  void onWifiSelectionComplete(bool connected);
  void startAccessPoint();
  void startWebServer();
  void showMemoryError();

 public:
  explicit CrossPointWebServerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                       bool startInJoinNetwork = false, bool wifiOrHotspotOnly = false)
      : Activity("CrossPointWebServer", renderer, mappedInput),
        startInJoinNetwork(startInJoinNetwork),
        wifiOrHotspotOnly(wifiOrHotspotOnly) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool skipLoopDelay() override { return webServer && webServer->isRunning(); }
  bool preventAutoSleep() override { return webServer && webServer->isRunning(); }
};
