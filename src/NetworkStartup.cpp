#include "NetworkStartup.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <Logging.h>
#include <WiFi.h>

#if !defined(SIMULATOR)
#include <esp_heap_caps.h>
#include <esp_wifi.h>
#include <sdkconfig.h>
#endif

#include "BleInput.h"
#include "WifiCredentialStore.h"
#include "SdCardFontSystem.h"
#include "activities/RenderLock.h"

namespace {

constexpr size_t MIN_FREE_PSRAM = 256 * 1024;
constexpr size_t MIN_FREE_INTERNAL = 64 * 1024;
constexpr size_t MIN_LARGEST_INTERNAL_BLOCK = 32 * 1024;

struct MemorySnapshot {
  size_t freePsram;
  size_t freeInternal;
  size_t largestInternalBlock;
};

constexpr bool shouldReleaseRenderMemory(const MemorySnapshot& memory) {
  return memory.freePsram < MIN_FREE_PSRAM || memory.freeInternal < MIN_FREE_INTERNAL ||
         memory.largestInternalBlock < MIN_LARGEST_INTERNAL_BLOCK;
}

static_assert(shouldReleaseRenderMemory({0, MIN_FREE_INTERNAL, MIN_LARGEST_INTERNAL_BLOCK}));
static_assert(shouldReleaseRenderMemory({MIN_FREE_PSRAM - 1, MIN_FREE_INTERNAL, MIN_LARGEST_INTERNAL_BLOCK}));
static_assert(shouldReleaseRenderMemory({MIN_FREE_PSRAM, MIN_FREE_INTERNAL - 1, MIN_LARGEST_INTERNAL_BLOCK}));
static_assert(shouldReleaseRenderMemory({MIN_FREE_PSRAM, MIN_FREE_INTERNAL, MIN_LARGEST_INTERNAL_BLOCK - 1}));
static_assert(!shouldReleaseRenderMemory({MIN_FREE_PSRAM, MIN_FREE_INTERNAL, MIN_LARGEST_INTERNAL_BLOCK}));

// Standby WiFi restore state (see NetworkStartup.h). One static SSID
// copy (<= 32 bytes) instead of a heap object per wake: the Standby
// activity that snapshot it no longer exists when this runs.
constexpr uint32_t kStandbyRestoreTimeoutMs = 15000u;  // same as the silent-connect timeout
std::string g_standbyRestoreSsid;
bool g_standbyRestoreArmed = false;
bool g_standbyRestoreStarted = false;
uint32_t g_standbyRestoreDeadlineMs = 0;

void clearStandbyRestore() {
  g_standbyRestoreSsid.clear();
  g_standbyRestoreArmed = false;
  g_standbyRestoreStarted = false;
  g_standbyRestoreDeadlineMs = 0;
}

MemorySnapshot readMemorySnapshot() {
#if defined(SIMULATOR)
  return {MIN_FREE_PSRAM, MIN_FREE_INTERNAL, MIN_LARGEST_INTERNAL_BLOCK};
#elif defined(BOARD_HAS_PSRAM) && defined(CONFIG_SPIRAM_USE_MALLOC) && CONFIG_SPIRAM_USE_MALLOC
  constexpr uint32_t INTERNAL_CAPS = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  return {heap_caps_get_free_size(MALLOC_CAP_SPIRAM), heap_caps_get_free_size(INTERNAL_CAPS),
          heap_caps_get_largest_free_block(INTERNAL_CAPS)};
#else
  return {};
#endif
}

}  // namespace

namespace NetworkStartup {

void logMemory(const char* stage) {
  const auto internal = HalMemory::getInternalHeap();
#if defined(SIMULATOR)
  const HalMemory::HeapStats dma{};  // No hardware DMA heap in the desktop simulator.
#else
  const auto dma = HalMemory::getInternalDmaHeap();
#endif
  const auto psram = HalMemory::getPsramHeap();
  LOG_INF("NET", "%s: internal free=%u largest=%u, DMA free=%u largest=%u, PSRAM free=%u", stage,
          static_cast<unsigned>(internal.freeBytes), static_cast<unsigned>(internal.largestBlockBytes),
          static_cast<unsigned>(dma.freeBytes), static_cast<unsigned>(dma.largestBlockBytes),
          static_cast<unsigned>(psram.freeBytes));
}

void prepare(GfxRenderer& renderer) {
  logMemory("before font reclaim");
  const MemorySnapshot before = readMemorySnapshot();
  if (!shouldReleaseRenderMemory(before)) return;

  {
    RenderLock lock;
    sdFontSystem.releaseLoadedFont(renderer);
    if (auto* fontCache = renderer.getFontCacheManager()) fontCache->clearCache();
  }
  logMemory("after font reclaim");
}

bool setMode(GfxRenderer& renderer, const wifi_mode_t mode) {
  bleinput::stop();
  logMemory("after BLE stop");
  prepare(renderer);
  const bool started = WiFi.mode(mode);
#ifdef SAMOS_PRODUCT
  if (started && mode == WIFI_STA) {
    // Shared by the Home toggle and WifiSelectionActivity. Modem sleep
    // (the SDK default) drops idle station links on this board and there
    // was no auto-reconnect on the Home path, so a join looked like it
    // "popped out" shortly after connecting (report #8). Credentials live
    // in WifiCredentialStore (SD), never in SDK NVS.
    WiFi.persistent(false);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);
  }
#endif
  logMemory(started ? "WiFi mode ready" : "WiFi mode failed");
  return started;
}

