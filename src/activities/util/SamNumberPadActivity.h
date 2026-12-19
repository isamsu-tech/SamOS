#pragma once
#ifdef SAMOS_PRODUCT
#include <cstdint>
#include <string>

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// SamOS numeric keypad: type a whole number (e.g. Pomodoro minutes)
// instead of stepping +/-. Returns IntervalResult{value} on confirm,
// cancelled on Back. Values outside [minValue, maxValue] cannot be
// confirmed; the range is shown under the entry field.
class SamNumberPadActivity final : public Activity {
 public:
  SamNumberPadActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string title, int initialValue,
                       int minValue, int maxValue, std::string unitLabel);
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool preventAutoSleep() override { return true; }

 private:
  std::string title;
  std::string unitLabel;
  int minValue;
  int maxValue;
  int value = 0;        // digits typed so far; 0 = empty (initial shown greyed via placeholder)
  bool edited = false;  // first digit replaces the initial value
  int selectedKey = 10; // keypad focus: 0-8 digits 1-9, 9 clear, 10 digit 0, 11 backspace
  ButtonNavigator buttonNavigator;
  void pressKey(int key);
  void confirm();
  int shownValue() const;
};
#endif  // SAMOS_PRODUCT
