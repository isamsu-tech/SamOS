#pragma once
#ifdef SAMOS_PRODUCT
#include <string>

#include "activities/Activity.h"
#include "sam/SamProgressSync.h"

// Runs one WebDAV progress sync: joins Wi-Fi when needed (the saved-network
// auto-connect first), syncs, and shows the outcome. Failures land on a
// message screen -- the sync itself is time-bounded and always returns.
class SamWebDavSyncActivity final : public Activity {
 public:
  SamWebDavSyncActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("SamWebDavSync", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return state_ == Syncing; }

 private:
  enum State { Syncing, Done, Failed };
  State state_ = Syncing;
  // Wi-Fi was already up when we arrived (SamOS keeps it up after a Settings
  // join): leave it up. When we brought it up ourselves, onExit tears it
  // down and silently restarts to Settings to reclaim the TLS heap, the
  // same lifecycle as the font/wallpaper downloaders.
  bool wifiWasConnected_ = false;
  bool usedNetwork_ = false;
  sam::progress_sync::Result result_{};
  std::string detail_;

  void onWifiReady(bool success);
  void performSync();
};
#endif  // SAMOS_PRODUCT
