#pragma once
// SamOS music player: MP3/WAV from SD /music, background playback while
// reading (leaving this page does not stop the music).
//
// v3.37 layout (music-mockup-v2.png): header with a house icon (home),
// the 音樂 title and a 耳機 entry; one large rounded card (headphone
// name / 耳機已連線 / 耳機未連線 on its first line) that shows either
// the now-playing view or the track list; a book icon (back to
// reading) and the play-mode switch outside the card; a control disc
// below (top = switch card view, centre = play/pause, left/right =
// previous/next track, bottom = volume -/+ with 音量 inside and the
// volume % centred under the disc); and a bottom row with the clock
// left and the battery right. Tapping 耳機 (or the card's first line)
// opens the headphone pairing list on
// this page (SamBtAudio); that pairing is separate from the BLE page
// turner. Leaving to the reader keeps playback running (邊讀邊聽).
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
  void onReturnFromPushedActivity() override;

 private:
  // Which face the large card shows. Pairing replaces card + disc with
  // the headphone device list and returns to the face it came from.
  enum class View : uint8_t { Playing, List, Radio, Pairing };  // disc-top cycles Playing->List->Radio

  ButtonNavigator buttonNavigator;
  std::string initialPath;
  bool returnToCaller = false;
  bool autoPlay = false;
  bool autoPlayPending = false;
  View view = View::Playing;
  View viewBeforePairing = View::Playing;
  int selected = 0;
  int scrollTop = 0;  // first track row of the current list page
  int pairingSelected = 0;
  int radioSelected = 0;
  int radioScrollTop = 0;
  bool pairingWasConnected = false;  // connected already on entry: stay (disconnect access)
  uint32_t pairingConnectGeneration = 0;  // CONNECT SUCCESS count on entry (v3.19)
  bool resumeAfterPairing = false;  // scan/connect paused speaker music (v3.26)
  std::string notice;
  unsigned long noticeUntil = 0;
  uint32_t lastShownSecond = UINT32_MAX;
  sam::PlayState lastShownState = sam::PlayState::Idle;
  int lastShownIndex = -2;
  // Bluetooth headphone snapshot, polled so pairing progress / a dropped
  // connection repaints without waiting for a tap.
  bool seekDragging = false;      // finger down on the progress bar
  int seekPreviewX10000 = -1;     // drag preview fraction, -1 = none
  std::string lastBtSnapshot;
  unsigned long lastBtPollMs = 0;
  // Partial progress redraw (v3.36): a per-second tick while playing
  // redraws only the progress bar + times in the retained
  // framebuffer instead of clearScreen + whole-page redraw. The
  // panel has no dirty-window API here, so displayBuffer is still
  // FAST_REFRESH; the saving is the full-page CPU redraw. Validated
  // in render() against the state captured here -- any other change
  // (tap, volume, view, notice, BT snapshot) falls back to full.
  bool partialProgressUpdate = false;
  bool playingFaceRendered = false;  // last full render was the playing face
  int partialVolume = -1;
  std::string partialBtSnapshot;

  void showNotice(std::string text);
  void playSelected();
  void playStation(int index);
  void togglePlayPauseOrPlaySelected();
  void cyclePlayMode();
  void openPairing();
  void closePairing();
  void goBackToReading();
  void goBackToPreviousPage();
};
