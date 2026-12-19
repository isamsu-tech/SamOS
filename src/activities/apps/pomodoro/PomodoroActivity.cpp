#ifdef SAMOS_PRODUCT
#include "PomodoroActivity.h"

#include <HalDisplay.h>
#include <HalGPIO.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "activities/util/SamNumberPadActivity.h"
#include "components/UITheme.h"
#include "sam/SamAudio.h"
#include "fontIds.h"

namespace {
constexpr int kMargin = 24;
int64_t nowMs() { return static_cast<int64_t>(millis()); }
bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}
}  // namespace

PomodoroActivity::PomodoroActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("Pomodoro", renderer, mappedInput) {}

void PomodoroActivity::applySettingsToConfig() {
  extra_pomo_config_t config = extra_pomo_default_config();
  config.focus_sec = static_cast<uint32_t>(SETTINGS.samPomoFocusMin) * 60;
  config.short_break_sec = static_cast<uint32_t>(SETTINGS.samPomoShortMin) * 60;
  config.long_break_sec = static_cast<uint32_t>(SETTINGS.samPomoLongMin) * 60;
  config.cycles_before_long = SETTINGS.samPomoCycles;
  config.total_cycles = SETTINGS.samPomoCycles;
  config.alert_mode = static_cast<extra_pomo_alert_mode_t>(SETTINGS.samPomoAlert);
  if (pomo) {
    extra_pomo_set_config(pomo, &config);
  } else {
    pomo = extra_pomo_create(&config, &PomodoroActivity::onPomoEvent, this);
  }
}

void PomodoroActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  selected = RowMain;
  pulsesLeft = 0;
  applySettingsToConfig();
  lastShownRemaining = UINT32_MAX;
  requestUpdate();
}

void PomodoroActivity::onExit() {
  if (pomo) {
    extra_pomo_destroy(pomo);
    pomo = nullptr;
  }
#if FREEINK_CAP_HAPTIC
  gpio.stopHapticFeedback();
#endif
  Activity::onExit();
}

bool PomodoroActivity::preventAutoSleep() {
  if (!pomo) return false;
  const extra_pomo_state_t state = extra_pomo_state(pomo);
  return state == EXTRA_POMO_FOCUS || state == EXTRA_POMO_SHORT_BREAK || state == EXTRA_POMO_LONG_BREAK;
}

void PomodoroActivity::onPomoEvent(void* user, extra_pomo_event_t event, extra_pomo_state_t phase,
                                   extra_pomo_vibrate_t vibrate, extra_pomo_sound_t sound,
                                   uint32_t completedCycles) {
  auto* self = static_cast<PomodoroActivity*>(user);
  (void)phase;
  (void)completedCycles;
  if (event == EXTRA_POMO_EVENT_PHASE_FINISHED || event == EXTRA_POMO_EVENT_ALL_DONE) {
    bool soundPlayed = false;
    if (sound != EXTRA_POMO_SOUND_NONE) {
      const sam::ToneKind tone = sound == EXTRA_POMO_SOUND_ALL_DONE    ? sam::ToneKind::AllDone
                                 : sound == EXTRA_POMO_SOUND_FOCUS_DONE ? sam::ToneKind::FocusDone
                                                                        : sam::ToneKind::BreakDone;
      soundPlayed = sam::SamAudio::instance().playTone(tone);
    }
    if (!soundPlayed && vibrate == EXTRA_POMO_VIBRATE_NONE && sound != EXTRA_POMO_SOUND_NONE) {
      // Sound was requested but could not play (e.g. recording): vibrate so
      // the alert is never silently dropped.
      vibrate = sound == EXTRA_POMO_SOUND_ALL_DONE    ? EXTRA_POMO_VIBRATE_ALL_DONE
                : sound == EXTRA_POMO_SOUND_FOCUS_DONE ? EXTRA_POMO_VIBRATE_FOCUS_DONE
                                                       : EXTRA_POMO_VIBRATE_BREAK_DONE;
    }
    self->startPattern(vibrate);
    self->requestUpdate();
  }
}

