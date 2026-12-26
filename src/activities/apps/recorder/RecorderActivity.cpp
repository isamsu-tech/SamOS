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
constexpr int kRowHeight = 62;  // v3.32: 5 list rows in the enlarged card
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
  const int bottom = renderer.getScreenHeight() - 12;  // v3.30 no bottom hints
  Layout layout;
  layout.statusCard = Rect{kMargin, 70, contentW, 372};  // v3.32 card expanded down (disc top 452)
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
  layout.listPanel = layout.statusCard;  // v3.30 list face uses big card
  layout.listTop = layout.listPanel.y + 12;  // v3.32: no 錄音清單 title, rows start at top
  layout.visibleRows = std::max(1, (layout.listPanel.height - 60) / kRowHeight);  // 5 rows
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

// v3.33: the centre disc icon is a pause symbol while previewing or
// recording, but the tap unconditionally called toggleRecording() --
// pausing a preview started a new recording instead. Dispatch by state:
// recording -> pause/resume capture; preview playing/paused -> pause/
// resume preview; otherwise idle -> start recording.
void RecorderActivity::handleCenterButton() {
  auto& audio = sam::SamAudio::instance();
  if (audio.isRecording()) {
    audio.toggleRecordingPause();
    lastShownRecordMs = UINT32_MAX;
    requestUpdate();
    return;
  }
  if (audio.kind() == sam::PlayKind::Recording && audio.state() != sam::PlayState::Idle) {
    audio.togglePlayPause();
    requestUpdate();
    return;
  }
  toggleRecording();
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
      const int delta = swipe == MappedInputManager::SwipeDir::Up ? 3 : -3;  // v3.30 swipe scroll
      selected = std::clamp(selected + delta, 0, count - 1);
      deleteArmedUntil = 0;
      requestUpdate();
      return;
    }
  }
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    // v3.30 mockup: back top-left returns to previous screen.
    if (tapX < 130 && tapY < 64) {
      if (audio.isRecording()) toggleRecording(); else activityManager.goToApps();
      return;
    }
    const int sw = renderer.getScreenWidth();
    const int discCx = sw / 2, discCy = 612, discR = 160;
    const int dx = tapX - discCx, dy = tapY - discCy;
    if (dx * dx + dy * dy <= discR * discR) {
      if (dy < -discR / 3) { listFace = !listFace; requestUpdate(); return; }
      if (dx * dx + dy * dy <= 70 * 70) { handleCenterButton(); return; }
      if (dy >= discR / 3) { audio.volumeStep(tapX < discCx ? -1 : +1); requestUpdate(); return; }
      if (tapX < discCx) { if (audio.isRecording()) toggleRecording(); else audio.stopPlayback(); requestUpdate(); return; }
      togglePlaySelected(); return;
    }
    if (listFace && tapY >= layout.listTop && !audio.isRecording()) {
      // rename/delete row at card bottom
      if (tapY > layout.listPanel.y + layout.listPanel.height - 46) {
        if (tapX < sw / 2) openRename(); else deleteSelected();
        return;
      }
      const int row = (tapY - layout.listTop) / kRowHeight;
      const int index = scrollTop + row;
      if (row < layout.visibleRows && index < static_cast<int>(audio.recordings().size())) {
        if (index == selected) togglePlaySelected();
        else { selected = index; deleteArmedUntil = 0; requestUpdate(); }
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
    handleCenterButton();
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
  const int sw = renderer.getScreenWidth();
  auto& audio = sam::SamAudio::instance();
  const Layout layout = layoutFor(renderer);
  if (selected < scrollTop) scrollTop = selected;
  if (selected >= scrollTop + layout.visibleRows) scrollTop = selected - layout.visibleRows + 1;
  if (scrollTop < 0) scrollTop = 0;
  // Header: back top-left, title centred, no recording indicator right.
  renderer.drawLine(24, 24, 14, 32, 3, true);
  renderer.drawLine(14, 32, 24, 40, 3, true);
  renderer.drawText(UI_12_FONT_ID, 30, 18, tr(STR_BACK), true, EpdFontFamily::BOLD);
  const char* title = tr(STR_SAM_RECORDER);
  const int tw = renderer.getTextWidth(UI_12_FONT_ID, title, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, (sw - tw) / 2, 14, title, true, EpdFontFamily::BOLD);
  renderer.drawLine(0, 58, sw, 58, 1, true);
  const Rect& card = layout.statusCard;
  renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 16, true);
  const auto& recordings = audio.recordings();
  if (listFace && !audio.isRecording()) {
    if (recordings.empty()) {
      const char* empty = tr(STR_SAM_RECORD_EMPTY);
      const int ew = renderer.getTextWidth(UI_12_FONT_ID, empty, EpdFontFamily::BOLD);
      renderer.drawText(UI_12_FONT_ID, (sw - ew) / 2, card.y + 170, empty, true, EpdFontFamily::BOLD);
    }
    for (int row = 0; row < layout.visibleRows; ++row) {
      const int index = scrollTop + row;
      if (index >= static_cast<int>(recordings.size())) break;
      const Rect rect{kMargin + 8, layout.listTop + row * kRowHeight, sw - 2 * kMargin - 16, kRowHeight - 8};
      const bool isCurrent = audio.kind() == sam::PlayKind::Recording && index == audio.currentIndex() &&
                             audio.state() != sam::PlayState::Idle;
      if (isCurrent) renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
      else renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, index == selected ? 3 : 1, 10, true);
      const bool black = !isCurrent;
      const std::string name = renderer.truncatedText(UI_10_FONT_ID, recordings[index].name.c_str(), rect.width - 110);
      renderer.drawText(UI_10_FONT_ID, rect.x + 16, rect.y + 16, name.c_str(), black);
      char dur[16]; formatTime(recordings[index].sizeBytes / 32, dur, sizeof(dur));
      const int dw = renderer.getTextWidth(SMALL_FONT_ID, dur);
      renderer.drawText(SMALL_FONT_ID, rect.x + rect.width - 16 - dw, rect.y + 18, dur, black);
    }
    drawButton(renderer, Rect{card.x + 16, card.y + card.height - 44, 150, 36}, tr(STR_SAM_RENAME), false);
    drawButton(renderer, Rect{card.x + card.width - 166, card.y + card.height - 44, 150, 36}, tr(STR_SAM_DELETE), false);
  } else {
    const std::string name = audio.isRecording() ? audio.recordingName() : std::string("錄音");
    const std::string shown = renderer.truncatedText(UI_10_FONT_ID, name.c_str(), card.width - 48);
    const int nw = renderer.getTextWidth(UI_10_FONT_ID, shown.c_str());
    renderer.drawText(UI_10_FONT_ID, (sw - nw) / 2, card.y + 22, shown.c_str());
    char timeText[32];
    const uint32_t ms = audio.isRecording() ? audio.recordMs() : 0;
    snprintf(timeText, sizeof(timeText), "%02u:%02u:%02u", static_cast<unsigned>(ms / 3600000),
             static_cast<unsigned>(ms / 60000 % 60), static_cast<unsigned>(ms / 1000 % 60));
    const int btw = renderer.getTextWidth(UI_12_FONT_ID, timeText, EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, (sw - btw) / 2, card.y + 64, timeText, true, EpdFontFamily::BOLD);
    if (audio.isRecording()) {
      const char* rec = audio.isRecordingPaused() ? "● 已暫停" : "● 錄音中";
      const int rw = renderer.getTextWidth(UI_10_FONT_ID, rec, EpdFontFamily::BOLD);
      renderer.drawText(UI_10_FONT_ID, (sw - rw) / 2, card.y + 116, rec, true, EpdFontFamily::BOLD);
    }
    // Waveform bars from live level.
    const int level = audio.isRecording() ? audio.recordLevel() : 0;
    for (int i = 0; i < 28; ++i) {
      const int h = 6 + (level * ((i * 37) % 10 + 2)) / 22;
      const int x = card.x + 36 + i * 13;
      renderer.fillRect(x, card.y + 216 - h / 2, 5, h, i < level * 28 / 100 + 4);
    }
    // Level segments + dB approx.
    renderer.drawText(SMALL_FONT_ID, card.x + 24, card.y + 288, "電平");
    for (int i = 0; i < 14; ++i) {
      const int x = card.x + 84 + i * 20;
      if (i < level * 14 / 100) renderer.fillRoundedRect(x, card.y + 286, 14, 22, 3, Color::Black);
      else renderer.drawRoundedRect(x, card.y + 286, 14, 22, 1, 3, true);
    }
    char db[24]; snprintf(db, sizeof(db), "%d dB", level > 0 ? -40 + level * 40 / 100 : -60);
    renderer.drawText(SMALL_FONT_ID, card.x + card.width - 76, card.y + 288, db);
  }
  // Control disc (mockup).
  const int discCx = sw / 2, discCy = 612, discR = 160;
  renderer.drawArc(discR, discCx, discCy, -1, -1, 2, true);
  renderer.drawArc(discR, discCx, discCy, 1, -1, 2, true);
  renderer.drawArc(discR, discCx, discCy, -1, 1, 2, true);
  renderer.drawArc(discR, discCx, discCy, 1, 1, 2, true);
  const char* toggle = listFace ? "錄音畫面" : "錄音清單";
  const int tgw = renderer.getTextWidth(UI_12_FONT_ID, toggle, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, (sw - tgw) / 2, discCy - 132, toggle, true, EpdFontFamily::BOLD);
  renderer.fillRoundedRect(discCx - 70, discCy - 70, 140, 140, 70, Color::Black);
  // Centre icon mirrors handleCenterButton()'s state dispatch (v3.33):
  // recording/preview playing -> pause; preview paused -> play triangle
  // (resume preview); recording paused / idle -> record dot.
  if ((audio.isRecording() && !audio.isRecordingPaused()) || audio.isPlaying()) {
    renderer.fillRect(discCx - 26, discCy - 32, 17, 64, false);
    renderer.fillRect(discCx + 9, discCy - 32, 17, 64, false);
  } else if (!audio.isRecording() && audio.kind() == sam::PlayKind::Recording &&
             audio.state() == sam::PlayState::Paused) {
    const int xs[] = {discCx - 20, discCx - 20, discCx + 28};
    const int ys[] = {discCy - 30, discCy + 30, discCy};
    renderer.fillPolygon(xs, ys, 3, false);
  } else {
    renderer.fillRoundedRect(discCx - 22, discCy - 22, 44, 44, 22, Color::White);
  }
  renderer.fillRoundedRect(discCx - 132, discCy - 26, 44, 44, 8, Color::Black);
  const char* stop = "停止";
  renderer.drawText(UI_10_FONT_ID, discCx - 132, discCy + 28, stop);
  // Play triangle right.
  {
    const int xs[] = {discCx + 92, discCx + 92, discCx + 132};
    const int ys[] = {discCy - 24, discCy + 24, discCy};
    renderer.fillPolygon(xs, ys, 3, true);
  }
  renderer.drawText(UI_10_FONT_ID, discCx + 88, discCy + 28, "試聽");
  renderer.drawText(UI_12_FONT_ID, discCx - 92, discCy + 82, "−", true, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, discCx + 80, discCy + 82, "+", true, EpdFontFamily::BOLD);
  char vol[32]; snprintf(vol, sizeof(vol), "音量 %u%%", static_cast<unsigned>(audio.volume()));
  const int vw = renderer.getTextWidth(UI_10_FONT_ID, vol);
  renderer.drawText(UI_10_FONT_ID, (sw - vw) / 2, discCy + 118, vol);
  if (!notice.empty()) {
    const Rect rect{kMargin, card.y + card.height - 46, sw - 2 * kMargin, 38};
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
    const std::string shown = renderer.truncatedText(UI_10_FONT_ID, notice.c_str(), rect.width - 24);
    const int nw2 = renderer.getTextWidth(UI_10_FONT_ID, shown.c_str());
    renderer.drawText(UI_10_FONT_ID, rect.x + (rect.width - nw2) / 2, rect.y + 8, shown.c_str(), false);
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
