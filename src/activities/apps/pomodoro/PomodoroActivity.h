#pragma once
// SamOS Pomodoro timer, layout after the reference video: focus/break
// segmented switch on top, a large tick-ring countdown circle with the
// remaining time and today's completed count inside, and round
// start/pause/reset buttons below (with -/+ minute pills while idle).
// Tapping the time opens the numeric keypad to type minutes directly;
// tapping the long-break or cycle-count cell in the settings strip under
// the circle opens the same keypad for that value (the end-alert cell
// still cycles vibration / sound / both). Left/right keys keep stepping
// the selected cell by one step.
// State machine: extra_pomodoro (pure C, from SamReader); the alert
// channels are unchanged (speaker tone via SamAudio, vibration fallback
// when a requested tone cannot play).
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
  // Focusable controls, in navigator order. Which of Minus/Plus vs Reset
  // is on screen depends on the timer state (see layout()).
  enum Item : int {
    ItemTabFocus = 0,
    ItemTabBreak,
    ItemTime,
    ItemMinus,
    ItemMain,
    ItemPlusOrReset,
    ItemLongBreak,
    ItemCycles,
    ItemAlert,
    ItemCount
  };

  // Single geometry source shared by render() and touch hit-testing.
  struct Layout {
    Rect tabFocus;
    Rect tabBreak;
    int circleCx;
    int circleCy;
    int circleR;
    Rect minus;   // idle only
    Rect main;    // start / pause / resume circle
    Rect plus;    // idle only
    Rect reset;   // running/paused only
    Rect longBreak;
    Rect cycles;
    Rect alert;
  };

  ButtonNavigator buttonNavigator;
  extra_pomodoro_t* pomo = nullptr;
  int selected = ItemMain;
  uint32_t lastShownRemaining = UINT32_MAX;
  extra_pomo_state_t lastShownState = EXTRA_POMO_IDLE;
  // Vibration pattern playback (non-blocking, scheduled in loop()).
  uint8_t pulsesLeft = 0;
  uint16_t pulseMs = 0;
  unsigned long nextPulseAt = 0;
  // Today's completed focus count, persisted on SD with its date key
  // (YYYYMMDD, 0 when the clock is not set yet).
  uint32_t todayKey = 0;
  uint32_t todayDone = 0;

  Layout layout() const;
  bool isIdleLike() const;     // IDLE or DONE: tabs, -/+ and time entry live
  bool breakSelected() const;  // current/idle phase is a break
  uint32_t phaseTotalSec() const;
  void switchTab(bool toBreak);
  void adjustMinutes(int delta);
  // Which value the numeric keypad edits: the current tab's minutes
  // (tapping the time), the long-break minutes, or the cycle count
  // (tapping those settings-strip cells).
  enum class NumberField { PhaseMinutes, LongBreakMinutes, Cycles };
  void openNumberPad(NumberField field);
  void activateItem(int item);
  void adjustItem(int item, int delta);
  void loadToday();
  void saveToday();
  void rollTodayIfNeeded();

  static void onPomoEvent(void* user, extra_pomo_event_t event, extra_pomo_state_t phase,
                          extra_pomo_vibrate_t vibrate, extra_pomo_sound_t sound, uint32_t completedCycles);
  void startPattern(extra_pomo_vibrate_t vibrate);
  void applySettingsToConfig();
};
