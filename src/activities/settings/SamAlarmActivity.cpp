#ifdef SAMOS_PRODUCT
#include "SamAlarmActivity.h"

#include <HalClock.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>
#include <ctime>

#include "CrossPointSettings.h"
#include "activities/util/SamNumberPadActivity.h"
#include "components/SamClockDigits.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "sam/SamAlarm.h"
#include "sam/SamAudio.h"

namespace {
constexpr int kMargin = 24;
constexpr int kStepperRowHeight = 88;
constexpr int kStepperTouchWidth = 150;
constexpr int kOptionRowHeight = 64;
constexpr int kDigitScale = 90;  // "HH:MM" is 356 px wide, cap height 100 px on the 480-wide panel
// Long-press repeat: first repeat after 500 ms, then every 250 ms; the minute
// field accelerates to steps of 5 once the hold passes 1.8 s. Redraws while
// holding are throttled to one per 300 ms, with a final frame on release.
constexpr unsigned long kRepeatDelayMs = 500;
constexpr unsigned long kRepeatIntervalMs = 250;
constexpr unsigned long kMinuteFastAfterMs = 1800;
constexpr unsigned long kHoldRenderThrottleMs = 300;

bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}
const char* alertLabel() {
  return SETTINGS.samAlarmAlert == 1   ? tr(STR_SAM_POMO_ALERT_SOUND)
         : SETTINGS.samAlarmAlert == 2 ? tr(STR_SAM_POMO_ALERT_BOTH)
                                       : tr(STR_SAM_POMO_ALERT_VIBRATE);
}

// Single geometry source for drawing and hit-testing. Everything below the
// header is derived from the theme metrics (INX header is 66 px, the other
// themes are taller), and the spare vertical space is spread over the gaps
// so the block fills the panel instead of bunching under the title.
struct Layout {
  int statusY = 0;
  Rect plusHour{};
  Rect plusMinute{};
  Rect minusHour{};
  Rect minusMinute{};
  Rect hourField{};
  Rect minuteField{};
  int digitsX = 0;
  int digitsY = 0;
  Rect enabledRow{};
  Rect alertRow{};
  int hintY = 0;
};

Layout makeLayout(const GfxRenderer& renderer) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  const int headerBottom = metrics.topPadding + metrics.headerHeight;
  const int statusLine = renderer.getLineHeight(UI_12_FONT_ID);
  const int hintLine = renderer.getLineHeight(SMALL_FONT_ID);
  const int capHeight = SamClockDigits::capHeightBw(kDigitScale);

  int statusGap = 16;
  int plusGap = 16;
  const int digitsGap = 14;  // plus row -> digits (field outline starts 8 px above the digits)
  const int minusGap = 14;   // digits -> minus row (outline ends 8 px below the digits)
  int switchGap = 18;
  const int alertGap = 10;
  int hintGap = 16;
  const int fixedHeight = statusGap + statusLine + plusGap + kStepperRowHeight + digitsGap + capHeight + minusGap +
                          kStepperRowHeight + switchGap + kOptionRowHeight + alertGap + kOptionRowHeight + hintGap +
                          hintLine;
  const int contentBottom = sh - metrics.buttonHintsHeight - 8;
  const int extra = std::max(0, contentBottom - headerBottom - fixedHeight);
  plusGap += extra * 35 / 100;
  switchGap += extra * 35 / 100;
  hintGap += extra - extra * 35 / 100 - extra * 35 / 100;

  Layout layout;
  const int digitsWidth = SamClockDigits::widthBw("00:00", kDigitScale);
  const int pairWidth = 2 * SamClockDigits::widthBw("0", kDigitScale);
  const int colonWidth = SamClockDigits::widthBw(":", kDigitScale);
  layout.digitsX = (sw - digitsWidth) / 2;
  const int hourCenter = layout.digitsX + pairWidth / 2;
  const int minuteCenter = layout.digitsX + pairWidth + colonWidth + pairWidth / 2;

  int y = headerBottom + statusGap;
  layout.statusY = y;
  y += statusLine + plusGap;
  layout.plusHour = Rect{hourCenter - kStepperTouchWidth / 2, y, kStepperTouchWidth, kStepperRowHeight};
  layout.plusMinute = Rect{minuteCenter - kStepperTouchWidth / 2, y, kStepperTouchWidth, kStepperRowHeight};
  y += kStepperRowHeight + digitsGap;
  layout.digitsY = y;
  constexpr int kFieldWidth = 176;
  layout.hourField = Rect{hourCenter - kFieldWidth / 2, y - 8, kFieldWidth, capHeight + 16};
  layout.minuteField = Rect{minuteCenter - kFieldWidth / 2, y - 8, kFieldWidth, capHeight + 16};
  y += capHeight + minusGap;
  layout.minusHour = Rect{hourCenter - kStepperTouchWidth / 2, y, kStepperTouchWidth, kStepperRowHeight};
  layout.minusMinute = Rect{minuteCenter - kStepperTouchWidth / 2, y, kStepperTouchWidth, kStepperRowHeight};
  y += kStepperRowHeight + switchGap;
  layout.enabledRow = Rect{kMargin, y, sw - 2 * kMargin, kOptionRowHeight};
  y += kOptionRowHeight + alertGap;
  layout.alertRow = Rect{kMargin, y, sw - 2 * kMargin, kOptionRowHeight};
  y += kOptionRowHeight + hintGap;
  layout.hintY = y;
  return layout;
}

