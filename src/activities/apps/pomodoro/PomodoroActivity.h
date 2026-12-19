#pragma once
// SamOS Pomodoro timer: focus/break cycles with a selectable end alert
// (vibration / sound / both; sound is a speaker tone via SamAudio, with
// vibration fallback when it cannot play). State machine:
// extra_pomodoro (pure C, from SamReader).
#include <cstdint>

#include "activities/Activity.h"
#include "extra_pomodoro.h"
#include "util/ButtonNavigator.h"

class PomodoroActivity final : public Activity {
 public:
  PomodoroActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override;

 private:
  // Focus rows: main button, skip, reset, focus/short/long/cycles/alert.
  enum Row : int { RowMain = 0, RowSkip, RowReset, RowFocus, RowShort, RowLong, RowCycles, RowAlert, RowCount };

  ButtonNavigator buttonNavigator;
  extra_pomodoro_t* pomo = nullptr;
  int selected = RowMain;
  uint32_t lastShownRemaining = UINT32_MAX;
  extra_pomo_state_t lastShownState = EXTRA_POMO_IDLE;
  // Vibration pattern playback (non-blocking, scheduled in loop()).
  uint8_t pulsesLeft = 0;
  uint16_t pulseMs = 0;
  unsigned long nextPulseAt = 0;

  static void onPomoEvent(void* user, extra_pomo_event_t event, extra_pomo_state_t phase,
                          extra_pomo_vibrate_t vibrate, extra_pomo_sound_t sound, uint32_t completedCycles);
  void startPattern(extra_pomo_vibrate_t vibrate);
  void applySettingsToConfig();
  void adjustRow(int row, int delta);
  void openNumberPad(int row);
  void activateRow(int row);
  const char* phaseLabel() const;
};
