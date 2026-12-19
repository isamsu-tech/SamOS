#ifdef SAMOS_PRODUCT
#include "RecorderActivity.h"

#include <HalDisplay.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>

#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr int kMargin = 24;
constexpr int kRowHeight = 64;
constexpr int kGap = 10;
// Gap between the header divider and the top card. The INX theme sets
// verticalSpacing = 0, so without this the card sits flush against (and
// visually overlaps) the title divider. Keep in sync with MusicActivity.
constexpr int kHeaderGap = 20;

bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

void formatTime(uint32_t ms, char* buf, size_t cap) {
  const uint32_t sec = ms / 1000;
  snprintf(buf, cap, "%u:%02u", static_cast<unsigned>(sec / 60), static_cast<unsigned>(sec % 60));
}

struct Layout {
  Rect statusCard;
  Rect listPanel;
  Rect recordButton;
  Rect actions[3];
  int listTop = 0;
  int visibleRows = 0;
};

// SamOS v1.2: fill the 480x800 portrait instead of stacking everything at
// the top. Status card at the top, the recording list as a framed panel
// taking all the middle, and the controls anchored at the bottom above the
// button hints -- so an empty/short list no longer leaves half the screen
// blank, and the big record button sits under the thumb.
Layout layoutFor(const GfxRenderer& renderer) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  const int contentW = sw - 2 * kMargin;
  const int top = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + kHeaderGap;
  const int bottom = renderer.getScreenHeight() - metrics.buttonHintsHeight - 12;
  Layout layout;
  layout.statusCard = Rect{kMargin, top, contentW, 124};
  const int actionH = 56;
  const int recordH = 68;
  const int actionsY = bottom - actionH;
  const int recordY = actionsY - kGap - recordH;
  layout.recordButton = Rect{kMargin, recordY, contentW, recordH};
  const int actionW = (contentW - 2 * kGap) / 3;
  for (int i = 0; i < 3; ++i) {
    layout.actions[i] = Rect{kMargin + i * (actionW + kGap), actionsY, actionW, actionH};
  }
  const int listY = top + layout.statusCard.height + kGap + 4;
  layout.listPanel = Rect{kMargin, listY, contentW, recordY - kGap - 4 - listY};
  layout.listTop = listY + 8;
  layout.visibleRows = std::max(1, (layout.listPanel.height - 16) / kRowHeight);
  return layout;
}

void drawButton(const GfxRenderer& renderer, const Rect& rect, const char* label, bool filled, int fontId = UI_10_FONT_ID) {
  if (filled) {
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
  } else {
    renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 10, true);
  }
  const std::string shown = renderer.truncatedText(fontId, label, rect.width - 12, EpdFontFamily::BOLD);
  const int tw = renderer.getTextWidth(fontId, shown.c_str(), EpdFontFamily::BOLD);
  const int th = renderer.getLineHeight(fontId);
  renderer.drawText(fontId, rect.x + (rect.width - tw) / 2, rect.y + (rect.height - th) / 2, shown.c_str(), !filled,
                    EpdFontFamily::BOLD);
}
}  // namespace

RecorderActivity::RecorderActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool autoRecord)
    : Activity("Recorder", renderer, mappedInput), autoRecordPending(autoRecord) {}

void RecorderActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  auto& audio = sam::SamAudio::instance();
  if (!audio.isRecording()) audio.scanRecordings(true);
  selected = 0;
  scrollTop = 0;
  deleteArmedUntil = 0;
  lastShownRecordMs = UINT32_MAX;
  requestUpdate();
}

void RecorderActivity::onExit() {
  auto& audio = sam::SamAudio::instance();
  if (audio.isRecording()) {
    std::string saved;
    audio.stopRecording(saved);
  }
  Activity::onExit();
}

bool RecorderActivity::preventAutoSleep() {
  auto& audio = sam::SamAudio::instance();
  return audio.isRecording() || audio.isPlaying();
}

void RecorderActivity::showNotice(std::string text) {
  notice = std::move(text);
  noticeUntil = millis() + 2500;
  requestUpdate();
}