// +/- drawn with filled bars so it never depends on a font glyph.
void drawStepper(const GfxRenderer& renderer, const Rect& rect, bool plus, bool pressed, bool) {
  // v3.30: hollow triangle only, no box; touch rect unchanged (large).
  const int cx = rect.x + rect.width / 2;
  const int cy = rect.y + rect.height / 2;
  const int w = pressed ? 26 : 22, h = pressed ? 20 : 17;
  if (plus) {
    renderer.drawLine(cx - w, cy + h, cx, cy - h, 4, true);
    renderer.drawLine(cx, cy - h, cx + w, cy + h, 4, true);
    renderer.drawLine(cx + w, cy + h, cx - w, cy + h, 4, true);
  } else {
    renderer.drawLine(cx - w, cy - h, cx, cy + h, 4, true);
    renderer.drawLine(cx, cy + h, cx + w, cy - h, 4, true);
    renderer.drawLine(cx + w, cy - h, cx - w, cy - h, 4, true);
  }
}

void drawOptionRow(const GfxRenderer& renderer, const Rect& rect, const char* label, const char* value,
                   bool selected) {
  if (selected) {
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 12, Color::Black);
  } else {
    renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 12, true);
  }
  const bool black = !selected;
  const int textY = rect.y + (rect.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2;
  renderer.drawText(UI_12_FONT_ID, rect.x + 20, textY, label, black);
  const int valueWidth = renderer.getTextWidth(UI_12_FONT_ID, value, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, rect.x + rect.width - 20 - valueWidth, textY, value, black, EpdFontFamily::BOLD);
}
}  // namespace

SamAlarmActivity::SamAlarmActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("SamAlarm", renderer, mappedInput) {}

void SamAlarmActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  selected = FocusHour;
  touchArmed = false;
  touchWasDown = false;
  consumeTap = false;
  stepperActive = false;
  stepperDirty = false;
  stepperRenderPending = false;
  requestUpdate();
}

void SamAlarmActivity::onExit() {
  flushStepperSave();
  Activity::onExit();
}

void SamAlarmActivity::onReturnFromPushedActivity() {
  // Back from the keypad (or the ring screen): never inherit its contact.
  flushStepperSave();
  stepperActive = false;
  stepperRenderPending = false;
  touchArmed = false;
  touchWasDown = false;
  consumeTap = false;
  requestUpdate();
}

void SamAlarmActivity::prepareForSleep() { flushStepperSave(); }

void SamAlarmActivity::flushStepperSave() {
  if (!stepperDirty) return;
  stepperDirty = false;
  SETTINGS.saveToFile();
}

void SamAlarmActivity::adjustFocus(const int focus, const int delta, const bool persist) {
  switch (focus) {
    case FocusHour:
      // Time edits never touch samAlarmEnabled: adjusting while off stays off.
      SETTINGS.samAlarmHour = static_cast<uint8_t>((SETTINGS.samAlarmHour + 24 + delta) % 24);
      break;
    case FocusMinute:
      SETTINGS.samAlarmMinute = static_cast<uint8_t>((SETTINGS.samAlarmMinute + 60 + delta) % 60);
      break;
    case FocusEnabled:
      SETTINGS.samAlarmEnabled = SETTINGS.samAlarmEnabled ? 0 : 1;
      break;
    case FocusAlert:
      SETTINGS.samAlarmAlert = static_cast<uint8_t>((SETTINGS.samAlarmAlert + 3 + delta) % 3);
      break;
    default:
      return;
  }
  if (persist) {
    SETTINGS.saveToFile();
    requestUpdate();
  }
}

