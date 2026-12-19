#ifdef SAMOS_PRODUCT
#include "MusicActivity.h"

#include <HalDisplay.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <utility>

#include "components/UITheme.h"
#include "fontIds.h"

namespace {
constexpr int kMargin = 24;
constexpr int kRowHeight = 64;
constexpr int kGap = 10;
// Gap between the header divider and the top card. The INX theme sets
// verticalSpacing = 0, so without this the card sits flush against (and
// visually overlaps) the title divider. Keep in sync with RecorderActivity.
constexpr int kHeaderGap = 20;

bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

void formatTime(uint32_t ms, char* buf, size_t cap) {
  const uint32_t sec = ms / 1000;
  snprintf(buf, cap, "%u:%02u", static_cast<unsigned>(sec / 60), static_cast<unsigned>(sec % 60));
}

struct Layout {
  Rect nowCard;
  Rect listPanel;
  Rect controls[4];
  Rect volMinus;
  Rect volLabel;
  Rect volPlus;
  Rect loopButton;
  int listTop = 0;
  int visibleRows = 0;
};

// SamOS v1.2: fill the 480x800 portrait instead of stacking everything at
// the top. Now-playing card at the top, the track list as a framed panel
// taking all the middle, transport + volume/loop anchored at the bottom
// above the button hints -- an empty/short list no longer leaves half the
// screen blank.
Layout layoutFor(const GfxRenderer& renderer) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  const int contentW = sw - 2 * kMargin;
  const int top = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + kHeaderGap;
  const int bottom = renderer.getScreenHeight() - metrics.buttonHintsHeight - 12;
  Layout layout;
  layout.nowCard = Rect{kMargin, top, contentW, 132};
  const int volH = 56;
  const int controlH = 64;
  const int volY = bottom - volH;
  const int controlY = volY - kGap - controlH;
  const int controlW = (contentW - 3 * kGap) / 4;
  for (int i = 0; i < 4; ++i) {
    layout.controls[i] = Rect{kMargin + i * (controlW + kGap), controlY, controlW, controlH};
  }
  const int smallW = 72;
  const int loopW = 140;
  layout.volMinus = Rect{kMargin, volY, smallW, volH};
  layout.volLabel = Rect{kMargin + smallW + kGap, volY, 118, volH};
  layout.volPlus = Rect{kMargin + smallW + kGap + 118 + kGap, volY, smallW, volH};
  layout.loopButton = Rect{kMargin + contentW - loopW, volY, loopW, volH};
  const int listY = top + layout.nowCard.height + kGap + 4;
  layout.listPanel = Rect{kMargin, listY, contentW, controlY - kGap - 4 - listY};
  layout.listTop = listY + 8;
  layout.visibleRows = std::max(1, (layout.listPanel.height - 16) / kRowHeight);
  return layout;
}

void drawButton(const GfxRenderer& renderer, const Rect& rect, const char* label, bool filled) {
  if (filled) {
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
  } else {
    renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 10, true);
  }
  const std::string shown = renderer.truncatedText(UI_10_FONT_ID, label, rect.width - 12, EpdFontFamily::BOLD);
  const int tw = renderer.getTextWidth(UI_10_FONT_ID, shown.c_str(), EpdFontFamily::BOLD);
  const int th = renderer.getLineHeight(UI_10_FONT_ID);
  renderer.drawText(UI_10_FONT_ID, rect.x + (rect.width - tw) / 2, rect.y + (rect.height - th) / 2, shown.c_str(),
                    !filled, EpdFontFamily::BOLD);
}
}  // namespace

MusicActivity::MusicActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string initialPath,
                             bool returnToCaller, bool autoPlay)
    : Activity("Music", renderer, mappedInput),
      initialPath(std::move(initialPath)),
      returnToCaller(returnToCaller),
      autoPlay(autoPlay) {}

void MusicActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  auto& audio = sam::SamAudio::instance();
  // Force a rescan on every entry (like the recorder page always did):
  // the cached list went stale when files were added while the device
  // stayed on -- USB drive, web upload, card swap -- and the page kept
  // showing 尚無音樂 until a reboot.
  audio.scanMusic(true);
  const int initialIndex = initialPath.empty() ? -1 : audio.indexOfTrack(initialPath);
  selected = initialIndex >= 0 ? initialIndex
             : audio.kind() == sam::PlayKind::Music && audio.currentIndex() >= 0 ? audio.currentIndex()
                                                                                  : 0;
  autoPlayPending = !initialPath.empty() || autoPlay;
  scrollTop = 0;
  lastShownSecond = UINT32_MAX;
  lastShownIndex = -2;
  requestUpdate();
}

