#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "StandbyFace.h"
#include "activities/Activity.h"
#include "util/SamStorageLayout.h"

struct ActivityResult;

class StandbyActivity final : public Activity {
 public:
  explicit StandbyActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("Standby", renderer, mappedInput) {}

  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  void onExit() override;

  // Standby manages its own timer/GPIO light-sleep cycles, so the framework's
  // generic deep-sleep timer stays paused for the activity's lifetime.
  bool preventAutoSleep() override { return true; }
  bool skipLoopDelay() override {
    return syncState_ == SyncState::WifiConnecting || syncState_ == SyncState::ClockSyncing;
  }

 private:
  enum class SyncState : uint8_t {
    Idle,
    Delayed,
    WifiConnecting,
    ClockSyncing,
  };

  enum class DisplayMode : uint8_t {
    Normal,     // Header + battery + face dots + face content
    Immersive,  // Face content only; supported boards light-sleep after 35s idle.
  };

  std::unique_ptr<StandbyFace> currentFace_;
  uint8_t faceIndex_ = 0;
  SyncState syncState_ = SyncState::Idle;
  uint32_t syncStartMs_ = 0;
  DisplayMode mode_ = DisplayMode::Normal;
  uint32_t lastInputMs_ = 0;
  bool inverseMode_ = false;  // Confirm toggles black-bg/white-content. Not persisted.

  void switchFace(int8_t delta);
  void startTimeSync();
  bool trySilentWifiConnect();
  void promptForWifi();
  void onWifiResult(const ActivityResult& result);
  void beginClockSync();
  void pumpTimeSync();
  void stopTimeSyncWifi();
  void completeTimeSync();
  bool processFaceTick(bool waitForUpdate);  // true when it queued a redraw
  bool tryLightSleep(uint32_t idleMs);
#ifdef SAMOS_LEGACY_PRODUCT
  void openPicturePicker(const std::string& folder = SamStorageLayout::IMAGES);
  bool drewFrame_ = false;  // B/W frames after the first refresh fast
  GfxRenderer::Orientation savedOrientation_ = GfxRenderer::Orientation::Portrait;  // restored on exit
  unsigned long enteredMs_ = 0;                                                     // for the auto power-off
  // v3.49 standby power: the CST816S touch sleeps (0xA5=0x03) for the
  // light-sleep slices and wakes by RST pulse on exit / alarm ring;
  // cumulative awake-but-idle time is capped so a standby that cannot light-sleep
  // (blocked or failing) powers off instead of draining for hours;
  // consecutive light-sleep failures back off instead of retrying in a
  // tight loop; low battery is polled on a slow cadence.
  bool touchAsleep_ = false;
  unsigned long standbyAwakeMs_ = 0;
  unsigned long lastLoopMs_ = 0;
  uint8_t lightSleepFailStreak_ = 0;
  unsigned long nextLightSleepAttemptMs_ = 0;
  unsigned long lastBatteryCheckMs_ = 0;
  uint8_t diagBlockedShown_ = 0;  // last blocked reason drawn on screen
  // v3.49 WiFi-off standby (Metalio, replaces the v3.47 modem-sleep /
  // v3.48 auto-light-sleep standby, which still cost ~3%/h connected):
  // at the light-sleep idle gate a connected station is snapshot,
  // disconnected and fully deinitialised so standby runs the verified
  // v3.46 WiFi-off manual light sleep, with the CST816S touch slept
  // too. Wake arms a bounded background re-join of the snapshot SSID
  // (NetworkStartup standby restore). wifiDisconnectedForStandby_
  // records that this Standby did the disconnect (diag "WiFi-off");
  // wifiDisconnectDeclined_ latches a disconnect that must not be
  // retried every loop (no saved credential to restore from, or the
  // radio would not reach WIFI_MODE_NULL) -- that standby stays awake
  // under the awake budget instead of stranding the link.
  bool wifiDisconnectedForStandby_ = false;
  bool wifiDisconnectDeclined_ = false;
  bool disconnectWifiForStandby();
#endif

  // Layer a 4-level grayscale refresh on top of the BW image just committed by
  // displayBuffer(): re-render the LSB then MSB planes and composite via the
  // gray LUT waveform. Used by passive faces in Immersive mode (gated on
  // wantsGrayscale, e.g. the 老黄历 calendar). The face's render() must be
  // idempotent across the three passes.
  void applyGrayscalePass(const Rect& viewport);
};
