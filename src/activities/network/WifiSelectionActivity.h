#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "components/UiAppHost.h"
#include "util/ButtonNavigator.h"

struct Rect;
struct ThemeMetrics;
struct WifiCredential;

// Structure to hold WiFi network information
struct WifiNetworkInfo {
  std::string ssid;
  int32_t rssi;
  bool isEncrypted;
  bool hasSavedPassword;             // Whether we have saved credentials for this network
  bool isHiddenPlaceholder = false;  // Synthetic "Add hidden network..." list entry
  // Strongest AP seen for this SSID in the scan that produced the entry.
  // Connecting with these lets WiFi.begin() associate directly instead
  // of scanning channels for the SSID again. Zero = unknown.
  std::array<uint8_t, 6> bssid{};
  int32_t channel = 0;
};

// WiFi selection states
enum class WifiSelectionState {
  AUTO_CONNECTING,    // Trying to connect to the last known network
  NETWORK_ERROR,      // WiFi startup or scan failed; explicit retry required
  SCANNING,           // Scanning for networks
  NETWORK_LIST,       // Displaying available networks
  HIDDEN_SSID_ENTRY,  // Entering SSID for a hidden network
  PASSWORD_ENTRY,     // Entering password for selected network
  CONNECTING,         // Attempting to connect
  CONNECTED,          // Successfully connected
  SAVE_PROMPT,        // Asking user if they want to save the password
  CONNECTION_FAILED,  // Connection failed
  FORGET_PROMPT       // Asking user if they want to forget the network
};

/**
 * WifiSelectionActivity is responsible for scanning WiFi APs and connecting to them.
 * It will:
 * - Enter scanning mode on entry
 * - List available WiFi networks
 * - Allow selection and launch KeyboardEntryActivity for password if needed
 * - Save the password if requested
 * - Call onComplete callback when connected or cancelled
 *
 * The onComplete callback receives true if connected successfully, false if cancelled.
 */
class WifiSelectionActivity final : public Activity, private UiAppHost {
  ButtonNavigator buttonNavigator;

  WifiSelectionState state = WifiSelectionState::SCANNING;
  size_t selectedNetworkIndex = 0;
  std::vector<WifiNetworkInfo> networks;
  // Number of real (scanned) networks, excluding the synthetic hidden-network entry
  size_t realNetworkCount = 0;

  // Row buffers derived from `networks`, rebuilt only when it changes
  // (processWifiScanResults()) instead of on every repaint — buildListScreen()
  // used to re-derive a "+ * ||||" status string per network on every render
  // (cursor move, tap flash, ...).
  std::vector<std::string> networkStatuses;
  std::vector<freeink::ui::ListItem> networkRowItems;
  void rebuildNetworkRowItems();

  // Selected network for connection
  std::string selectedSSID;
  bool selectedRequiresPassword = false;
  // AP to associate with directly (from the stored credential or the
  // scan entry just picked); zero channel/BSSID = unknown, join by SSID
  // scan instead. directApAttempt mirrors whether the in-flight attempt
  // used them, so a failure can tell stale AP info from a bad password.
  std::array<uint8_t, 6> selectedBssid{};
  int32_t selectedChannel = 0;
  bool directApAttempt = false;

  // Connection result
  std::string connectedIP;
  std::string connectionError;

  // Password to potentially save (from keyboard or saved credentials)
  std::string enteredPassword;

  // Cached MAC address string for display
  std::string cachedMacAddress;

  // Whether network was connected using a saved password (skip save prompt)
  bool usedSavedPassword = false;

  // Whether to attempt auto-connect on entry
  const bool allowAutoConnect;

  // Whether we are attempting to auto-connect or auto-scan saved networks.
  bool autoConnecting = false;

  // True from the Confirm press that stops auto-connect until that button is released.
  bool manualNetworkListRequested = false;

  // Saved SSIDs already attempted during the current auto-connect session.
  std::vector<std::string> autoAttemptedSsids;

