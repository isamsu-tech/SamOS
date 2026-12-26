#pragma once
// SamOS voice recorder: 16 kHz mono WAV to SD /recordings, with playback,
// Zhuyin rename and delete. Recording stops and saves when leaving.
#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "sam/SamAudio.h"
#include "util/ButtonNavigator.h"

class RecorderActivity final : public Activity {
 public:
  // autoRecord: entered from the home tile -- start recording on
  // entry. From Apps it stays false (no auto-record).
  RecorderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool autoRecord = false);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override;

 private:
  ButtonNavigator buttonNavigator;
  bool autoRecordPending = false;
  int selected = 0;
  bool listFace = false;  // v3.30 disc top toggles 錄音清單/錄音畫面
  int scrollTop = 0;
  std::string notice;
  unsigned long noticeUntil = 0;
  unsigned long deleteArmedUntil = 0;
  uint32_t lastShownRecordMs = UINT32_MAX;
  int lastShownLevel = -1;
  sam::PlayState lastShownState = sam::PlayState::Idle;

  void showNotice(std::string text);
  void toggleRecording();
  void handleCenterButton();  // v3.33 state dispatch: preview/recording/idle
  void togglePlaySelected();
  void openRename();
  void deleteSelected();
};