void PomodoroActivity::startPattern(extra_pomo_vibrate_t vibrate) {
  switch (vibrate) {
    case EXTRA_POMO_VIBRATE_FOCUS_DONE:
      pulsesLeft = 2;
      pulseMs = 400;
      break;
    case EXTRA_POMO_VIBRATE_BREAK_DONE:
      pulsesLeft = 3;
      pulseMs = 150;
      break;
    case EXTRA_POMO_VIBRATE_ALL_DONE:
      pulsesLeft = 3;
      pulseMs = 400;
      break;
    default:
      pulsesLeft = 0;
      return;
  }
  nextPulseAt = millis();
}

void PomodoroActivity::adjustRow(int row, int delta) {
  bool changed = true;
  switch (row) {
    case RowFocus:
      SETTINGS.samPomoFocusMin = static_cast<uint8_t>(std::clamp<int>(SETTINGS.samPomoFocusMin + delta * 5, 1, 180));
      break;
    case RowShort:
      SETTINGS.samPomoShortMin = static_cast<uint8_t>(std::clamp<int>(SETTINGS.samPomoShortMin + delta, 1, 90));
      break;
    case RowLong:
      SETTINGS.samPomoLongMin = static_cast<uint8_t>(std::clamp<int>(SETTINGS.samPomoLongMin + delta * 5, 1, 180));
      break;
    case RowCycles:
      SETTINGS.samPomoCycles = static_cast<uint8_t>(std::clamp<int>(SETTINGS.samPomoCycles + delta, 1, 12));
      break;
    case RowAlert:
      SETTINGS.samPomoAlert = static_cast<uint8_t>((SETTINGS.samPomoAlert + 3 + delta) % 3);
      break;
    default:
      changed = false;
      break;
  }
  if (changed) {
    SETTINGS.saveToFile();
    applySettingsToConfig();
    lastShownRemaining = UINT32_MAX;
    requestUpdate();
  }
}

void PomodoroActivity::openNumberPad(int row) {
  // Direct minute entry: focus/long 1-180, short break 1-90. The +/- step
  // persists through the same settings fields, so both paths stay in sync.
  const int initial = row == RowFocus ? SETTINGS.samPomoFocusMin
                      : row == RowShort ? SETTINGS.samPomoShortMin
                                        : SETTINGS.samPomoLongMin;
  const int maxValue = row == RowShort ? 90 : 180;
  const char* title = row == RowFocus ? tr(STR_SAM_POMO_FOCUS)
                      : row == RowShort ? tr(STR_SAM_POMO_SHORT_BREAK)
                                        : tr(STR_SAM_POMO_LONG_BREAK);
  startActivityForResultWith<SamNumberPadActivity>(
      [this, row](const ActivityResult& result) {
        if (result.isCancelled) return;
        const int value = std::get<IntervalResult>(result.data).value;
        if (row == RowFocus) {
          SETTINGS.samPomoFocusMin = static_cast<uint8_t>(value);
        } else if (row == RowShort) {
          SETTINGS.samPomoShortMin = static_cast<uint8_t>(value);
        } else {
          SETTINGS.samPomoLongMin = static_cast<uint8_t>(value);
        }
        SETTINGS.saveToFile();
        applySettingsToConfig();
        lastShownRemaining = UINT32_MAX;
        requestUpdate();
      },
      title, initial, 1, maxValue, tr(STR_SAM_ALARM_MINUTE_UNIT));
}

void PomodoroActivity::activateRow(int row) {
  if (!pomo) return;
  const extra_pomo_state_t state = extra_pomo_state(pomo);
  switch (row) {
    case RowMain:
      if (state == EXTRA_POMO_IDLE || state == EXTRA_POMO_DONE) {
        extra_pomo_start(pomo, nowMs());
      } else if (state == EXTRA_POMO_PAUSED) {
        extra_pomo_resume(pomo, nowMs());
      } else {
        extra_pomo_pause(pomo, nowMs());
      }
      break;
    case RowSkip:
      if (state != EXTRA_POMO_IDLE && state != EXTRA_POMO_DONE) extra_pomo_skip(pomo, nowMs());
      break;
    case RowReset:
      extra_pomo_reset(pomo);
      break;
    case RowFocus:
    case RowShort:
    case RowLong:
      openNumberPad(row);
      return;
    default:
      adjustRow(row, +1);
      return;
  }
  lastShownRemaining = UINT32_MAX;
  requestUpdate();
}