  // Save/forget prompt selection (0 = Yes, 1 = No)
  int savePromptSelection = 0;
  int forgetPromptSelection = 0;

  // Connection timeout. The auto budget covers scan + association + DHCP
  // (WL_CONNECTED means an IP was obtained); 7 s was short enough that a
  // slow-DHCP join got killed mid-flight and fell into a full rescan plus
  // the network list, making the whole join far longer (SamOS v3.6). An
  // absent AP or wrong password still fails early via WL_NO_SSID_AVAIL /
  // WL_CONNECT_FAILED, so the longer budget only waits on a join that is
  // actually progressing.
  static constexpr unsigned long CONNECTION_TIMEOUT_MS = 15000;
  static constexpr unsigned long AUTO_CONNECTION_TIMEOUT_MS = 10000;
  // A direct BSSID/channel attempt either associates quickly or the AP
  // info is stale (AP moved channel / was replaced): give it 5 s, then
  // fall back to one SSID-only fast-scan attempt for the same network
  // instead of burning the whole auto budget before recovering. If the
  // station has already associated and only DHCP is slow, the attempt
  // keeps the full budget above (checked in checkConnectionStatus()).
  static constexpr unsigned long DIRECT_CONNECTION_TIMEOUT_MS = 5000;
  unsigned long connectionStartTime = 0;
  // Measurement stamps for the [WIFI] timing logs: activity entry and
  // the current scan, so a slow join can be split into setup / scan /
  // association+DHCP from the serial log alone.
  unsigned long enterTime = 0;
  unsigned long scanStartTime = 0;

  // The UiAppHost app hosts the network list and the save/forget prompts
  // (themed rows and dialogs, touch routing). Connecting/scanning share the
  // centered-text renderer; touch screens reserve their controls first.
  // Viewport memory (top/visibleRows) for the network list; `selected` is
  // mirrored from selectedNetworkIndex at build/move time.
  freeink::ui::ListNav listNav;

  static void listScreen(UiScreen& screen, void* user);
  static void onRowEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onScanEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onCancelEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onReturnEvent(const freeink::ui::ActionEvent& event, void* user);
  void addTouchControls(UiScreen& screen, const char* label, freeink::ui::ActionId action);
  void returnFromFailure();
  static void onPromptEvent(const freeink::ui::ActionEvent& event, void* user);
  int subtitleHeight() const;
  void buildListScreen(UiScreen& screen);
  void buildPromptDialog(UiScreen& screen);

  void renderNetworkList(const Rect* screen, const ThemeMetrics* metrics);
  void renderPasswordEntry(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderConnecting(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderConnected(const Rect* screen, const ThemeMetrics* metrics) const;
  void renderConnectionFailed(const Rect* screen, const ThemeMetrics* metrics) const;

  void showNetworkError();
  void startWifiScan(bool autoScan = false);
  void processWifiScanResults();
  void appendHiddenNetworkEntry();
  void selectNetwork(int index);
  void promptHiddenSsid();
  void promptPasswordEntry();
  void attemptConnection();
  void checkConnectionStatus();
  // apBssid/apChannel: fresh AP info from a scan, overriding the
  // credential's stored hint when given.
  bool tryAutoConnectCredential(const WifiCredential& cred, const std::array<uint8_t, 6>* apBssid = nullptr,
                                int32_t apChannel = 0);
  bool tryNextSavedNetworkFromScan();
  // staleApRetryable: the failure mode (no such AP / timeout) could be
  // stale BSSID/channel info, so one SSID-only retry is worthwhile.
  // Auth failure is not retryable -- same credentials would fail again.
  void handleAutoConnectFailure(bool staleApRetryable);
  void showNetworkListFromAutoConnect();
  bool hasAttemptedAutoSsid(const std::string& ssid) const;
  static std::string getSignalStrengthIndicator(int32_t rssi);

  void onComplete(bool connected);

 public:
  explicit WifiSelectionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool autoConnect = true);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return true; }
};
