#pragma once

#include <WiFi.h>

#include <string>

class GfxRenderer;

namespace NetworkStartup {

// One snapshot per network lifecycle transition; no persistent buffers.
void logMemory(const char* stage);

// Preserve render memory when PSRAM/internal SRAM headroom is healthy; otherwise
// release it before the Wi-Fi driver starts allocating.
void prepare(GfxRenderer& renderer);

// The only entry point for enabling STA/AP mode in application code.
bool setMode(GfxRenderer& renderer, wifi_mode_t mode);

// True when the station is already associated with an IP (v3.19):
// every need-network entry checks this first and uses the live link
// instead of disconnecting/re-joining.
bool isConnected();

// Non-blocking re-join of the last saved AP (direct BSSID/channel when
// known) after a silent reboot that interrupted a live WiFi session,
// so the link is back before the next sync/Xiaozhi/transfer entry
// needs it. No-op when already connected or nothing is saved.
bool reconnectSavedInBackground(GfxRenderer& renderer);

// Same, for a specific saved SSID (restore the link that was up before
// hotspot mode replaced it, even if it is not the last-connected one).
bool reconnectSsidInBackground(GfxRenderer& renderer, const std::string& ssid);

// Standby WiFi restore (SamOS v3.49): Standby disconnects a connected
// station before manual light sleep (the verified WiFi-off sleep path)
// and arms the snapshot SSID here, because the Standby activity is
// destroyed on wake and cannot own the reconnect. ActivityManager
// pumps this every loop pass; mayStart is false while Standby is
// anywhere in the stack or the Sleep/Boot screen is up, so the radio
// never rejoins under the rest picture or during shutdown. One bounded
// window (15 s, the silent-connect timeout): success leaves the live
// link up, expiry tears WiFi fully off so the status icon/tile read
// truthfully disconnected, and nothing retries after that -- the user
// rejoins manually. A radio someone else took over (AP mode, a
// different SSID, switched off) cancels the restore untouched.
void armStandbyWifiRestore(const std::string& ssid);
void pumpStandbyWifiRestore(GfxRenderer& renderer, bool mayStart);
// A network page (sync/Xiaozhi/radio/hotspot/WiFi selection) took over
// the radio during the restore window: drop the restore without
// touching the link, so the deadline teardown can never kill that
// page's own join.
void cancelStandbyWifiRestore();

}  // namespace NetworkStartup
