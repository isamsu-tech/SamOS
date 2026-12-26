#pragma once
#ifdef SAMOS_PRODUCT
#include <atomic>
#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "sam/SamProgressSync.h"

// Runs one WebDAV progress sync: joins Wi-Fi when needed (the saved-network
// auto-connect first), syncs on a background worker task, and shows the
// outcome. The Syncing screen is requested immediately on entry / Wi-Fi
// ready -- v3.19 ran syncNow() synchronously on the UI task when Wi-Fi
// was already connected, so the previous screen froze for seconds and
// the Syncing frame never appeared. Success shows briefly
// (~1.8 s) then returns to the previous screen on its own -- the reader
// menu path silent-restarts back into the book (applying a newer synced
// position on reopen), the Settings path returns to Settings -- exactly
// the exit a manual Back/Confirm used to trigger. Failures stay on the
// message screen until dismissed, so the reason can be read; the sync
// itself is time-bounded and always returns.
class SamWebDavSyncActivity final : public Activity {
 public:
  // returnToReader: launched from the reader menu -- exit silent-restarts
  // back into the open book instead of Settings, so a newer synced
  // position is applied on reopen and the TLS heap is reclaimed either way.
  SamWebDavSyncActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool returnToReader = false)
      : Activity("SamWebDavSync", renderer, mappedInput), returnToReader_(returnToReader) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  // Also while the success message is counting down to its auto-return:
  // falling asleep in that window would strand the return (and, from the
  // reader, the reopen that applies the synced position). A failure
  // screen may sleep as before.
  bool preventAutoSleep() override { return state_ != Failed; }

 private:
  enum State { Syncing, Done, Failed };
  State state_ = Syncing;
  // Wi-Fi was already up when we arrived (SamOS keeps it up after a Settings
  // join): leave it up. When we brought it up ourselves, onExit tears it
  // down and silently restarts to Settings to reclaim the TLS heap, the
  // same lifecycle as the font/wallpaper downloaders.
  bool returnToReader_ = false;
  bool wifiWasConnected_ = false;
  bool usedNetwork_ = false;
  // Timing for the [SYNC] measurement logs (Wi-Fi wait, sync, total).
  uint32_t enterMs_ = 0;
  // Success auto-return: stamped by render() after the Done frame has
  // actually been pushed to the panel (render runs on its own task and
  // an e-ink refresh is not instant, so stamping at sync completion
  // could return before the message was ever visible). loop() finishes
  // once the message has been on screen for kDoneAutoReturnMs.
  static constexpr uint32_t kDoneAutoReturnMs = 1800;
  std::atomic<bool> doneRendered_{false};
  std::atomic<uint32_t> doneShownAtMs_{0};
  bool finishRequested_ = false;
  sam::progress_sync::Result result_{};
  std::string detail_;

  void onWifiReady(bool success);
  // Starts the background sync worker (falls back to a deferred
  // loop()-task sync only if the worker cannot be created).
  void startSync();
  void performSync();  // worker task (or loop fallback)
  static void syncWorkerEntry(void* self);
  std::atomic<bool> syncWorkerRunning_{false};
  bool syncWorkerStackPsram_ = false;
  bool syncDeferredToLoop_ = false;
};
#endif  // SAMOS_PRODUCT