void PomodoroActivity::loop() {
  if (!pomo) return;
  extra_pomo_tick(pomo, nowMs());

  if (pulsesLeft > 0 && static_cast<long>(millis() - nextPulseAt) >= 0) {
#if FREEINK_CAP_HAPTIC
    gpio.pulseHaptic(pulseMs);
#endif
    pulsesLeft--;
    nextPulseAt = millis() + pulseMs + 250;
  }

  const uint32_t remaining = extra_pomo_remaining_sec(pomo, nowMs());
  const extra_pomo_state_t state = extra_pomo_state(pomo);
  if (remaining != lastShownRemaining || state != lastShownState) {
    lastShownRemaining = remaining;
    lastShownState = state;
    requestUpdate();
  }

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int rowsTop = metrics.topPadding + metrics.headerHeight + 250;
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    for (int row = 0; row < RowCount; ++row) {
      const Rect rect{kMargin, rowsTop + row * 52, renderer.getScreenWidth() - 2 * kMargin, 46};
      if (inRect(tapX, tapY, rect)) {
        selected = row;
        if (row >= RowFocus && row <= RowLong && tapX >= rect.x + rect.width / 3 &&
            tapX < rect.x + rect.width * 2 / 3) {
          // Middle of a minute row: type the value on the numeric keypad.
          openNumberPad(row);
        } else if (row >= RowFocus) {
          // Left half decreases, right half increases.
          adjustRow(row, tapX < renderer.getScreenWidth() / 2 ? -1 : +1);
        } else {
          activateRow(row);
        }
        return;
      }
    }
  }

  buttonNavigator.onNext([this] {
    selected = ButtonNavigator::nextIndex(selected, RowCount);
    requestUpdate();
  });
  buttonNavigator.onPrevious([this] {
    selected = ButtonNavigator::previousIndex(selected, RowCount);
    requestUpdate();
  });
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) adjustRow(selected, -1);
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) adjustRow(selected, +1);
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateRow(selected);
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    activityManager.goToApps();
  }
}

const char* PomodoroActivity::phaseLabel() const {
  if (!pomo) return "";
  switch (extra_pomo_current_phase(pomo)) {
    case EXTRA_POMO_FOCUS:
      return tr(STR_SAM_POMO_FOCUS);
    case EXTRA_POMO_SHORT_BREAK:
      return tr(STR_SAM_POMO_SHORT_BREAK);
    case EXTRA_POMO_LONG_BREAK:
      return tr(STR_SAM_POMO_LONG_BREAK);
    case EXTRA_POMO_DONE:
      return tr(STR_DONE);
    default:
      return tr(STR_SAM_POMODORO);
  }
}

void PomodoroActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_POMODORO));

  const extra_pomo_state_t state = pomo ? extra_pomo_state(pomo) : EXTRA_POMO_IDLE;
  const uint32_t remaining = pomo ? extra_pomo_remaining_sec(pomo, nowMs()) : SETTINGS.samPomoFocusMin * 60u;
  int y = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  renderer.drawCenteredText(UI_12_FONT_ID, y, phaseLabel(), true);
  y += renderer.getLineHeight(UI_12_FONT_ID) + 8;
  char timeText[16];
  snprintf(timeText, sizeof(timeText), "%02u:%02u", static_cast<unsigned>(remaining / 60),
           static_cast<unsigned>(remaining % 60));
  renderer.drawCenteredText(NOTOSANS_18_FONT_ID, y, timeText, true);
  y += renderer.getLineHeight(NOTOSANS_18_FONT_ID) + 8;
  char cycleText[64];
  const uint32_t completed = pomo ? extra_pomo_completed_cycles(pomo) : 0;
  snprintf(cycleText, sizeof(cycleText), tr(STR_SAM_POMO_CYCLE),
           static_cast<unsigned>(std::min<uint32_t>(completed + 1, SETTINGS.samPomoCycles)),
           static_cast<unsigned>(SETTINGS.samPomoCycles));
  renderer.drawCenteredText(SMALL_FONT_ID, y, cycleText, true);
  y += renderer.getLineHeight(SMALL_FONT_ID) + 10;
  // Progress bar for the current phase.
  const extra_pomo_config_t config = pomo ? extra_pomo_get_config(pomo) : extra_pomo_default_config();
  const uint32_t phaseTotal = extra_pomo_current_phase(pomo) == EXTRA_POMO_SHORT_BREAK   ? config.short_break_sec
                              : extra_pomo_current_phase(pomo) == EXTRA_POMO_LONG_BREAK ? config.long_break_sec
                                                                                         : config.focus_sec;
  const Rect bar{kMargin, y, sw - 2 * kMargin, 12};
  renderer.drawRoundedRect(bar.x, bar.y, bar.width, bar.height, 2, 6, true);
  if (phaseTotal > 0 && remaining < phaseTotal) {
    const int filled = static_cast<int>((phaseTotal - remaining) * static_cast<uint32_t>(bar.width - 4) / phaseTotal);
    if (filled > 0) renderer.fillRect(bar.x + 2, bar.y + 2, filled, bar.height - 4, true);
  }

  const int rowsTop = metrics.topPadding + metrics.headerHeight + 250;
  const char* mainLabel = state == EXTRA_POMO_IDLE || state == EXTRA_POMO_DONE ? tr(STR_SAM_POMO_START)
                          : state == EXTRA_POMO_PAUSED                         ? tr(STR_SAM_POMO_RESUME)
                                                                               : tr(STR_SAM_POMO_PAUSE);
  char focusValue[48], shortValue[48], longValue[48], cyclesValue[48];
  snprintf(focusValue, sizeof(focusValue), tr(STR_SAM_POMO_MINUTES), static_cast<unsigned>(SETTINGS.samPomoFocusMin));
  snprintf(shortValue, sizeof(shortValue), tr(STR_SAM_POMO_MINUTES), static_cast<unsigned>(SETTINGS.samPomoShortMin));
  snprintf(longValue, sizeof(longValue), tr(STR_SAM_POMO_MINUTES), static_cast<unsigned>(SETTINGS.samPomoLongMin));
  snprintf(cyclesValue, sizeof(cyclesValue), tr(STR_SAM_POMO_CYCLES), static_cast<unsigned>(SETTINGS.samPomoCycles));
  const char* alertValue = SETTINGS.samPomoAlert == 1 ? tr(STR_SAM_POMO_ALERT_SOUND)
                           : SETTINGS.samPomoAlert == 2 ? tr(STR_SAM_POMO_ALERT_BOTH)
                                                        : tr(STR_SAM_POMO_ALERT_VIBRATE);
  struct RowText {
    const char* label;
    const char* value;
  };
  const RowText rows[RowCount] = {
      {mainLabel, ""},
      {tr(STR_SAM_POMO_SKIP), ""},
      {tr(STR_SAM_POMO_RESET), ""},
      {tr(STR_SAM_POMO_FOCUS), focusValue},
      {tr(STR_SAM_POMO_SHORT_BREAK), shortValue},
      {tr(STR_SAM_POMO_LONG_BREAK), longValue},
      {tr(STR_SAM_POMO_CYCLES_LABEL), cyclesValue},
      {tr(STR_SAM_POMO_ALERT), alertValue},
  };
  for (int row = 0; row < RowCount; ++row) {
    const Rect rect{kMargin, rowsTop + row * 52, sw - 2 * kMargin, 46};
    const bool isSelected = row == selected;
    if (isSelected) {
      renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
    } else {
      renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 10, true);
    }
    const bool black = !isSelected;
    const char* label = rows[row].label;
    renderer.drawText(UI_10_FONT_ID, rect.x + 18, rect.y + 12, label, black);
    if (rows[row].value[0]) {
      const int valueWidth = renderer.getTextWidth(UI_10_FONT_ID, rows[row].value);
      renderer.drawText(UI_10_FONT_ID, rect.x + rect.width - 18 - valueWidth, rect.y + 12, rows[row].value, black);
    }
  }
  // Input hint sits above the rows; below them is the button-hints band.
  renderer.drawCenteredText(SMALL_FONT_ID, rowsTop - renderer.getLineHeight(SMALL_FONT_ID) - 10,
                            tr(STR_SAM_POMO_INPUT_HINT), true);
  if (SETTINGS.samPomoAlert != 0) {
    renderer.drawCenteredText(SMALL_FONT_ID, rowsTop + RowCount * 52 + 8, tr(STR_SAM_POMO_SOUND_HINT), true);
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
