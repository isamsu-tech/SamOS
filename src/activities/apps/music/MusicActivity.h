#pragma once
// SamOS music player: MP3/WAV from SD /music, background playback while
// reading (leaving this page does not stop the music).
#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "sam/SamAudio.h"
#include "util/ButtonNavigator.h"

class MusicActivity final : public Activity {
 public:
  // initialPath: a file tapped in the file browser -- it starts playing
  // on entry. returnToCaller: this page was pushed over the browser, so
  // Back pops back to the exact browser position instead of going to Apps.
  // autoPlay: entered from the home tile -- start/resume playback on
  // entry. From Apps it stays false (no auto-play).
  MusicActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string initialPath = {},
                bool returnToCaller = false, bool autoPlay = false);
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override;

 private:
  ButtonNavigator buttonNavigator;
  std::string initialPath;
  bool returnToCaller = false;
  bool autoPlay = false;
  bool autoPlayPending = false;
  int selected = 0;
  int scrollTop = 0;
  std::string notice;
  unsigned long noticeUntil = 0;
  uint32_t lastShownSecond = UINT32_MAX;
  sam::PlayState lastShownState = sam::PlayState::Idle;
  int lastShownIndex = -2;

  void showNotice(std::string text);
  void playSelected();
  void ensureSelectedVisible(int visibleRows);
};
