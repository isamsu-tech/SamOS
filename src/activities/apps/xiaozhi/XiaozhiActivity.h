#pragma once
// SamOS Xiaozhi AI page: hold the talk key (BOOT/Confirm) or the on-screen
// button to speak to the public xiaozhi.me service; STT/TTS text is shown
// as a conversation. First use shows the 6-digit binding code. All
// network/audio work lives in sam::xiaozhi::Client's worker task.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "XiaozhiClient.h"
#include "activities/Activity.h"

class XiaozhiActivity final : public Activity {
 public:
  XiaozhiActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void onReturnFromPushedActivity() override;
  void prepareForSleep() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override;

 private:
  sam::xiaozhi::Client client_;
  sam::xiaozhi::Snapshot shown_;
  bool haveShown_ = false;
  bool wantRunning_ = false;     // restart after standby wake
  bool audioBusy_ = false;       // SamAudio recording owns the mic
  bool talkArmed_ = false;       // entry key/touch released at least once
  bool talkHeld_ = false;
  uint32_t talkReleaseSinceMs_ = 0;  // release hangover start, 0 = held
  uint32_t lastRenderCheckMs_ = 0;
  // Conversation paging: the panel shows one page of wrapped lines; the
  // full text is always reachable (tap panel top/bottom, swipe, or the
  // Left/Right keys) and never ellipsis-truncated.
  int scrollFirstLine_ = 0;
  bool followTail_ = true;  // new sentences keep the newest page in view
  int totalLines_ = 0;      // from the last render, for paging clamps
  // Conversation history (v2.3): completed turns, oldest first, so the
  // panel can swipe back through earlier dialogue, not just the last
  // turn the client snapshot holds. Capped to bound RAM.
  std::vector<std::pair<std::string, std::string>> history_;
  std::string prevUser_;
  std::string prevAssistant_;
  uint32_t prevTurnSeq_ = 0;
  // Typed text the client could not queue yet (worker restarting
  // after standby); loop() retries until it is queued.
  std::string unsentText_;
  int pageLines_ = 1;

  Rect statusCardRect() const;
  Rect panelRect() const;
  Rect talkButtonRect() const;
  Rect textButtonRect() const;
  void openWifiPicker();
  void openTextInput();
  void scrollPage(int dir);  // -1: previous page, +1: next page
  std::string statusText(const sam::xiaozhi::Snapshot& snap) const;
  std::string errorText(const sam::xiaozhi::Snapshot& snap) const;
};