void RecorderActivity::toggleRecording() {
  auto& audio = sam::SamAudio::instance();
  if (audio.isRecording()) {
    std::string saved;
    const bool ok = audio.stopRecording(saved);
    audio.scanRecordings(true);
    selected = 0;
    scrollTop = 0;
    if (ok) {
      char buf[160];
      snprintf(buf, sizeof(buf), tr(STR_SAM_RECORD_SAVED), audio.recordingName().c_str());
      showNotice(buf);
    } else {
      showNotice(tr(STR_SAM_RECORD_FAILED));
    }
  } else {
    // First use runs the module setup (~700 ms); say so first.
    showNotice(tr(STR_SAM_AUDIO_STARTING));
    requestUpdateAndWait();
    if (!audio.startRecording()) {
      showNotice(tr(STR_SAM_RECORD_FAILED));
    } else {
      notice.clear();
    }
  }
  lastShownRecordMs = UINT32_MAX;
  requestUpdate();
}

void RecorderActivity::togglePlaySelected() {
  auto& audio = sam::SamAudio::instance();
  if (audio.isRecording() || audio.recordings().empty()) return;
  if (audio.kind() == sam::PlayKind::Recording && audio.currentIndex() == selected &&
      audio.state() != sam::PlayState::Idle) {
    audio.togglePlayPause();
    requestUpdate();
    return;
  }
  if (audio.state() == sam::PlayState::Idle) {
    showNotice(tr(STR_SAM_AUDIO_STARTING));
    requestUpdateAndWait();
  }
  if (!audio.playRecording(selected)) showNotice(tr(STR_SAM_AUDIO_FAILED));
  requestUpdate();
}

void RecorderActivity::openRename() {
  auto& audio = sam::SamAudio::instance();
  if (audio.isRecording() || selected < 0 || selected >= static_cast<int>(audio.recordings().size())) return;
  const int index = selected;
  startActivityForResultWith<KeyboardEntryActivity>(
      [this, index](const ActivityResult& activityResult) {
        if (activityResult.isCancelled) return;
        const std::string name = std::get<KeyboardResult>(activityResult.data).text;
        auto& audioRef = sam::SamAudio::instance();
        if (!name.empty() && audioRef.renameRecording(index, name)) {
          audioRef.scanRecordings(true);
          showNotice(tr(STR_SAM_RENAMED));
        }
        requestUpdate();
      },
      tr(STR_SAM_RENAME_TITLE), audio.recordings()[index].name, 60, InputType::Text);
}

void RecorderActivity::deleteSelected() {
  auto& audio = sam::SamAudio::instance();
  if (audio.isRecording() || audio.recordings().empty()) return;
  if (static_cast<long>(millis() - deleteArmedUntil) >= 0) {
    deleteArmedUntil = millis() + 3000;
    showNotice(tr(STR_SAM_DELETE_CONFIRM));
    return;
  }
  deleteArmedUntil = 0;
  if (audio.deleteRecording(selected)) {
    audio.scanRecordings(true);
    if (selected >= static_cast<int>(audio.recordings().size())) {
      selected = std::max(0, static_cast<int>(audio.recordings().size()) - 1);
    }
    showNotice(tr(STR_SAM_DELETED));
  }
  requestUpdate();
}