void SamAlarmActivity::openNumberPad(const int focus) {
  const bool hour = focus == FocusHour;
  startActivityForResultWith<SamNumberPadActivity>(
      [this, hour](const ActivityResult& result) {
        if (result.isCancelled) return;
        const int value = std::get<IntervalResult>(result.data).value;
        if (hour) {
          SETTINGS.samAlarmHour = static_cast<uint8_t>(value);
        } else {
          SETTINGS.samAlarmMinute = static_cast<uint8_t>(value);
        }
        SETTINGS.saveToFile();
        requestUpdate();
      },
      I18N.get(hour ? StrId::STR_SAM_ALARM_HOUR : StrId::STR_SAM_ALARM_MINUTE),
      hour ? SETTINGS.samAlarmHour : SETTINGS.samAlarmMinute, 0, hour ? 23 : 59,
      I18N.get(hour ? StrId::STR_SAM_ALARM_HOUR_UNIT : StrId::STR_SAM_ALARM_MINUTE_UNIT));
}

void SamAlarmActivity::startStepper(const int focus, const int delta, const Rect& rect, const unsigned long now) {
  selected = focus;
  stepperActive = true;
  stepperFocus = focus;
  stepperDelta = delta;
  stepperRect = rect;
  stepperPressedAt = now;
  stepperNextRepeatAt = now + kRepeatDelayMs;
  stepperLastRenderAt = now;
  stepperRenderPending = false;
  consumeTap = true;  // the release tap must not step again
  adjustFocus(focus, delta, /*persist=*/false);
  stepperDirty = true;
  requestUpdate();
}

void SamAlarmActivity::finishStepper(const unsigned long now) {
  stepperActive = false;
  stepperRenderPending = false;
  stepperLastRenderAt = now;
  flushStepperSave();  // one SD write for the whole hold
  requestUpdate();     // final frame, regardless of the hold throttle
}

void SamAlarmActivity::loop() {
  const Layout layout = makeLayout(renderer);
  const unsigned long now = millis();
  int touchX = 0;
  int touchY = 0;
  const bool held = mappedInput.isScreenTouchHeld(touchX, touchY);
  bool contactJustEnded = false;

  if (held && !touchWasDown) {
    touchWasDown = true;
    if (!touchArmed) {
      consumeTap = true;  // contact inherited from the previous screen
    } else if (inRect(touchX, touchY, layout.plusHour)) {
      startStepper(FocusHour, +1, layout.plusHour, now);
    } else if (inRect(touchX, touchY, layout.plusMinute)) {
      startStepper(FocusMinute, +1, layout.plusMinute, now);
    } else if (inRect(touchX, touchY, layout.minusHour)) {
      startStepper(FocusHour, -1, layout.minusHour, now);
    } else if (inRect(touchX, touchY, layout.minusMinute)) {
      startStepper(FocusMinute, -1, layout.minusMinute, now);
    }
  } else if (held && stepperActive) {
    if (!inRect(touchX, touchY, stepperRect)) {
      finishStepper(now);  // slid off the button: stop, save once, stay consumed until release
    } else {
      bool stepped = false;
      int repeats = 0;
      while (static_cast<long>(now - stepperNextRepeatAt) >= 0 && repeats < 4) {
        const bool fast = stepperFocus == FocusMinute && stepperNextRepeatAt - stepperPressedAt > kMinuteFastAfterMs;
        adjustFocus(stepperFocus, stepperDelta * (fast ? 5 : 1), /*persist=*/false);
        stepperDirty = true;
        stepped = true;
        ++repeats;
        stepperNextRepeatAt += kRepeatIntervalMs;
      }
      // A stalled loop must not turn into a burst of catch-up steps.
      if (static_cast<long>(now - stepperNextRepeatAt) >= 0) stepperNextRepeatAt = now + kRepeatIntervalMs;
      if (stepped || stepperRenderPending) {
        if (now - stepperLastRenderAt >= kHoldRenderThrottleMs) {
          stepperLastRenderAt = now;
          stepperRenderPending = false;
          requestUpdate();
        } else if (stepped) {
          stepperRenderPending = true;
        }
      }
    }
  } else if (!held) {
    touchArmed = true;
    if (touchWasDown) {
      touchWasDown = false;
      contactJustEnded = true;
      if (stepperActive) finishStepper(now);
    }
  }
  if (held && consumeTap) return;  // stepper hold (or inherited contact) owns this contact

  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (consumeTap) {
      consumeTap = false;  // release of a stepper press: already stepped on press
      return;
    }
    if (inRect(tapX, tapY, layout.hourField)) {
      selected = FocusHour;
      openNumberPad(FocusHour);
    } else if (inRect(tapX, tapY, layout.minuteField)) {
      selected = FocusMinute;
      openNumberPad(FocusMinute);
    } else if (inRect(tapX, tapY, layout.plusHour)) {
      selected = FocusHour;  // tap too short to be seen held: single step
      adjustFocus(FocusHour, +1);
    } else if (inRect(tapX, tapY, layout.plusMinute)) {
      selected = FocusMinute;
      adjustFocus(FocusMinute, +1);
    } else if (inRect(tapX, tapY, layout.minusHour)) {
      selected = FocusHour;
      adjustFocus(FocusHour, -1);
    } else if (inRect(tapX, tapY, layout.minusMinute)) {
      selected = FocusMinute;
      adjustFocus(FocusMinute, -1);
    } else if (inRect(tapX, tapY, layout.enabledRow)) {
      selected = FocusEnabled;
      adjustFocus(FocusEnabled, +1);
    } else if (inRect(tapX, tapY, layout.alertRow)) {
      selected = FocusAlert;
      adjustFocus(FocusAlert, tapX < layout.alertRow.x + layout.alertRow.width / 2 ? -1 : +1);
    }
    return;
  }
  if (contactJustEnded) consumeTap = false;  // long hold released without a tap event: don't swallow the next tap

  buttonNavigator.onNext([this] {
    selected = ButtonNavigator::nextIndex(selected, FocusCount);
    requestUpdate();
  });
  buttonNavigator.onPrevious([this] {
    selected = ButtonNavigator::previousIndex(selected, FocusCount);
    requestUpdate();
  });
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    adjustFocus(selected, -1);
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    adjustFocus(selected, +1);
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (selected == FocusHour || selected == FocusMinute) {
      openNumberPad(selected);
    } else {
      adjustFocus(selected, +1);
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    finish();
  }
}

void SamAlarmActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_ALARM));

  const Layout layout = makeLayout(renderer);
  renderer.drawCenteredText(UI_12_FONT_ID, layout.statusY,
                            SETTINGS.samAlarmEnabled ? tr(STR_SAM_ALARM_STATUS_ON) : tr(STR_SAM_ALARM_STATUS_OFF),
                            true, EpdFontFamily::BOLD);

  const auto stepperPressed = [this](const Rect& rect) {
    return stepperActive && stepperRect.x == rect.x && stepperRect.y == rect.y;
  };
  drawStepper(renderer, layout.plusHour, true, stepperPressed(layout.plusHour), selected == FocusHour);
  drawStepper(renderer, layout.plusMinute, true, stepperPressed(layout.plusMinute), selected == FocusMinute);
  drawStepper(renderer, layout.minusHour, false, stepperPressed(layout.minusHour), selected == FocusHour);
  drawStepper(renderer, layout.minusMinute, false, stepperPressed(layout.minusMinute), selected == FocusMinute);

  // Big digits are always black; the on/off state lives in the status line
  // (drawing them white while off made them invisible on the white screen).
  char timeText[16];
  snprintf(timeText, sizeof(timeText), "%02u:%02u", static_cast<unsigned>(SETTINGS.samAlarmHour),
           static_cast<unsigned>(SETTINGS.samAlarmMinute));
  SamClockDigits::drawBw(renderer, layout.digitsX, layout.digitsY, timeText, kDigitScale);
  // v3.30: no selected-field box around hour/minute.

  drawOptionRow(renderer, layout.enabledRow, tr(STR_SAM_ALARM_ENABLED),
                SETTINGS.samAlarmEnabled ? tr(STR_SAM_ON) : tr(STR_SAM_OFF), selected == FocusEnabled);
  drawOptionRow(renderer, layout.alertRow, tr(STR_SAM_ALARM_ALERT), alertLabel(), selected == FocusAlert);

  renderer.drawCenteredText(SMALL_FONT_ID, layout.hintY, tr(STR_SAM_ALARM_INPUT_HINT), true);
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

// --- Ringing ---------------------------------------------------------------

SamAlarmRingActivity::SamAlarmRingActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("SamAlarmRing", renderer, mappedInput) {}