bool isConnected() { return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0); }

bool reconnectSavedInBackground(GfxRenderer& renderer) {
  WIFI_STORE.ensureLoaded();
  return reconnectSsidInBackground(renderer, WIFI_STORE.getLastConnectedSsid());
}

bool reconnectSsidInBackground(GfxRenderer& renderer, const std::string& ssid) {
  if (isConnected()) {
    LOG_INF("WIFI", "Already connected to %s, not reconnecting", WiFi.SSID().c_str());
    return true;
  }
  if (ssid.empty()) return false;
  WIFI_STORE.ensureLoaded();
  const auto cred = WIFI_STORE.findCredential(ssid);
  if (!cred) return false;
  if (!setMode(renderer, WIFI_STA)) return false;
  // Association + DHCP run in the WiFi task; the UI/reader proceeds
  // immediately and entries that need the network find it up.
  if (cred->hasApInfo()) {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str(), cred->channel, cred->bssid.data());
  } else if (cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  LOG_INF("WIFI", "Background re-join of saved AP %s started", cred->ssid.c_str());
  return true;
}

void armStandbyWifiRestore(const std::string& ssid) {
  g_standbyRestoreSsid = ssid;
  g_standbyRestoreArmed = !ssid.empty();
  g_standbyRestoreStarted = false;
  g_standbyRestoreDeadlineMs = 0;
  LOG_INF("WIFI", "Standby WiFi restore armed for %s", ssid.c_str());
}

void cancelStandbyWifiRestore() {
  if (!g_standbyRestoreArmed) return;
  LOG_INF("WIFI", "Standby WiFi restore of %s cancelled, network page owns the radio",
          g_standbyRestoreSsid.c_str());
  clearStandbyRestore();
}

void pumpStandbyWifiRestore(GfxRenderer& renderer, const bool mayStart) {
  if (!g_standbyRestoreArmed) return;

  if (!g_standbyRestoreStarted) {
    if (!mayStart) return;  // still at rest / shutting down: stay off
    if (isConnected()) {
      LOG_INF("WIFI", "Standby WiFi restore not needed, already connected to %s", WiFi.SSID().c_str());
      clearStandbyRestore();
      return;
    }
    if ((WiFi.getMode() & WIFI_MODE_AP) != 0) {
      LOG_INF("WIFI", "Standby WiFi restore cancelled, AP mode owns the radio");
      clearStandbyRestore();
      return;
    }
    if (!reconnectSsidInBackground(renderer, g_standbyRestoreSsid)) {
      // No saved credential or the radio would not start: stay truthfully
      // off instead of retrying behind the user's back.
      LOG_ERR("WIFI", "Standby WiFi restore of %s could not start", g_standbyRestoreSsid.c_str());
      clearStandbyRestore();
      return;
    }
    g_standbyRestoreStarted = true;
    g_standbyRestoreDeadlineMs = millis() + kStandbyRestoreTimeoutMs;
    return;
  }

  if (isConnected()) {
    LOG_INF("WIFI", "Standby WiFi restore %s: connected to %s",
            WiFi.SSID() == g_standbyRestoreSsid.c_str() ? "done" : "superseded", WiFi.SSID().c_str());
    clearStandbyRestore();
    return;
  }
  const wifi_mode_t mode = WiFi.getMode();
  if (mode == WIFI_MODE_NULL || (mode & WIFI_MODE_AP) != 0) {
    // Switched off or taken over by hotspot while joining: that choice
    // wins, and the displayed state already matches it.
    LOG_INF("WIFI", "Standby WiFi restore cancelled, radio state changed (mode=%d)", static_cast<int>(mode));
    clearStandbyRestore();
    return;
  }
  if (static_cast<int32_t>(millis() - g_standbyRestoreDeadlineMs) < 0) return;  // still joining

  // Bounded window expired: one attempt, no loop. Full teardown so the
  // icon/tile read off (not "connecting" forever), the CPU idle
  // downclock is allowed again, and the page-turner BLE lifecycle --
  // which only runs with WiFi off -- can restart.
  LOG_ERR("WIFI", "Standby WiFi restore of %s timed out, WiFi off", g_standbyRestoreSsid.c_str());
  WiFi.disconnect(false);
  delay(30);
  WiFi.mode(WIFI_OFF);
#if !defined(SIMULATOR)
  esp_wifi_deinit();
#endif
  clearStandbyRestore();
}

}  // namespace NetworkStartup