void RecorderActivity::loop() {
  auto& audio = sam::SamAudio::instance();
  if (autoRecordPending) {
    // Home tile entry: start recording immediately (Apps entry does not).
    autoRecordPending = false;
    if (!audio.isRecording()) toggleRecording();
    return;
  }
  if (!notice.empty() && static_cast<long>(millis() - noticeUntil) >= 0) {
    notice.clear();
    requestUpdate();
  }
  if (audio.isRecording()) {
    const uint32_t ms = audio.recordMs();
    const int level = audio.recordLevel() / 10;
    if (ms / 500 != lastShownRecordMs / 500 || level != lastShownLevel) {
      lastShownRecordMs = ms;
      lastShownLevel = level;
      requestUpdate();
    }
  } else if (audio.state() != lastShownState) {
    lastShownState = audio.state();
    requestUpdate();
  }

  const Layout layout = layoutFor(renderer);
  // Swipe up/down pages the recording list (v2.3).
  {
    const auto swipe = mappedInput.wasSwipe();
    const int count = static_cast<int>(audio.recordings().size());
    if (count > 0 && !audio.isRecording() &&
        (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down)) {
      const int delta = swipe == MappedInputManager::SwipeDir::Up ? layout.visibleRows : -layout.visibleRows;
      selected = std::clamp(selected + delta, 0, count - 1);
      deleteArmedUntil = 0;
      requestUpdate();
      return;
    }
  }
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (inRect(tapX, tapY, layout.recordButton)) {
      toggleRecording();
      return;
    }
    for (int i = 0; i < 3; ++i) {
      if (!inRect(tapX, tapY, layout.actions[i])) continue;
      if (i == 0) togglePlaySelected();
      if (i == 1) openRename();
      if (i == 2) deleteSelected();
      return;
    }
    if (tapY >= layout.listTop && !audio.isRecording()) {
      const int row = (tapY - layout.listTop) / kRowHeight;
      const int index = scrollTop + row;
      if (row < layout.visibleRows && index < static_cast<int>(audio.recordings().size())) {
        if (index == selected) {
          togglePlaySelected();
        } else {
          selected = index;
          deleteArmedUntil = 0;
          requestUpdate();
        }
        return;
      }
    }
  }

  const int count = static_cast<int>(audio.recordings().size());
  if (count > 0 && !audio.isRecording()) {
    buttonNavigator.onNext([this, count] {
      selected = ButtonNavigator::nextIndex(selected, count);
      deleteArmedUntil = 0;
      requestUpdate();
    });
    buttonNavigator.onPrevious([this, count] {
      selected = ButtonNavigator::previousIndex(selected, count);
      deleteArmedUntil = 0;
      requestUpdate();
    });
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    audio.volumeStep(+1);
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    audio.volumeStep(-1);
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    toggleRecording();
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (audio.isRecording()) {
      toggleRecording();  // stop + save first; a second Back leaves
    } else {
      activityManager.goToApps();
    }
  }
}

void RecorderActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_RECORDER));
  auto& audio = sam::SamAudio::instance();
  const Layout layout = layoutFor(renderer);
  if (selected < scrollTop) scrollTop = selected;
  if (selected >= scrollTop + layout.visibleRows) scrollTop = selected - layout.visibleRows + 1;
  if (scrollTop < 0) scrollTop = 0;

  const Rect& card = layout.statusCard;
  renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 12, true);
  if (audio.isRecording()) {
    char timeText[32];
    formatTime(audio.recordMs(), timeText, sizeof(timeText));
    char line[96];
    snprintf(line, sizeof(line), "%s · %s", tr(STR_SAM_RECORDING), timeText);
    renderer.drawText(UI_12_FONT_ID, card.x + 18, card.y + 24, line, true, EpdFontFamily::BOLD);
    const std::string name = renderer.truncatedText(SMALL_FONT_ID, audio.recordingName().c_str(), card.width - 36);
    renderer.drawText(SMALL_FONT_ID, card.x + 18, card.y + 66, name.c_str());
    const Rect bar{card.x + 18, card.y + card.height - 26, card.width - 36, 10};
    renderer.drawRoundedRect(bar.x, bar.y, bar.width, bar.height, 2, 5, true);
    const int filled = (bar.width - 4) * audio.recordLevel() / 100;
    if (filled > 0) renderer.fillRect(bar.x + 2, bar.y + 2, filled, bar.height - 4, true);
  } else {
    const std::string title = audio.recordings().empty() ? tr(STR_SAM_RECORD_EMPTY) : tr(STR_SAM_RECORDER);
    renderer.drawText(UI_12_FONT_ID, card.x + 18, card.y + 24, title.c_str(), true, EpdFontFamily::BOLD);
    char line[128];
    char count[48];
    snprintf(count, sizeof(count), tr(STR_SAM_RECORD_COUNT), static_cast<unsigned>(audio.recordings().size()));
    snprintf(line, sizeof(line), "%s · SD /recordings", count);
    renderer.drawText(SMALL_FONT_ID, card.x + 18, card.y + 76, line);
    char volText[32];
    snprintf(volText, sizeof(volText), tr(STR_SAM_VOLUME), static_cast<unsigned>(audio.volume()));
    const int vw = renderer.getTextWidth(SMALL_FONT_ID, volText);
    // v2.2: volume on the title line (was overlapping the SD path line).
    renderer.drawText(SMALL_FONT_ID, card.x + card.width - 18 - vw, card.y + 24, volText);
  }

  drawButton(renderer, layout.recordButton,
             audio.isRecording() ? tr(STR_SAM_RECORD_STOP) : tr(STR_SAM_RECORD_START), true, UI_12_FONT_ID);
  const bool playingSelected = audio.kind() == sam::PlayKind::Recording && audio.currentIndex() == selected &&
                               audio.isPlaying();
  drawButton(renderer, layout.actions[0], playingSelected ? tr(STR_SAM_PAUSE) : tr(STR_SAM_PLAY), false);
  drawButton(renderer, layout.actions[1], tr(STR_SAM_RENAME), false);
  drawButton(renderer, layout.actions[2], tr(STR_SAM_DELETE), false);

  const auto& recordings = audio.recordings();
  renderer.drawRoundedRect(layout.listPanel.x, layout.listPanel.y, layout.listPanel.width, layout.listPanel.height, 1,
                           12, true);
  if (recordings.empty()) {
    const char* empty = tr(STR_SAM_RECORD_EMPTY);
    const int ew = renderer.getTextWidth(UI_12_FONT_ID, empty, EpdFontFamily::BOLD);
    const int midY = layout.listPanel.y + layout.listPanel.height / 2;
    renderer.drawText(UI_12_FONT_ID, layout.listPanel.x + (layout.listPanel.width - ew) / 2, midY - 34, empty, true,
                      EpdFontFamily::BOLD);
    const char* paths = "SD /recordings · WAV";
    const int pw = renderer.getTextWidth(SMALL_FONT_ID, paths);
    renderer.drawText(SMALL_FONT_ID, layout.listPanel.x + (layout.listPanel.width - pw) / 2, midY + 6, paths);
  }
  for (int row = 0; row < layout.visibleRows; ++row) {
    const int index = scrollTop + row;
    if (index >= static_cast<int>(recordings.size())) break;
    const Rect rect{kMargin + 8, layout.listTop + row * kRowHeight, sw - 2 * kMargin - 16, kRowHeight - 8};
    const bool isCurrent = audio.kind() == sam::PlayKind::Recording && index == audio.currentIndex() &&
                           audio.state() != sam::PlayState::Idle;
    const bool isSelected = index == selected;
    if (isCurrent) {
      renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
    } else if (isSelected) {
      renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 3, 10, true);
    } else {
      renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 1, 10, true);
    }
    const bool black = !isCurrent;
    const std::string name = renderer.truncatedText(UI_10_FONT_ID, recordings[index].name.c_str(), rect.width - 110);
    renderer.drawText(UI_10_FONT_ID, rect.x + 16, rect.y + 16, name.c_str(), black);
    // 16 kHz mono 16-bit: 32 bytes per millisecond.
    char dur[16];
    formatTime(recordings[index].sizeBytes / 32, dur, sizeof(dur));
    const int dw = renderer.getTextWidth(SMALL_FONT_ID, dur);
    renderer.drawText(SMALL_FONT_ID, rect.x + rect.width - 16 - dw, rect.y + 18, dur, black);
  }

  if (!notice.empty()) {
    const int noticeY = layout.listPanel.y + layout.listPanel.height - 46;
    const Rect rect{kMargin, noticeY, sw - 2 * kMargin, 38};
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
    const std::string shown = renderer.truncatedText(UI_10_FONT_ID, notice.c_str(), rect.width - 24);
    const int tw = renderer.getTextWidth(UI_10_FONT_ID, shown.c_str());
    renderer.drawText(UI_10_FONT_ID, rect.x + (rect.width - tw) / 2, rect.y + 8, shown.c_str(), false);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