bool MusicActivity::preventAutoSleep() { return sam::SamAudio::instance().isPlaying(); }

void MusicActivity::showNotice(std::string text) {
  notice = std::move(text);
  noticeUntil = millis() + 2500;
  requestUpdate();
}

void MusicActivity::ensureSelectedVisible(int visibleRows) {
  if (selected < scrollTop) scrollTop = selected;
  if (selected >= scrollTop + visibleRows) scrollTop = selected - visibleRows + 1;
  if (scrollTop < 0) scrollTop = 0;
}

void MusicActivity::playSelected() {
  auto& audio = sam::SamAudio::instance();
  if (audio.tracks().empty()) return;
  // First play after boot runs the module setup (~700 ms); say so first.
  if (audio.state() == sam::PlayState::Idle) {
    showNotice(tr(STR_SAM_AUDIO_STARTING));
    requestUpdateAndWait();
  }
  if (!audio.playTrack(selected)) showNotice(tr(STR_SAM_AUDIO_FAILED));
  lastShownSecond = UINT32_MAX;
  requestUpdate();
}

void MusicActivity::loop() {
  auto& audio = sam::SamAudio::instance();
  if (autoPlayPending) {
    // File tapped in the file browser: start it now that this page can
    // paint the "starting" notice first (module setup takes ~700 ms).
    autoPlayPending = false;
    if (initialPath.empty()) {
      // Home tile: play/resume, but never restart a playing track.
      if (!audio.isPlaying()) {
        if (audio.state() == sam::PlayState::Paused) {
          audio.togglePlayPause();
        } else {
          playSelected();
        }
      }
      lastShownSecond = UINT32_MAX;
      lastShownIndex = -2;
      requestUpdate();
      return;
    }
    if (audio.state() == sam::PlayState::Idle) {
      showNotice(tr(STR_SAM_AUDIO_STARTING));
      requestUpdateAndWait();
    }
    if (!audio.playFile(initialPath)) {
      showNotice(tr(STR_SAM_AUDIO_FAILED));
    } else if (audio.currentIndex() >= 0) {
      selected = audio.currentIndex();
    }
    lastShownSecond = UINT32_MAX;
    lastShownIndex = -2;
    requestUpdate();
    return;
  }
  if (!notice.empty() && static_cast<long>(millis() - noticeUntil) >= 0) {
    notice.clear();
    requestUpdate();
  }
  const uint32_t second = audio.positionMs() / 1000;
  if (audio.state() != lastShownState || audio.currentIndex() != lastShownIndex ||
      (audio.isPlaying() && second != lastShownSecond)) {
    if (audio.kind() == sam::PlayKind::Music && audio.currentIndex() >= 0 &&
        audio.currentIndex() != lastShownIndex) {
      selected = audio.currentIndex();
    }
    lastShownState = audio.state();
    lastShownIndex = audio.currentIndex();
    lastShownSecond = second;
    requestUpdate();
  }

  const Layout layout = layoutFor(renderer);
  // Swipe up/down pages the track list (v2.3).
  {
    const auto swipe = mappedInput.wasSwipe();
    const int count = static_cast<int>(audio.tracks().size());
    if (count > 0 && (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down)) {
      const int delta = swipe == MappedInputManager::SwipeDir::Up ? layout.visibleRows : -layout.visibleRows;
      selected = std::clamp(selected + delta, 0, count - 1);
      requestUpdate();
      return;
    }
  }
  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    for (int i = 0; i < 4; ++i) {
      if (!inRect(tapX, tapY, layout.controls[i])) continue;
      switch (i) {
        case 0:  // v2.2: play/pause and previous swapped positions
          if (audio.state() == sam::PlayState::Idle && !audio.tracks().empty()) {
            playSelected();
          } else {
            audio.togglePlayPause();
          }
          break;
        case 1:
          if (!audio.previousTrack()) showNotice(tr(STR_SAM_AUDIO_FAILED));
          break;
        case 2:
          if (!audio.nextTrack(true)) showNotice(tr(STR_SAM_AUDIO_FAILED));
          break;
        default:
          audio.stopPlayback();
          break;
      }
      lastShownSecond = UINT32_MAX;
      requestUpdate();
      return;
    }
    if (inRect(tapX, tapY, layout.volMinus)) {
      audio.volumeStep(-1);
      requestUpdate();
      return;
    }
    if (inRect(tapX, tapY, layout.volPlus)) {
      audio.volumeStep(+1);
      requestUpdate();
      return;
    }
    if (inRect(tapX, tapY, layout.loopButton)) {
      audio.cycleLoopMode();
      requestUpdate();
      return;
    }
    if (tapY >= layout.listTop) {
      const int row = (tapY - layout.listTop) / kRowHeight;
      const int index = scrollTop + row;
      if (row < layout.visibleRows && index < static_cast<int>(audio.tracks().size())) {
        if (index == audio.currentIndex() && audio.kind() == sam::PlayKind::Music &&
            audio.state() != sam::PlayState::Idle) {
          audio.togglePlayPause();
          requestUpdate();
        } else {
          selected = index;
          playSelected();
        }
        return;
      }
    }
  }

  const int count = static_cast<int>(audio.tracks().size());
  if (count > 0) {
    buttonNavigator.onNext([this, count] {
      selected = ButtonNavigator::nextIndex(selected, count);
      requestUpdate();
    });
    buttonNavigator.onPrevious([this, count] {
      selected = ButtonNavigator::previousIndex(selected, count);
      requestUpdate();
    });
  }
  // Physical volume keys are Up/Down on this board; Left/Right change track.
  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    audio.volumeStep(+1);
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    audio.volumeStep(-1);
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    if (!audio.previousTrack()) showNotice(tr(STR_SAM_AUDIO_FAILED));
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    if (!audio.nextTrack(true)) showNotice(tr(STR_SAM_AUDIO_FAILED));
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (audio.kind() == sam::PlayKind::Music && selected == audio.currentIndex() &&
        audio.state() != sam::PlayState::Idle) {
      audio.togglePlayPause();
      requestUpdate();
    } else {
      playSelected();
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    // Pushed over the file browser: pop back to its exact folder/selection.
    // From Apps: replace with Apps. Either way music keeps playing.
    if (returnToCaller) {
      activityManager.popActivity();
    } else {
      activityManager.goToApps();
    }
  }
}

void MusicActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_MUSIC));
  auto& audio = sam::SamAudio::instance();
  const Layout layout = layoutFor(renderer);
  ensureSelectedVisible(layout.visibleRows);

  // Now-playing card
  const Rect& card = layout.nowCard;
  renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 12, true);
  const bool hasCurrent = audio.kind() == sam::PlayKind::Music && audio.currentIndex() >= 0;
  const std::string title = hasCurrent ? audio.currentName() : std::string(tr(STR_SAM_MUSIC_EMPTY));
  const std::string shownTitle = renderer.truncatedText(UI_12_FONT_ID, title.c_str(), card.width - 36,
                                                        EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, card.x + 18, card.y + 26, shownTitle.c_str(), true, EpdFontFamily::BOLD);
  char stateText[128];
  if (hasCurrent) {
    char pos[16], dur[16], count[32];
    formatTime(audio.positionMs(), pos, sizeof(pos));
    snprintf(count, sizeof(count), tr(STR_SAM_TRACK_COUNT), static_cast<unsigned>(audio.tracks().size()));
    if (audio.durationMs() > 0) {
      formatTime(audio.durationMs(), dur, sizeof(dur));
      snprintf(stateText, sizeof(stateText), "%s · %s / %s · %s",
               audio.isPlaying() ? tr(STR_SAM_PLAYING) : tr(STR_SAM_PAUSED), pos, dur, count);
    } else {
      snprintf(stateText, sizeof(stateText), "%s · %s · %s",
               audio.isPlaying() ? tr(STR_SAM_PLAYING) : tr(STR_SAM_PAUSED), pos, count);
    }
  } else if (!audio.tracks().empty()) {
    // Found count + where the scan looked, so a missing file is debuggable
    // from the screen instead of looking like the folder was ignored.
    char count[32];
    snprintf(count, sizeof(count), tr(STR_SAM_TRACK_COUNT), static_cast<unsigned>(audio.tracks().size()));
    snprintf(stateText, sizeof(stateText), "%s · SD /music", count);
  } else {
    snprintf(stateText, sizeof(stateText), "%s", tr(STR_SAM_MUSIC_EMPTY_HINT));
  }
  const std::string shownState = renderer.truncatedText(SMALL_FONT_ID, stateText, card.width - 36);
  renderer.drawText(SMALL_FONT_ID, card.x + 18, card.y + 78, shownState.c_str());
  const Rect bar{card.x + 18, card.y + card.height - 28, card.width - 36, 10};
  renderer.drawRoundedRect(bar.x, bar.y, bar.width, bar.height, 2, 5, true);
  if (hasCurrent && audio.durationMs() > 0) {
    const int filled = static_cast<int>(std::min<uint32_t>(audio.positionMs(), audio.durationMs()) *
                                        static_cast<uint32_t>(bar.width - 4) / audio.durationMs());
    if (filled > 0) renderer.fillRect(bar.x + 2, bar.y + 2, filled, bar.height - 4, true);
  }

  const char* controlLabels[4] = {audio.isPlaying() ? tr(STR_SAM_PAUSE) : tr(STR_SAM_PLAY),
                                  tr(STR_SAM_PREV_TRACK), tr(STR_SAM_NEXT_TRACK), tr(STR_SAM_STOP)};
  for (int i = 0; i < 4; ++i) drawButton(renderer, layout.controls[i], controlLabels[i], i == 0);
  drawButton(renderer, layout.volMinus, "-", false);
  drawButton(renderer, layout.volPlus, "+", false);
  char volText[32];
  snprintf(volText, sizeof(volText), tr(STR_SAM_VOLUME), static_cast<unsigned>(audio.volume()));
  drawButton(renderer, layout.volLabel, volText, false);
  const char* loopLabel = audio.loopMode() == sam::LoopMode::Sequential   ? tr(STR_SAM_LOOP_SEQUENTIAL)
                          : audio.loopMode() == sam::LoopMode::LoopOne    ? tr(STR_SAM_LOOP_ONE)
                          : audio.loopMode() == sam::LoopMode::Shuffle    ? tr(STR_SAM_LOOP_SHUFFLE)
                                                                          : tr(STR_SAM_LOOP_ALL);
  drawButton(renderer, layout.loopButton, loopLabel, false);

  // Track list panel filling the middle of the screen.
  const auto& tracks = audio.tracks();
  renderer.drawRoundedRect(layout.listPanel.x, layout.listPanel.y, layout.listPanel.width, layout.listPanel.height, 1,
                           12, true);
  if (tracks.empty()) {
    const char* empty = tr(STR_SAM_MUSIC_EMPTY);
    const int ew = renderer.getTextWidth(UI_12_FONT_ID, empty, EpdFontFamily::BOLD);
    const int midY = layout.listPanel.y + layout.listPanel.height / 2;
    renderer.drawText(UI_12_FONT_ID, layout.listPanel.x + (layout.listPanel.width - ew) / 2, midY - 34, empty, true,
                      EpdFontFamily::BOLD);
    const std::string hint = renderer.truncatedText(SMALL_FONT_ID, tr(STR_SAM_MUSIC_EMPTY_HINT),
                                                    layout.listPanel.width - 36);
    const int hw = renderer.getTextWidth(SMALL_FONT_ID, hint.c_str());
    renderer.drawText(SMALL_FONT_ID, layout.listPanel.x + (layout.listPanel.width - hw) / 2, midY + 6, hint.c_str());
    // Every place the scan actually looked (folder name case does not
    // matter, subfolders are included, root files count too).
    const char* paths = "/music · /Music · SD /";
    const int pw = renderer.getTextWidth(SMALL_FONT_ID, paths);
    renderer.drawText(SMALL_FONT_ID, layout.listPanel.x + (layout.listPanel.width - pw) / 2, midY + 40, paths);
  }
  for (int row = 0; row < layout.visibleRows; ++row) {
    const int index = scrollTop + row;
    if (index >= static_cast<int>(tracks.size())) break;
    const Rect rect{kMargin + 8, layout.listTop + row * kRowHeight, sw - 2 * kMargin - 16, kRowHeight - 8};
    const bool isCurrent = hasCurrent && index == audio.currentIndex();
    const bool isSelected = index == selected;
    if (isCurrent) {
      renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
    } else if (isSelected) {
      renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 3, 10, true);
    } else {
      renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 1, 10, true);
    }
    char prefix[16];
    snprintf(prefix, sizeof(prefix), "%d.", index + 1);
    const bool black = !isCurrent;
    renderer.drawText(SMALL_FONT_ID, rect.x + 14, rect.y + 18, prefix, black);
    const std::string name = renderer.truncatedText(UI_10_FONT_ID, tracks[index].name.c_str(), rect.width - 90);
    renderer.drawText(UI_10_FONT_ID, rect.x + 58, rect.y + 16, name.c_str(), black);
    if (isCurrent) {
      const char* mark = audio.isPlaying() ? ">" : "||";
      const int mw = renderer.getTextWidth(SMALL_FONT_ID, mark);
      renderer.drawText(SMALL_FONT_ID, rect.x + rect.width - 14 - mw, rect.y + 18, mark, black);
    }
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
