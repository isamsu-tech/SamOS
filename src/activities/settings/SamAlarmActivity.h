#pragma once
#ifdef SAMOS_PRODUCT
#include <cstdint>

#include "activities/Activity.h"
#include "components/Rect.h"
#include "util/ButtonNavigator.h"

// SamOS alarm settings: big HH:MM with +/- steppers over/under the hour and
// minute fields, an on/off row and an alert-mode row (vibrate / sound /
// both). Tapping the digits opens the numeric keypad. Holding a stepper
// repeats (see loop()); the change is written to CrossPointSettings once,
// when the finger lifts, instead of on every step. Adjusting the time never
// switches the alarm on by itself.
class SamAlarmActivity final : public Activity {
 public:
  SamAlarmActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void onReturnFromPushedActivity() override;
  void prepareForSleep() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // Physical-key focus order: hour, minute, on/off, alert mode.
  enum Focus : int { FocusHour = 0, FocusMinute, FocusEnabled, FocusAlert, FocusCount };
  int selected = FocusHour;
  ButtonNavigator buttonNavigator;

  // Touch stepper state machine. A press on a +/- button steps once
  // immediately and marks the contact consumed, so the release tap cannot
  // step a second time; holding repeats, sliding off the button stops.
  bool touchArmed = false;     // false until a no-contact frame is seen (inherited contact guard)
  bool touchWasDown = false;   // previous frame had a contact
  bool consumeTap = false;     // swallow this contact's release tap
  bool stepperActive = false;  // finger is down on a stepper and repeats are running
  bool stepperDirty = false;   // stepped value not yet saved to SD
  bool stepperRenderPending = false;
  int stepperFocus = FocusHour;
  int stepperDelta = 0;
  Rect stepperRect{};
  unsigned long stepperPressedAt = 0;
  unsigned long stepperNextRepeatAt = 0;
  unsigned long stepperLastRenderAt = 0;

  void adjustFocus(int focus, int delta, bool persist = true);
  void openNumberPad(int focus);
  void startStepper(int focus, int delta, const Rect& rect, unsigned long now);
  void finishStepper(unsigned long now);
  void flushStepperSave();
};

// Full-screen ringing alarm, pushed over whatever is open when the alarm
// fires (see sam::alarmDue). Any key or tap stops it; it also stops by
// itself after kAutoStopMs so a forgotten alarm cannot drain the battery.
class SamAlarmRingActivity final : public Activity {
 public:
  SamAlarmRingActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return true; }

 private:
  static constexpr unsigned long kAutoStopMs = 5UL * 60UL * 1000UL;
  unsigned long startedAt = 0;
  unsigned long nextPulseAt = 0;
  unsigned long nextToneAt = 0;
  bool stopArmed = false;  // ignore the input edge that was live when pushed
  void stop();
};
#endif  // SAMOS_PRODUCT
