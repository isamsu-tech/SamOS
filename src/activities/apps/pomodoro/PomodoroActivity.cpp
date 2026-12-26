#ifdef SAMOS_PRODUCT
#include "PomodoroActivity.h"

#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>

#include "CrossPointSettings.h"
#include "activities/util/SamNumberPadActivity.h"
#include "components/SamClockDigits.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "sam/SamAudio.h"

namespace {
constexpr int kMargin = 24;
constexpr const char* kTodayPath = "/samos/pomodoro_today.txt";
// zh-TW only labels (system language is Traditional Chinese only).
constexpr const char* kBreakLabel = "休息";
constexpr const char* kTodayDoneLabel = "今日完成";
constexpr const char* kResetLabel = "重設";
// No generated StrId for the cycles label/unit (STR_SAM_POMO_CYCLES is
// the "%u 輪" format), so these follow the hardcoded zh-TW labels above.
constexpr const char* kCyclesLabel = "循環輪數";
constexpr const char* kCyclesUnit = "輪";

int64_t nowMs() { return static_cast<int64_t>(millis()); }
bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}
bool inCircle(int x, int y, const Rect& rect) {
  const int cx = rect.x + rect.width / 2;
  const int cy = rect.y + rect.height / 2;
  const int r = rect.width / 2;
  const int dx = x - cx;
  const int dy = y - cy;
  return dx * dx + dy * dy <= r * r;
}
uint32_t dateKeyNow() {
  const time_t now = time(nullptr);
  if (now < 1577836800) return 0;  // clock not set yet (before 2020)
  struct tm local {};
  localtime_r(&now, &local);
  return static_cast<uint32_t>((local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday);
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
  selected = ItemMain;
  pulsesLeft = 0;
  applySettingsToConfig();
  loadToday();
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

bool PomodoroActivity::isIdleLike() const {
  if (!pomo) return true;
  const extra_pomo_state_t state = extra_pomo_state(pomo);
  return state == EXTRA_POMO_IDLE || state == EXTRA_POMO_DONE;
}

bool PomodoroActivity::breakSelected() const {
  if (!pomo) return false;
  const extra_pomo_state_t phase = extra_pomo_current_phase(pomo);
  return phase == EXTRA_POMO_SHORT_BREAK || phase == EXTRA_POMO_LONG_BREAK;
}

uint32_t PomodoroActivity::phaseTotalSec() const {
  const extra_pomo_config_t config = pomo ? extra_pomo_get_config(pomo) : extra_pomo_default_config();
  const extra_pomo_state_t phase = pomo ? extra_pomo_current_phase(pomo) : EXTRA_POMO_FOCUS;
  if (phase == EXTRA_POMO_SHORT_BREAK) return config.short_break_sec;
  if (phase == EXTRA_POMO_LONG_BREAK) return config.long_break_sec;
  return config.focus_sec;
}

PomodoroActivity::Layout PomodoroActivity::layout() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  const int headerBottom = metrics.topPadding + metrics.headerHeight;
  Layout l{};
  const int tabW = (sw - 2 * kMargin) / 2;
  l.tabFocus = Rect{kMargin, headerBottom + 14, tabW, 54};
  l.tabBreak = Rect{kMargin + tabW, headerBottom + 14, sw - 2 * kMargin - tabW, 54};

  const int btnCy = sh - metrics.buttonHintsHeight - 96;
  const int mainD = isIdleLike() ? 116 : 104;
  if (isIdleLike()) {
    l.main = Rect{sw / 2 - mainD / 2, btnCy - mainD / 2, mainD, mainD};
    l.minus = Rect{kMargin + 18, btnCy - 44, 60, 88};
    l.plus = Rect{sw - kMargin - 18 - 60, btnCy - 44, 60, 88};
    l.reset = Rect{0, 0, 0, 0};
  } else {
    l.reset = Rect{sw * 30 / 100 - mainD / 2, btnCy - mainD / 2, mainD, mainD};
    l.main = Rect{sw * 70 / 100 - mainD / 2, btnCy - mainD / 2, mainD, mainD};
    l.minus = Rect{0, 0, 0, 0};
    l.plus = Rect{0, 0, 0, 0};
  }

  const int stripY = btnCy - 58 - 70;
  const int stripW = (sw - 2 * kMargin - 20) / 3;
  l.longBreak = Rect{kMargin, stripY, stripW, 46};
  l.cycles = Rect{kMargin + stripW + 10, stripY, stripW, 46};
  l.alert = Rect{kMargin + 2 * (stripW + 10), stripY, sw - 2 * kMargin - 2 * (stripW + 10), 46};

  const int circleTop = l.tabFocus.y + l.tabFocus.height + 16;
  const int circleBottom = stripY - 16;
  l.circleCx = sw / 2;
  l.circleCy = (circleTop + circleBottom) / 2;
  l.circleR = std::min(sw / 2 - 44, (circleBottom - circleTop) / 2);
  return l;
}

void PomodoroActivity::loadToday() {
  todayKey = dateKeyNow();
  todayDone = 0;
  HalFile file;
  if (!Storage.openFileForRead("POMO", kTodayPath, file)) return;
  char buf[32] = {};
  const int read = file.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
  if (read <= 0) return;
  unsigned key = 0;
  unsigned count = 0;
  if (sscanf(buf, "%u %u", &key, &count) == 2 && key == todayKey) {
    todayDone = count;
  }
}

void PomodoroActivity::saveToday() {
  if (!Storage.exists("/samos") && !Storage.mkdir("/samos")) return;
  HalFile file;
  if (!Storage.openFileForWrite("POMO", kTodayPath, file)) return;
  char buf[32];
  const int len = snprintf(buf, sizeof(buf), "%u %u\n", static_cast<unsigned>(todayKey),
                           static_cast<unsigned>(todayDone));
  if (len > 0) file.write(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(len));
  file.flush();
}

void PomodoroActivity::rollTodayIfNeeded() {
  const uint32_t key = dateKeyNow();
  if (key != 0 && key != todayKey) {
    todayKey = key;
    todayDone = 0;
  }
}

void PomodoroActivity::onPomoEvent(void* user, extra_pomo_event_t event, extra_pomo_state_t phase,
                                   extra_pomo_vibrate_t vibrate, extra_pomo_sound_t sound,
                                   uint32_t completedCycles) {
  auto* self = static_cast<PomodoroActivity*>(user);
  (void)completedCycles;
  if (event == EXTRA_POMO_EVENT_PHASE_FINISHED || event == EXTRA_POMO_EVENT_ALL_DONE) {
    if (phase == EXTRA_POMO_FOCUS) {
      // A focus phase ran to completion (manual skip/switch never lands
      // here): count it towards today and persist immediately.
      self->rollTodayIfNeeded();
      self->todayDone++;
      self->saveToday();
    }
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

void PomodoroActivity::switchTab(bool toBreak) {
  if (!pomo || toBreak == breakSelected()) return;
  const extra_pomo_state_t state = extra_pomo_state(pomo);
  if (state == EXTRA_POMO_FOCUS || state == EXTRA_POMO_SHORT_BREAK || state == EXTRA_POMO_LONG_BREAK) {
    return;  // running: tabs show the live phase, switching waits for pause/reset
  }
  if (state == EXTRA_POMO_PAUSED) extra_pomo_reset(pomo);
  extra_pomo_set_idle_phase(pomo, toBreak ? EXTRA_POMO_SHORT_BREAK : EXTRA_POMO_FOCUS);
  lastShownRemaining = UINT32_MAX;
  requestUpdate();
}

void PomodoroActivity::adjustMinutes(int delta) {
  if (!isIdleLike()) return;
  if (breakSelected()) {
    SETTINGS.samPomoShortMin = static_cast<uint8_t>(
        std::clamp<int>(SETTINGS.samPomoShortMin + delta, EXTRA_POMO_SHORT_MINUTES_MIN, EXTRA_POMO_SHORT_MINUTES_MAX));
  } else {
    SETTINGS.samPomoFocusMin = static_cast<uint8_t>(std::clamp<int>(SETTINGS.samPomoFocusMin + delta * 5,
                                                                     EXTRA_POMO_FOCUS_MINUTES_MIN,
                                                                     EXTRA_POMO_FOCUS_MINUTES_MAX));
  }
  SETTINGS.saveToFile();
  applySettingsToConfig();
  lastShownRemaining = UINT32_MAX;
  requestUpdate();
}

void PomodoroActivity::openNumberPad(NumberField field) {
  // Tap the time: type the current tab's minutes directly (focus 1-180,
  // break 1-90). Only while idle, so a running phase is never retimed
  // under the user's feet. Tap the long-break (1-180) or cycles (1-12)
  // strip cell: type that value instead; like the previous tap-to-step,
  // this stays available while running because set_config never retimes
  // the phase in progress, it applies from the next phase.
  const bool isBreak = breakSelected();
  if (field == NumberField::PhaseMinutes && !isIdleLike()) return;
  const char* title = nullptr;
  const char* unit = tr(STR_SAM_ALARM_MINUTE_UNIT);
  int initial = 0;
  int minValue = 1;
  int maxValue = 1;
  switch (field) {
    case NumberField::PhaseMinutes:
      title = isBreak ? tr(STR_SAM_POMO_SHORT_BREAK) : tr(STR_SAM_POMO_FOCUS);
      initial = isBreak ? SETTINGS.samPomoShortMin : SETTINGS.samPomoFocusMin;
      minValue = isBreak ? EXTRA_POMO_SHORT_MINUTES_MIN : EXTRA_POMO_FOCUS_MINUTES_MIN;
      maxValue = isBreak ? EXTRA_POMO_SHORT_MINUTES_MAX : EXTRA_POMO_FOCUS_MINUTES_MAX;
      break;
    case NumberField::LongBreakMinutes:
      title = tr(STR_SAM_POMO_LONG_BREAK);
      initial = SETTINGS.samPomoLongMin;
      minValue = EXTRA_POMO_LONG_MINUTES_MIN;
      maxValue = EXTRA_POMO_LONG_MINUTES_MAX;
      break;
    case NumberField::Cycles:
      title = kCyclesLabel;
      unit = kCyclesUnit;
      initial = SETTINGS.samPomoCycles;
      minValue = EXTRA_POMO_CYCLES_MIN;
      maxValue = EXTRA_POMO_CYCLES_MAX;
      break;
  }
  startActivityForResultWith<SamNumberPadActivity>(
      [this, field, isBreak, minValue, maxValue](const ActivityResult& result) {
        if (result.isCancelled) return;
        // The pad already enforces the range; clamp again so the stored
        // value can never leave the state machine's accepted range.
        const int value =
            std::clamp(static_cast<int>(std::get<IntervalResult>(result.data).value), minValue, maxValue);
        switch (field) {
          case NumberField::PhaseMinutes:
            if (isBreak) {
              SETTINGS.samPomoShortMin = static_cast<uint8_t>(value);
            } else {
              SETTINGS.samPomoFocusMin = static_cast<uint8_t>(value);
            }
            break;
          case NumberField::LongBreakMinutes:
            SETTINGS.samPomoLongMin = static_cast<uint8_t>(value);
            break;
          case NumberField::Cycles:
            SETTINGS.samPomoCycles = static_cast<uint8_t>(value);
            break;
        }
        SETTINGS.saveToFile();
        applySettingsToConfig();
        lastShownRemaining = UINT32_MAX;
        requestUpdate();
      },
      title, initial, minValue, maxValue, unit);
}

void PomodoroActivity::adjustItem(int item, int delta) {
  bool changed = true;
  switch (item) {
    case ItemTabFocus:
    case ItemTabBreak:
      switchTab(delta > 0);
      return;
    case ItemTime:
    case ItemMinus:
    case ItemPlusOrReset:
      if (isIdleLike()) adjustMinutes(delta);
      return;
    case ItemLongBreak:
      SETTINGS.samPomoLongMin = static_cast<uint8_t>(
          std::clamp<int>(SETTINGS.samPomoLongMin + delta * 5, EXTRA_POMO_LONG_MINUTES_MIN, EXTRA_POMO_LONG_MINUTES_MAX));
      break;
    case ItemCycles:
      SETTINGS.samPomoCycles =
          static_cast<uint8_t>(std::clamp<int>(SETTINGS.samPomoCycles + delta, EXTRA_POMO_CYCLES_MIN, EXTRA_POMO_CYCLES_MAX));
      break;
    case ItemAlert:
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

void PomodoroActivity::activateItem(int item) {
  if (!pomo) return;
  const extra_pomo_state_t state = extra_pomo_state(pomo);
  switch (item) {
    case ItemTabFocus:
      switchTab(false);
      return;
    case ItemTabBreak:
      switchTab(true);
      return;
    case ItemTime:
      openNumberPad(NumberField::PhaseMinutes);
      return;
    case ItemMinus:
      adjustMinutes(-1);
      return;
    case ItemPlusOrReset:
      if (isIdleLike()) {
        adjustMinutes(+1);
      } else {
        extra_pomo_reset(pomo);
        lastShownRemaining = UINT32_MAX;
        requestUpdate();
      }
      return;
    case ItemMain:
      if (state == EXTRA_POMO_IDLE || state == EXTRA_POMO_DONE) {
        extra_pomo_start(pomo, nowMs());
      } else if (state == EXTRA_POMO_PAUSED) {
        extra_pomo_resume(pomo, nowMs());
      } else {
        extra_pomo_pause(pomo, nowMs());
      }
      break;
    case ItemLongBreak:
      openNumberPad(NumberField::LongBreakMinutes);
      return;
    case ItemCycles:
      openNumberPad(NumberField::Cycles);
      return;
    case ItemAlert:
      adjustItem(item, +1);
      return;
    default:
      return;
  }
  lastShownRemaining = UINT32_MAX;
  requestUpdate();
}

void PomodoroActivity::loop() {
  if (!pomo) return;
  extra_pomo_tick(pomo, nowMs());
  rollTodayIfNeeded();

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
    // The -/+ pills and the reset circle swap places with the state;
    // keep the navigator selection on a control that exists.
    if (!isIdleLike() && selected == ItemMinus) selected = ItemPlusOrReset;
    requestUpdate();
  }

  const Layout l = layout();
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    const struct {
      int item;
      Rect rect;
      bool circle;
    } targets[] = {
        {ItemTabFocus, l.tabFocus, false}, {ItemTabBreak, l.tabBreak, false},
        {ItemMinus, l.minus, false},       {ItemMain, l.main, true},
        {ItemPlusOrReset, isIdleLike() ? l.plus : l.reset, !isIdleLike()},
        {ItemLongBreak, l.longBreak, false},
        {ItemCycles, l.cycles, false},     {ItemAlert, l.alert, false},
    };
    for (const auto& target : targets) {
      if (target.rect.width == 0) continue;
      if (target.circle ? inCircle(tapX, tapY, target.rect) : inRect(tapX, tapY, target.rect)) {
        selected = target.item;
        activateItem(target.item);
        return;
      }
    }
    // Tapping the time (anywhere inside the ring) types minutes.
    const int dx = tapX - l.circleCx;
    const int dy = tapY - l.circleCy;
    if (dx * dx + dy * dy <= l.circleR * l.circleR) {
      selected = ItemTime;
      openNumberPad(NumberField::PhaseMinutes);
      return;
    }
  }

  auto stepSelection = [this](int dir) {
    int next = selected;
    for (int i = 0; i < ItemCount; ++i) {
      next = (next + dir + ItemCount) % ItemCount;
      if (next == ItemMinus && !isIdleLike()) continue;
      break;
    }
    selected = next;
    requestUpdate();
  };
  buttonNavigator.onNext([&] { stepSelection(+1); });
  buttonNavigator.onPrevious([&] { stepSelection(-1); });
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) adjustItem(selected, -1);
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) adjustItem(selected, +1);
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateItem(selected);
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    activityManager.goToApps();
  }
}

void PomodoroActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_POMODORO));

  const Layout l = layout();
  const extra_pomo_state_t state = pomo ? extra_pomo_state(pomo) : EXTRA_POMO_IDLE;
  const bool isBreak = breakSelected();
  uint32_t remaining = pomo ? extra_pomo_remaining_sec(pomo, nowMs()) : SETTINGS.samPomoFocusMin * 60u;
  if (state == EXTRA_POMO_DONE) remaining = phaseTotalSec();
  const uint32_t total = phaseTotalSec();

  auto drawSelection = [this](const Rect& rect, int radius) {
    renderer.drawRoundedRect(rect.x - 5, rect.y - 5, rect.width + 10, rect.height + 10, 3, radius + 5, true);
  };
  auto centeredIn = [this](const Rect& rect, int fontId, const char* text, bool black) {
    const int width = renderer.getTextWidth(fontId, text);
    renderer.drawText(fontId, rect.x + (rect.width - width) / 2,
                      rect.y + (rect.height - renderer.getLineHeight(fontId)) / 2, text, black);
  };

  // Segmented focus/break switch: selected half is filled black.
  const Rect tabs[2] = {l.tabFocus, l.tabBreak};
  const char* tabLabels[2] = {tr(STR_SAM_POMO_FOCUS), kBreakLabel};
  for (int i = 0; i < 2; ++i) {
    const bool active = (i == 1) == isBreak;
    if (active) {
      renderer.fillRect(tabs[i].x, tabs[i].y, tabs[i].width, tabs[i].height, true);
    } else {
      renderer.drawRect(tabs[i].x, tabs[i].y, tabs[i].width, tabs[i].height, 2, true);
    }
    centeredIn(tabs[i], UI_12_FONT_ID, tabLabels[i], !active);
  }
  if (selected == ItemTabFocus) drawSelection(l.tabFocus, 4);
  if (selected == ItemTabBreak) drawSelection(l.tabBreak, 4);

  // Tick ring: 60 segments, elapsed ones (clockwise from the top) thin
  // out, the remaining arc stays bold.
  const int activeTicks =
      total > 0 ? static_cast<int>((static_cast<uint64_t>(remaining) * 60 + total - 1) / total) : 0;
  for (int i = 0; i < 60; ++i) {
    const float angle = (-90.0f + static_cast<float>(i) * 6.0f) * 3.14159265f / 180.0f;
    const float cosA = std::cos(angle);
    const float sinA = std::sin(angle);
    const int x1 = l.circleCx + static_cast<int>(cosA * static_cast<float>(l.circleR - 12));
    const int y1 = l.circleCy + static_cast<int>(sinA * static_cast<float>(l.circleR - 12));
    const int x2 = l.circleCx + static_cast<int>(cosA * static_cast<float>(l.circleR));
    const int y2 = l.circleCy + static_cast<int>(sinA * static_cast<float>(l.circleR));
    const bool active = i >= 60 - std::min(activeTicks, 60);
    renderer.drawLine(x1, y1, x2, y2, active ? 4 : 1, true);
  }

  // Remaining time, large digits centred in the ring.
  char timeText[16];
  snprintf(timeText, sizeof(timeText), "%02u:%02u", static_cast<unsigned>(remaining / 60),
           static_cast<unsigned>(remaining % 60));
  int digitScale = 58;
  while (digitScale > 30 && SamClockDigits::widthBw(timeText, digitScale) > 2 * l.circleR - 80) digitScale -= 4;
  const int timeW = SamClockDigits::widthBw(timeText, digitScale);
  const int timeH = SamClockDigits::capHeightBw(digitScale);
  const int timeY = l.circleCy - timeH / 2 - 18;
  SamClockDigits::drawBw(renderer, l.circleCx - timeW / 2, timeY, timeText, digitScale);
  if (selected == ItemTime) {
    drawSelection(Rect{l.circleCx - timeW / 2, timeY, timeW, timeH}, 8);
  }
  // Phase note above the time when it is not plain focus/running.
  const extra_pomo_state_t phase = pomo ? extra_pomo_current_phase(pomo) : EXTRA_POMO_FOCUS;
  const char* note = state == EXTRA_POMO_PAUSED    ? tr(STR_SAM_POMO_PAUSE)
                     : phase == EXTRA_POMO_LONG_BREAK ? tr(STR_SAM_POMO_LONG_BREAK)
                                                      : nullptr;
  if (note) {
    renderer.drawCenteredText(SMALL_FONT_ID, timeY - renderer.getLineHeight(SMALL_FONT_ID) - 10, note, true);
  }
  // Today's completed count under the time, as in the video.
  const int todayY = timeY + timeH + 14;
  renderer.drawCenteredText(SMALL_FONT_ID, todayY, kTodayDoneLabel, true);
  char todayText[16];
  snprintf(todayText, sizeof(todayText), "%u", static_cast<unsigned>(todayDone));
  renderer.drawCenteredText(UI_12_FONT_ID, todayY + renderer.getLineHeight(SMALL_FONT_ID) + 2, todayText, true);

  // Settings strip: long break / cycles / end alert (existing settings).
  char longText[48], cyclesText[48], alertText[48];
  snprintf(longText, sizeof(longText), "%s %u", tr(STR_SAM_POMO_LONG_BREAK),
           static_cast<unsigned>(SETTINGS.samPomoLongMin));
  snprintf(cyclesText, sizeof(cyclesText), tr(STR_SAM_POMO_CYCLES), static_cast<unsigned>(SETTINGS.samPomoCycles));
  const char* alertValue = SETTINGS.samPomoAlert == 1 ? tr(STR_SAM_POMO_ALERT_SOUND)
                           : SETTINGS.samPomoAlert == 2 ? tr(STR_SAM_POMO_ALERT_BOTH)
                                                        : tr(STR_SAM_POMO_ALERT_VIBRATE);
  snprintf(alertText, sizeof(alertText), "%s", alertValue);
  const Rect stripRects[3] = {l.longBreak, l.cycles, l.alert};
  const char* stripTexts[3] = {longText, cyclesText, alertText};
  const int stripItems[3] = {ItemLongBreak, ItemCycles, ItemAlert};
  for (int i = 0; i < 3; ++i) {
    renderer.drawRoundedRect(stripRects[i].x, stripRects[i].y, stripRects[i].width, stripRects[i].height, 2, 12,
                             true);
    centeredIn(stripRects[i], UI_10_FONT_ID, stripTexts[i], true);
    if (selected == stripItems[i]) drawSelection(stripRects[i], 12);
  }

  // Bottom round buttons.
  const char* mainLabel = state == EXTRA_POMO_IDLE || state == EXTRA_POMO_DONE ? tr(STR_SAM_POMO_START)
                          : state == EXTRA_POMO_PAUSED                         ? tr(STR_SAM_POMO_RESUME)
                                                                               : tr(STR_SAM_POMO_PAUSE);
  renderer.fillRoundedRect(l.main.x, l.main.y, l.main.width, l.main.height, l.main.width / 2, Color::Black);
  centeredIn(l.main, UI_12_FONT_ID, mainLabel, false);
  if (selected == ItemMain) drawSelection(l.main, l.main.width / 2);
  if (isIdleLike()) {
    for (const Rect& pill : {l.minus, l.plus}) {
      renderer.drawRoundedRect(pill.x, pill.y, pill.width, pill.height, 2, pill.width / 2, true);
    }
    // -/+ as drawn strokes (30 px arm, 6 px thick, centred in the
    // 60x88 pill): the UI_12 glyphs were far smaller than the pill and
    // hard to read at a glance. Strokes also avoid depending on which
    // font size carries the ASCII glyphs.
    constexpr int kArm = 30;
    constexpr int kThick = 6;
    auto drawBar = [this, kArm, kThick](const Rect& pill, bool vertical) {
      const int cx = pill.x + pill.width / 2;
      const int cy = pill.y + pill.height / 2;
      if (vertical) {
        renderer.fillRect(cx - kThick / 2, cy - kArm / 2, kThick, kArm, true);
      } else {
        renderer.fillRect(cx - kArm / 2, cy - kThick / 2, kArm, kThick, true);
      }
    };
    drawBar(l.minus, false);
    drawBar(l.plus, false);
    drawBar(l.plus, true);
    if (selected == ItemMinus) drawSelection(l.minus, l.minus.width / 2);
    if (selected == ItemPlusOrReset) drawSelection(l.plus, l.plus.width / 2);
  } else {
    renderer.drawRoundedRect(l.reset.x, l.reset.y, l.reset.width, l.reset.height, 2, l.reset.width / 2, true);
    centeredIn(l.reset, UI_12_FONT_ID, kResetLabel, true);
    if (selected == ItemPlusOrReset) drawSelection(l.reset, l.reset.width / 2);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