void SamAlarmRingActivity::onEnter() {
  Activity::onEnter();
#if CROSSPOINT_EMULATED == 0
  // v3.49: Standby sleeps the CST816S touch for its light-sleep slices
  // and stays in the stack under this ring, so its onExit touch wake
  // never runs for the alarm. Wake touch here (RST pulse; no-op when
  // it never slept) or the ring's tap-to-stop would be dead. Standby
  // re-sleeps it on the next slice after the ring pops.
  gpio.wakeTouchFromStandby();
#endif
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  sam::alarmRingStarted();
  startedAt = millis();
  nextPulseAt = startedAt;
  nextToneAt = startedAt;
  stopArmed = false;
  requestUpdate();
}

void SamAlarmRingActivity::onExit() {
#if FREEINK_CAP_HAPTIC
  gpio.stopHapticFeedback();
#endif
  sam::alarmRingStopped();
  Activity::onExit();
}

void SamAlarmRingActivity::stop() {
  LOG_INF("SAMOS", "alarm stopped");
  finish();
}

void SamAlarmRingActivity::loop() {
  const unsigned long now = millis();
  if (now - startedAt >= kAutoStopMs) {
    LOG_INF("SAMOS", "alarm auto-stop");
    stop();
    return;
  }
  // The push happens mid-frame from ActivityManager::loop(); only accept a
  // stop input after one quiet pass so a key held at fire time (or the tap
  // that was already in flight) does not silence the alarm instantly.
  const bool anyKey = mappedInput.wasReleased(MappedInputManager::Button::Confirm) ||
                      mappedInput.wasReleased(MappedInputManager::Button::Back) ||
                      mappedInput.wasReleased(MappedInputManager::Button::Left) ||
                      mappedInput.wasReleased(MappedInputManager::Button::Right) ||
                      mappedInput.wasReleased(MappedInputManager::Button::Up) ||
                      mappedInput.wasReleased(MappedInputManager::Button::Down);
  int tapX = 0;
  int tapY = 0;
  const bool tapped = mappedInput.wasScreenTapped(tapX, tapY);
  if (stopArmed && (anyKey || tapped)) {
    stop();
    return;
  }
  stopArmed = true;

  const bool vibrate = SETTINGS.samAlarmAlert != 1;
  const bool sound = SETTINGS.samAlarmAlert != 0;
  if (vibrate && static_cast<long>(now - nextPulseAt) >= 0) {
#if FREEINK_CAP_HAPTIC
    gpio.pulseHaptic(450);
#endif
    nextPulseAt = now + 900;
  }
  if (sound && static_cast<long>(now - nextToneAt) >= 0) {
    // Reuse the Pomodoro all-done tone; it preempts music and resumes it
    // after. If it cannot play (recording), fall back to vibration so the
    // alarm is never silent.
    if (!sam::SamAudio::instance().playTone(sam::ToneKind::AllDone) && !vibrate) {
#if FREEINK_CAP_HAPTIC
      gpio.pulseHaptic(450);
#endif
    }
    nextToneAt = now + 4000;
  }
}

void SamAlarmRingActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  char timeText[16];
  std::tm local{};
  if (halClock.localTime(local)) {
    snprintf(timeText, sizeof(timeText), "%02d:%02d", local.tm_hour, local.tm_min);
  } else {
    snprintf(timeText, sizeof(timeText), "%02u:%02u", static_cast<unsigned>(SETTINGS.samAlarmHour),
             static_cast<unsigned>(SETTINGS.samAlarmMinute));
  }
  int y = sh / 4;
  renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_SAM_ALARM_RINGING), true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(UI_12_FONT_ID) + 24;
  renderer.drawCenteredText(NOTOSANS_18_FONT_ID, y, timeText, true, EpdFontFamily::BOLD);
  y += renderer.getLineHeight(NOTOSANS_18_FONT_ID) + 32;
  const Rect stopRect{kMargin, y, sw - 2 * kMargin, 64};
  renderer.fillRoundedRect(stopRect.x, stopRect.y, stopRect.width, stopRect.height, stopRect.height / 2,
                           Color::Black);
  const char* stopLabel = tr(STR_SAM_ALARM_STOP);
  const int tw = renderer.getTextWidth(UI_12_FONT_ID, stopLabel, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, stopRect.x + (stopRect.width - tw) / 2,
                    stopRect.y + (stopRect.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, stopLabel, false,
                    EpdFontFamily::BOLD);
  renderer.drawCenteredText(SMALL_FONT_ID, stopRect.y + stopRect.height + 20, tr(STR_SAM_ALARM_STOP_HINT), true);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
