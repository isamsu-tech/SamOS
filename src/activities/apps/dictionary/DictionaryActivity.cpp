#ifdef SAMOS_PRODUCT
#include "DictionaryActivity.h"

#include <HalDisplay.h>
#include <I18n.h>
#include <Logging.h>

#include <algorithm>
#include <cstdio>

#include "activities/util/KeyboardEntryActivity.h"
#include "components/SamSpeakerIcon.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "sam/SamAudio.h"

namespace {
// SamOS v1.6 layout: the dictionary screens used to stack two 64px rows
// (and, in the vocab list, a title+subtitle squeezed into the generic
// list row) at the top of the 480x800 portrait, leaving most of the
// height blank and letting subtitle ink press against the row borders.
// Every view now derives its geometry from the full content band
// (below the header, above the button hints) through the helpers on
// DictionaryActivity, shared by render() and loop() so drawn controls
// and hit regions cannot drift apart. Text is one size up from before
// (titles/headwords UI_12 bold, subtitles/reading UI_10, definitions
// UI_12) and line pitches add explicit leading on top of
// getLineHeight(): that call reports the Latin face's advance (29px
// for UI_12 at the medium system size) while the CJK fallback ink is
// taller (~34px), so pitch = lineHeight + leading is what keeps
// consecutive Chinese lines and row borders apart at every system
// font size (small/medium/large/extra-large all rebind these ids).
constexpr int kMargin = 24;
constexpr int kGap = 16;
// INX sets verticalSpacing = 0, so content would sit flush against the
// header divider without this (same fix as Music/Recorder).
constexpr int kHeaderGap = 20;
constexpr int kButtonHeight = 64;
constexpr int kButtonGap = 12;

bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

// Vertical pitch for one line of `fontId`, including leading.
int linePitch(const GfxRenderer& renderer, int fontId, int leading) {
  return renderer.getLineHeight(fontId) + leading;
}
int titlePitch(const GfxRenderer& renderer) { return linePitch(renderer, UI_12_FONT_ID, 14); }
int bodyPitch(const GfxRenderer& renderer) { return linePitch(renderer, UI_10_FONT_ID, 12); }

// Greedy codepoint wrap (definitions are mostly unspaced Chinese, so
// the word-based GfxRenderer::wrappedText would truncate them).
void wrapDefinition(const GfxRenderer& renderer, const std::string& text, int fontId, int maxWidth,
                    std::vector<std::string>& lines) {
  lines.clear();
  std::string line;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t next = pos + 1;
    while (next < text.size() && (static_cast<unsigned char>(text[next]) & 0xC0) == 0x80) ++next;
    const std::string ch = text.substr(pos, next - pos);
    if (ch == "\n") {
      lines.push_back(line);
      line.clear();
    } else if (!line.empty() && renderer.getTextWidth(fontId, (line + ch).c_str()) > maxWidth) {
      lines.push_back(line);
      line = ch;
    } else {
      line += ch;
    }
    pos = next;
    if (lines.size() > 200) break;
  }
  if (!line.empty()) lines.push_back(line);
}

// Pronunciation button: the shared solid-speaker glyph (same drawing as
// the home vocab card) left of the label, the pair centred as a group.
void drawPronounceButton(const GfxRenderer& renderer, const Rect& button, const char* text) {
  renderer.drawRoundedRect(button.x, button.y, button.width, button.height, 2, 12, true);
  constexpr int kIconSize = 36;
  constexpr int kIconGap = 10;
  const std::string shown = renderer.truncatedText(UI_12_FONT_ID, text, button.width - 24 - kIconSize - kIconGap);
  const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, shown.c_str());
  const int x = button.x + (button.width - kIconSize - kIconGap - textWidth) / 2;
  samDrawSpeakerIcon(renderer, Rect{x, button.y + (button.height - kIconSize) / 2, kIconSize, kIconSize});
  const int y = button.y + (button.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2;
  renderer.drawText(UI_12_FONT_ID, x + kIconSize + kIconGap, y, shown.c_str(), true);
}
}  // namespace

DictionaryActivity::DictionaryActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("Dictionary", renderer, mappedInput) {}

void DictionaryActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  view = View::Home;
  homeSelected = 0;
  vocab.load();
  sdData = sam::SamDict::sdDataAvailable();
  pronPack = sam::SamPron::packAvailable();
  requestUpdate();
}

void DictionaryActivity::onExit() {
  if (vocab.dirty()) vocab.save();
  Activity::onExit();
}

void DictionaryActivity::showNotice(std::string text) {
  notice = std::move(text);
  noticeUntil = millis() + 2500;
  requestUpdate();
}

void DictionaryActivity::openSearch() {
  startActivityForResultWith<KeyboardEntryActivity>(
      [this](const ActivityResult& activityResult) {
        if (activityResult.isCancelled) return;
        const std::string word = std::get<KeyboardResult>(activityResult.data).text;
        if (!word.empty()) doLookup(word);
      },
      tr(STR_SAM_DICTIONARY), query, 64, InputType::Text);
}

void DictionaryActivity::doLookup(const std::string& word) {
  query = word;
  hasResult = sam::SamDict::lookup(word, result);
  lookupFailed = !hasResult;
  if (!sam::SamDict::isEnglishWord(word) && (!hasResult || !result.english)) {
    // Chinese -> English: reverse-match against ECDICT's Chinese
    // glosses. Try the raw query first when it differs from the MOE
    // headword (the prefix fallback may have trimmed it to a shorter
    // word), then the headword itself; with no MOE entry at all, the
    // query and its Traditional form (ECDICT glosses are Traditional)
    // still get a chance instead of a bare not-found. The English
    // section goes FIRST in the definition: appended after a long
    // MOE definition it sat below the fold, which read as "Chinese
    // only" -- and a no-match / missing-pack line is shown explicitly
    // for the same reason (v3.50 failures were silent). Riding in the
    // definition keeps the result page, vocabulary entry and home
    // review card carrying the equivalents with no format change.
    std::vector<std::string> candidates;
    if (!hasResult || result.head != word) candidates.push_back(word);
    if (hasResult && !result.head.empty()) candidates.push_back(result.head);
    if (!hasResult) {
      const std::string traditional = sam::convertForDisplay(word, 1);
      if (traditional != word) candidates.push_back(traditional);
    }
    std::vector<sam::DictEntry> matches;
    sam::SamDict::ReverseStatus status = sam::SamDict::ReverseStatus::NoMatch;
    for (const auto& candidate : candidates) {
      if (sam::SamDict::lookupEnglishForChinese(candidate, matches, 6, &status) > 0) break;
      if (status == sam::SamDict::ReverseStatus::PackMissing ||
          status == sam::SamDict::ReverseStatus::PackUnreadable) {
        break;  // rescanning cannot fix a missing/unreadable pack
      }
    }
    std::string section = tr(STR_SAM_DICT_ENGLISH_MATCH);
    if (!matches.empty()) {
      for (const auto& match : matches) {
        section += "\n" + match.head;
        if (!match.reading.empty()) section += " " + match.reading;
        if (!match.pos.empty()) section += "  " + match.pos;
      }
    } else {
      section += "\n";
      section += status == sam::SamDict::ReverseStatus::NoMatch ? tr(STR_SAM_DICT_NOT_FOUND)
                                                                 : tr(STR_SAM_DICT_NO_DATA);
    }
    if (hasResult) {
      result.definition = section + "\n\n" + result.definition;
    } else if (!matches.empty()) {
      result = sam::DictEntry{};
      result.head = word;
      result.definition = section;
      result.reverseOnly = true;
      hasResult = true;
      lookupFailed = false;
    }
  }
  resultHasPron = hasResult && result.english && sam::SamPron::has(result.head);
  resultScroll = 0;
  wrapResult();
  view = View::Result;
  requestUpdate();
}

void DictionaryActivity::playPronunciation(const std::string& head) {
  auto& audio = sam::SamAudio::instance();
  // A clip is under ~1.5 s; ignore repeat taps while one is playing
  // instead of power-cycling the audio module (stop + ~700 ms wake)
  // for every tap. Once it ends, the next tap replays it.
  if (audio.state() == sam::PlayState::Playing && audio.kind() == sam::PlayKind::Recording &&
      audio.currentName() == "pron_tmp") {
    return;
  }
  // Stop first: extractToTemp rewrites the temp MP3, which must not
  // happen under a decoder still reading it, and pronunciation
  // preempts music anyway. (Recording in progress: playPath refuses
  // below and the failure notice shows; nothing is stopped here
  // because recording is not a PlayState.)
  if (audio.state() != sam::PlayState::Idle) audio.stopPlayback();
  const std::string path = sam::SamPron::extractToTemp(head);
  // PlayKind::Recording: a one-shot clip that must not advance the
  // music playlist when it ends (SamAudio::update stops non-music
  // kinds). Pronunciation preempts music and does not resume it.
  // minVolume 40: audible even when the music volume is 0, like the
  // Pomodoro alert tone; the saved volume setting is untouched.
  if (path.empty()) {
    // Data-side failure, distinct from a speaker failure below: no pack
    // installed, this word has no clip, or the clip could not be copied
    // out (pack/word both present but extract failed).
    if (!sam::SamPron::packAvailable()) {
      showNotice(tr(STR_SAM_DICT_NO_PRON_PACK));
    } else if (!sam::SamPron::has(head)) {
      showNotice(tr(STR_SAM_DICT_NO_PRON_WORD));
    } else {
      showNotice(tr(STR_SAM_DICT_PRON_FAILED));
    }
  } else if (!audio.playPath(path, sam::PlayKind::Recording, -1, 40)) {
    showNotice(tr(STR_SAM_DICT_PRON_FAILED));
  }
}

void DictionaryActivity::openVocabDetail() {
  vocabDetailIndex = vocabSelected;
  vocabHasPron = false;
  vocabLines.clear();
  vocabDetailScroll = 0;
  if (vocabDetailIndex >= 0 && vocabDetailIndex < static_cast<int>(vocab.entries().size())) {
    const auto& entry = vocab.entries()[vocabDetailIndex];
    vocabHasPron = sam::SamDict::isEnglishWord(entry.head) && sam::SamPron::has(entry.head);
    wrapDefinition(renderer, entry.definition, UI_12_FONT_ID,
                   renderer.getScreenWidth() - 2 * kMargin, vocabLines);
  }
  view = View::VocabDetail;
  requestUpdate();
}

// ---- Shared layout geometry -------------------------------------------

int DictionaryActivity::contentTop() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  return metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + kHeaderGap;
}

int DictionaryActivity::contentBottom() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  return renderer.getScreenHeight() - metrics.buttonHintsHeight - 12;
}

int DictionaryActivity::homeInfoLineCount() const {
  // Dictionary sources (or the no-data warning) plus the pronunciation
  // pack warning when the pack is absent.
  return (sdData ? 2 : 1) + (pronPack ? 0 : 1);
}

Rect DictionaryActivity::homeInfoPanel() const {
  const int height = 40 + homeInfoLineCount() * bodyPitch(renderer);
  return Rect{kMargin, contentBottom() - height, renderer.getScreenWidth() - 2 * kMargin, height};
}

Rect DictionaryActivity::homeCard(int index) const {
  const int top = contentTop();
  const int cardsBottom = homeInfoPanel().y - kGap;
  const int cardHeight = (cardsBottom - top - kGap) / kHomeRows;
  return Rect{kMargin, top + index * (cardHeight + kGap), renderer.getScreenWidth() - 2 * kMargin,
              cardHeight};
}

Rect DictionaryActivity::vocabListPanel() const {
  const int top = contentTop();
  // Reserve one body line under the panel for the position indicator.
  const int footerHeight = bodyPitch(renderer) + 8;
  return Rect{kMargin, top, renderer.getScreenWidth() - 2 * kMargin,
              contentBottom() - footerHeight - top};
}

int DictionaryActivity::vocabVisibleRows() const {
  // Minimum row: title line + reading line + vertical padding. The
  // actual step stretches to fill the panel (see vocabRowRect), so a
  // short list still spreads over the full height instead of packing
  // at the top.
  const int minRowHeight = titlePitch(renderer) + 6 + bodyPitch(renderer) + 22;
  return std::max(1, vocabListPanel().height / minRowHeight);
}

int DictionaryActivity::vocabPageStart() const {
  const int visible = vocabVisibleRows();
  return std::max(0, vocabSelected) / visible * visible;
}

Rect DictionaryActivity::vocabRowRect(int visibleIndex) const {
  const Rect panel = vocabListPanel();
  const int step = panel.height / vocabVisibleRows();
  return Rect{panel.x, panel.y + visibleIndex * step, panel.width, step};
}

int DictionaryActivity::definitionTop() const {
  // Headword line, reading line, divider, then the definition.
  return contentTop() + titlePitch(renderer) + 4 + bodyPitch(renderer) + 26;
}

int DictionaryActivity::metaLineCount() const {
  // Result: source line. Vocab detail: reviewed-count line. Either
  // gains a pronunciation note line for an English word with no clip.
  const bool englishNoPron = view == View::Result
                                 ? (hasResult && result.english && !resultHasPron)
                                 : (vocabDetailIndex >= 0 &&
                                    vocabDetailIndex < static_cast<int>(vocab.entries().size()) &&
                                    sam::SamDict::isEnglishWord(vocab.entries()[vocabDetailIndex].head) &&
                                    !vocabHasPron);
  return 1 + (englishNoPron ? 1 : 0);
}

int DictionaryActivity::definitionVisibleLines() const {
  const int metaTop = pronButton(true).y - 14 - metaLineCount() * bodyPitch(renderer);
  const int area = metaTop - 12 - definitionTop();
  return std::max(1, area / titlePitch(renderer));
}

Rect DictionaryActivity::pronButton(bool withPron) const {
  const int width = (renderer.getScreenWidth() - 2 * kMargin - kButtonGap) / 2;
  return Rect{kMargin, contentBottom() - kButtonHeight, withPron ? width : 0, kButtonHeight};
}

Rect DictionaryActivity::primaryButton(bool withPron) const {
  const int fullWidth = renderer.getScreenWidth() - 2 * kMargin;
  if (!withPron) {
    return Rect{kMargin, contentBottom() - kButtonHeight, fullWidth, kButtonHeight};
  }
  const int width = (fullWidth - kButtonGap) / 2;
  return Rect{kMargin + width + kButtonGap, contentBottom() - kButtonHeight,
              fullWidth - width - kButtonGap, kButtonHeight};
}

void DictionaryActivity::drawButtonLabel(const Rect& button, const char* text, bool black) const {
  // drawCenteredText centers on the whole screen; half-width buttons
  // need centering within their own rect.
  const std::string shown = renderer.truncatedText(UI_12_FONT_ID, text, button.width - 24);
  const int x = button.x + (button.width - renderer.getTextWidth(UI_12_FONT_ID, shown.c_str())) / 2;
  const int y = button.y + (button.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2;
  renderer.drawText(UI_12_FONT_ID, x, y, shown.c_str(), black);
}

void DictionaryActivity::wrapResult() {
  resultLines.clear();
  if (!hasResult) return;
  wrapDefinition(renderer, result.definition, UI_12_FONT_ID,
                 renderer.getScreenWidth() - 2 * kMargin, resultLines);
}

void DictionaryActivity::loop() {
  if (!notice.empty() && static_cast<long>(millis() - noticeUntil) >= 0) {
    notice.clear();
    requestUpdate();
  }
  int tapX = 0;
  int tapY = 0;
  const bool tapped = mappedInput.wasScreenTapped(tapX, tapY);

  switch (view) {
    case View::Home: {
      if (tapped) {
        for (int i = 0; i < kHomeRows; ++i) {
          if (inRect(tapX, tapY, homeCard(i))) {
            homeSelected = i;
            if (i == 0) {
              openSearch();
            } else {
              view = View::VocabList;
              vocabSelected = 0;
              requestUpdate();
            }
            return;
          }
        }
      }
      buttonNavigator.onNext([this] {
        homeSelected = ButtonNavigator::nextIndex(homeSelected, kHomeRows);
        requestUpdate();
      });
      buttonNavigator.onPrevious([this] {
        homeSelected = ButtonNavigator::previousIndex(homeSelected, kHomeRows);
        requestUpdate();
      });
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        if (homeSelected == 0) {
          openSearch();
        } else {
          view = View::VocabList;
          vocabSelected = 0;
          requestUpdate();
        }
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        activityManager.goToApps();
      }
      break;
    }
    case View::Result: {
      const int visibleLines = definitionVisibleLines();
      const int maxScroll = std::max(0, static_cast<int>(resultLines.size()) - visibleLines);
      if (tapped) {
        if (hasResult && resultHasPron && inRect(tapX, tapY, pronButton(true))) {
          playPronunciation(result.head);
          return;
        }
        const Rect addButton = primaryButton(resultHasPron);
        if (hasResult && inRect(tapX, tapY, addButton)) {
          if (vocab.contains(result.head)) {
            showNotice(tr(STR_SAM_DICT_ALREADY));
          } else if (vocab.add(result, sam::nowUnix())) {
            vocab.save();
            vocab.clearDirty();
            showNotice(tr(STR_SAM_DICT_ADDED));
          }
          return;
        }
        if (tapY < renderer.getScreenHeight() / 2) {
          resultScroll = std::max(0, resultScroll - visibleLines);
        } else {
          resultScroll = std::min(maxScroll, resultScroll + visibleLines);
        }
        requestUpdate();
        return;
      }
      buttonNavigator.onNext([this, maxScroll] {
        resultScroll = std::min(maxScroll, resultScroll + 4);
        requestUpdate();
      });
      buttonNavigator.onPrevious([this] {
        resultScroll = std::max(0, resultScroll - 4);
        requestUpdate();
      });
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && hasResult) {
        if (vocab.contains(result.head)) {
          showNotice(tr(STR_SAM_DICT_ALREADY));
        } else if (vocab.add(result, sam::nowUnix())) {
          vocab.save();
          vocab.clearDirty();
          showNotice(tr(STR_SAM_DICT_ADDED));
        }
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        view = View::Home;
        requestUpdate();
      }
      break;
    }
    case View::VocabList: {
      const int count = static_cast<int>(vocab.entries().size());
      if (count > 0 && tapped) {
        const int start = vocabPageStart();
        const int visible = vocabVisibleRows();
        for (int row = 0; row < visible && start + row < count; ++row) {
          if (inRect(tapX, tapY, vocabRowRect(row))) {
            vocabSelected = start + row;
            openVocabDetail();
            return;
          }
        }
      }
      if (count > 0) {
        const auto swipe = mappedInput.wasSwipe();
        if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
          const int pageItems = vocabVisibleRows();
          const int next = swipe == MappedInputManager::SwipeDir::Up
                               ? ButtonNavigator::nextPageIndex(vocabSelected, count, pageItems)
                               : ButtonNavigator::previousPageIndex(vocabSelected, count, pageItems);
          if (next != vocabSelected) {
            vocabSelected = next;
            requestUpdate();
          }
          return;
        }
        buttonNavigator.onNext([this, count] {
          vocabSelected = ButtonNavigator::nextIndex(vocabSelected, count);
          requestUpdate();
        });
        buttonNavigator.onPrevious([this, count] {
          vocabSelected = ButtonNavigator::previousIndex(vocabSelected, count);
          requestUpdate();
        });
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && count > 0) {
        openVocabDetail();
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        view = View::Home;
        requestUpdate();
      }
      break;
    }
    case View::VocabDetail: {
      const int visibleLines = definitionVisibleLines();
      const int maxScroll = std::max(0, static_cast<int>(vocabLines.size()) - visibleLines);
      if (tapped) {
        if (vocabHasPron && vocabDetailIndex >= 0 &&
            vocabDetailIndex < static_cast<int>(vocab.entries().size()) &&
            inRect(tapX, tapY, pronButton(true))) {
          playPronunciation(vocab.entries()[vocabDetailIndex].head);
          return;
        }
        const Rect deleteButton = primaryButton(vocabHasPron);
        if (inRect(tapX, tapY, deleteButton) && vocabDetailIndex >= 0) {
          vocab.removeAt(static_cast<size_t>(vocabDetailIndex));
          vocab.save();
          vocab.clearDirty();
          vocabSelected = std::max(0, std::min(vocabSelected, static_cast<int>(vocab.entries().size()) - 1));
          view = View::VocabList;
          showNotice(tr(STR_SAM_VOCAB_DELETED));
          return;
        }
        if (tapY < renderer.getScreenHeight() / 2) {
          vocabDetailScroll = std::max(0, vocabDetailScroll - visibleLines);
        } else {
          vocabDetailScroll = std::min(maxScroll, vocabDetailScroll + visibleLines);
        }
        requestUpdate();
        return;
      }
      buttonNavigator.onNext([this, maxScroll] {
        vocabDetailScroll = std::min(maxScroll, vocabDetailScroll + 4);
        requestUpdate();
      });
      buttonNavigator.onPrevious([this] {
        vocabDetailScroll = std::max(0, vocabDetailScroll - 4);
        requestUpdate();
      });
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && vocabDetailIndex >= 0) {
        vocab.removeAt(static_cast<size_t>(vocabDetailIndex));
        vocab.save();
        vocab.clearDirty();
        vocabSelected = std::max(0, std::min(vocabSelected, static_cast<int>(vocab.entries().size()) - 1));
        view = View::VocabList;
        showNotice(tr(STR_SAM_VOCAB_DELETED));
      } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        view = View::VocabList;
        requestUpdate();
      }
      break;
    }
  }
}

void DictionaryActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  switch (view) {
    case View::Home:
      renderHome();
      break;
    case View::Result:
      renderResult();
      break;
    case View::VocabList:
      renderVocabList();
      break;
    case View::VocabDetail:
      renderVocabDetail();
      break;
  }
  if (!notice.empty()) {
    // Toast just above the bottom button row, clear of the hints.
    const int height = 52;
    const int y = contentBottom() - kButtonHeight - 8 - height;
    renderer.fillRect(0, y, renderer.getScreenWidth(), height, true);
    const std::string shown =
        renderer.truncatedText(UI_12_FONT_ID, notice.c_str(), renderer.getScreenWidth() - 2 * kMargin);
    renderer.drawCenteredText(UI_12_FONT_ID,
                              y + (height - renderer.getLineHeight(UI_12_FONT_ID)) / 2 - 2, shown.c_str(),
                              false);
  }
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

void DictionaryActivity::renderHome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_DICTIONARY));
  const char* titles[kHomeRows] = {tr(STR_SEARCH), tr(STR_SAM_VOCAB_TITLE)};
  char vocabCount[64];
  snprintf(vocabCount, sizeof(vocabCount), tr(STR_SAM_VOCAB_COUNT),
           static_cast<unsigned>(vocab.entries().size()));
  const char* subtitles[kHomeRows] = {tr(STR_SAM_DICT_SEARCH_HINT), vocabCount};
  const int blockHeight = titlePitch(renderer) + 8 + bodyPitch(renderer);
  for (int i = 0; i < kHomeRows; ++i) {
    const Rect card = homeCard(i);
    const bool selected = i == homeSelected;
    if (selected) {
      renderer.fillRoundedRect(card.x, card.y, card.width, card.height, 12, Color::Black);
    } else {
      renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 12, true);
    }
    const int textX = card.x + 28;
    const int textWidth = card.width - 28 - 56;  // leave room for the chevron
    const int titleY = card.y + (card.height - blockHeight) / 2;
    const std::string title =
        renderer.truncatedText(UI_12_FONT_ID, titles[i], textWidth, EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, textX, titleY, title.c_str(), !selected, EpdFontFamily::BOLD);
    const std::string subtitle = renderer.truncatedText(UI_10_FONT_ID, subtitles[i], textWidth);
    renderer.drawText(UI_10_FONT_ID, textX, titleY + titlePitch(renderer) + 8, subtitle.c_str(),
                      !selected);
    const int chevronX = card.x + card.width - 38;
    const int chevronY = card.y + card.height / 2;
    renderer.drawLine(chevronX, chevronY - 14, chevronX + 14, chevronY, 3, !selected);
    renderer.drawLine(chevronX + 14, chevronY, chevronX, chevronY + 14, 3, !selected);
  }
  // Data-status panel anchoring the bottom of the content band: which
  // dictionaries are installed, or what is missing.
  const Rect panel = homeInfoPanel();
  renderer.drawRoundedRect(panel.x, panel.y, panel.width, panel.height, 1, 12, true);
  const char* lines[3];
  int lineCount = 0;
  if (sdData) {
    lines[lineCount++] = tr(STR_SAM_DICT_SOURCE_MOE);
    lines[lineCount++] = tr(STR_SAM_DICT_SOURCE_ECDICT);
  } else {
    lines[lineCount++] = tr(STR_SAM_DICT_NO_DATA);
  }
  if (!pronPack) lines[lineCount++] = tr(STR_SAM_DICT_NO_PRON_PACK);
  const int linesTop = panel.y + (panel.height - lineCount * bodyPitch(renderer)) / 2;
  for (int i = 0; i < lineCount; ++i) {
    const std::string shown = renderer.truncatedText(UI_10_FONT_ID, lines[i], panel.width - 56);
    renderer.drawText(UI_10_FONT_ID, panel.x + 28, linesTop + i * bodyPitch(renderer), shown.c_str(),
                      true);
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

// Headword + reading + divider shared by the result and vocab-detail
// pages; returns nothing, definition starts at definitionTop().
void DictionaryActivity::drawEntryHeader(const std::string& head, const std::string& reading) const {
  const int top = contentTop();
  const int width = renderer.getScreenWidth() - 2 * kMargin;
  const std::string shownHead =
      renderer.truncatedText(UI_12_FONT_ID, head.c_str(), width, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, kMargin, top, shownHead.c_str(), true, EpdFontFamily::BOLD);
  const int readingY = top + titlePitch(renderer) + 4;
  const std::string shownReading = renderer.truncatedText(UI_10_FONT_ID, reading.c_str(), width);
  renderer.drawText(UI_10_FONT_ID, kMargin, readingY, shownReading.c_str(), true);
  const int dividerY = readingY + bodyPitch(renderer) + 10;
  renderer.drawLine(kMargin, dividerY, kMargin + width - 1, dividerY, 2, true);
}

void DictionaryActivity::drawDefinition(const std::vector<std::string>& lines, int scroll) const {
  const int top = definitionTop();
  const int visible = definitionVisibleLines();
  for (int i = 0; i < visible && scroll + i < static_cast<int>(lines.size()); ++i) {
    renderer.drawText(UI_12_FONT_ID, kMargin, top + i * titlePitch(renderer),
                      lines[scroll + i].c_str(), true);
  }
}

// Meta lines (source / reviewed count, pronunciation note) anchored
// just above the button row, with a scroll position indicator at the
// right of the first line when the definition overflows one page.
void DictionaryActivity::drawMetaLines(const char* first, const char* second, int totalLines,
                                       int scroll) const {
  const int width = renderer.getScreenWidth() - 2 * kMargin;
  const int metaTop = pronButton(true).y - 14 - metaLineCount() * bodyPitch(renderer);
  char indicator[32] = "";
  int indicatorWidth = 0;
  const int visible = definitionVisibleLines();
  if (totalLines > visible) {
    snprintf(indicator, sizeof(indicator), "%d-%d / %d", scroll + 1,
             std::min(scroll + visible, totalLines), totalLines);
    indicatorWidth = renderer.getTextWidth(UI_10_FONT_ID, indicator);
  }
  const std::string shownFirst = renderer.truncatedText(
      UI_10_FONT_ID, first, width - (indicatorWidth > 0 ? indicatorWidth + 16 : 0));
  renderer.drawText(UI_10_FONT_ID, kMargin, metaTop, shownFirst.c_str(), true);
  if (indicatorWidth > 0) {
    renderer.drawText(UI_10_FONT_ID, kMargin + width - indicatorWidth, metaTop, indicator, true);
  }
  if (second != nullptr) {
    const std::string shownSecond = renderer.truncatedText(UI_10_FONT_ID, second, width);
    renderer.drawText(UI_10_FONT_ID, kMargin, metaTop + bodyPitch(renderer), shownSecond.c_str(), true);
  }
}

void DictionaryActivity::renderResult() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_DICTIONARY));
  if (!hasResult) {
    // Center the not-found block in the content band instead of
    // pinning it under the header.
    const int blockHeight = titlePitch(renderer) + 12 + titlePitch(renderer) +
                            (sdData ? 0 : 12 + bodyPitch(renderer));
    int y = contentTop() + (contentBottom() - contentTop() - blockHeight) / 2;
    const std::string shownQuery = renderer.truncatedText(
        UI_12_FONT_ID, query.c_str(), sw - 2 * kMargin, EpdFontFamily::BOLD);
    renderer.drawCenteredText(UI_12_FONT_ID, y, shownQuery.c_str(), true, EpdFontFamily::BOLD);
    y += titlePitch(renderer) + 12;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_SAM_DICT_NOT_FOUND), true);
    if (!sdData) {
      y += titlePitch(renderer) + 12;
      const std::string shown =
          renderer.truncatedText(UI_10_FONT_ID, tr(STR_SAM_DICT_NO_DATA), sw - 2 * kMargin);
      renderer.drawCenteredText(UI_10_FONT_ID, y, shown.c_str(), true);
    }
  } else {
    std::string readingLine = result.reading;
    if (!result.pos.empty()) readingLine += "  " + result.pos;
    drawEntryHeader(result.head, readingLine);
    drawDefinition(resultLines, resultScroll);
    const char* source = result.fromBuiltin ? tr(STR_SAM_DICT_NO_DATA)
                         : (result.english || result.reverseOnly)
                             ? tr(STR_SAM_DICT_SOURCE_ECDICT)
                             : tr(STR_SAM_DICT_SOURCE_MOE);
    const char* pronNote = (result.english && !resultHasPron)
                               ? (pronPack ? tr(STR_SAM_DICT_NO_PRON_WORD) : tr(STR_SAM_DICT_NO_PRON_PACK))
                               : nullptr;
    drawMetaLines(source, pronNote, static_cast<int>(resultLines.size()), resultScroll);
    if (resultHasPron) {
      drawPronounceButton(renderer, pronButton(true), tr(STR_SAM_DICT_PRONOUNCE));
    }
    const Rect addButton = primaryButton(resultHasPron);
    const bool already = vocab.contains(result.head);
    if (already) {
      renderer.drawRoundedRect(addButton.x, addButton.y, addButton.width, addButton.height, 2, 12, true);
      drawButtonLabel(addButton, tr(STR_SAM_DICT_ALREADY), true);
    } else {
      renderer.fillRoundedRect(addButton.x, addButton.y, addButton.width, addButton.height, 12,
                               Color::Black);
      drawButtonLabel(addButton, tr(STR_SAM_DICT_ADD_VOCAB), false);
    }
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void DictionaryActivity::renderVocabList() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_VOCAB_TITLE));
  const int count = static_cast<int>(vocab.entries().size());
  if (count == 0) {
    std::vector<std::string> hintLines;
    wrapDefinition(renderer, tr(STR_SAM_VOCAB_EMPTY_HINT), UI_10_FONT_ID, sw - 2 * kMargin - 32,
                   hintLines);
    // The hint is short; cap it so the centered block stays compact
    // even at the extra-large system size.
    if (hintLines.size() > 2) hintLines.resize(2);
    const int blockHeight =
        titlePitch(renderer) + 16 + static_cast<int>(hintLines.size()) * bodyPitch(renderer);
    int y = contentTop() + (contentBottom() - contentTop() - blockHeight) / 2;
    renderer.drawCenteredText(UI_12_FONT_ID, y, tr(STR_SAM_VOCAB_EMPTY), true, EpdFontFamily::BOLD);
    y += titlePitch(renderer) + 16;
    for (const auto& line : hintLines) {
      renderer.drawCenteredText(UI_10_FONT_ID, y, line.c_str(), true);
      y += bodyPitch(renderer);
    }
  } else {
    const Rect panel = vocabListPanel();
    const int visible = vocabVisibleRows();
    const int start = vocabPageStart();
    renderer.drawRoundedRect(panel.x, panel.y, panel.width, panel.height, 1, 12, true);
    // Separators first so the selection fill can cover its own edges.
    for (int row = 0; row + 1 < visible && start + row + 1 < count; ++row) {
      const Rect rect = vocabRowRect(row);
      renderer.drawLine(panel.x + 24, rect.y + rect.height, panel.x + panel.width - 24,
                        rect.y + rect.height, true);
    }
    const int blockHeight = titlePitch(renderer) + 6 + bodyPitch(renderer);
    for (int row = 0; row < visible && start + row < count; ++row) {
      const int index = start + row;
      const auto& entry = vocab.entries()[index];
      const Rect rect = vocabRowRect(row);
      const bool selected = index == vocabSelected;
      if (selected) {
        renderer.fillRoundedRect(rect.x + 8, rect.y + 6, rect.width - 16, rect.height - 12, 10,
                                 Color::Black);
      }
      const int textX = panel.x + 24;
      const int textY = rect.y + (rect.height - blockHeight) / 2;
      // Reviewed count sits on the headword line, right-aligned; the
      // reading gets the full second line to itself. (Before, reading
      // and count shared one subtitle line and pressed the separator.)
      char reviewed[64];
      snprintf(reviewed, sizeof(reviewed), tr(STR_SAM_VOCAB_REVIEWED),
               static_cast<unsigned>(entry.reviewCount));
      const int reviewedWidth = renderer.getTextWidth(UI_10_FONT_ID, reviewed);
      const int headWidth = panel.width - 48 - reviewedWidth - 16;
      const std::string head =
          renderer.truncatedText(UI_12_FONT_ID, entry.head.c_str(), headWidth, EpdFontFamily::BOLD);
      renderer.drawText(UI_12_FONT_ID, textX, textY, head.c_str(), !selected, EpdFontFamily::BOLD);
      renderer.drawText(UI_10_FONT_ID, panel.x + panel.width - 24 - reviewedWidth,
                        textY + (titlePitch(renderer) - bodyPitch(renderer)) / 2, reviewed, !selected);
      const std::string reading =
          renderer.truncatedText(UI_10_FONT_ID, entry.reading.c_str(), panel.width - 48);
      renderer.drawText(UI_10_FONT_ID, textX, textY + titlePitch(renderer) + 6, reading.c_str(),
                        !selected);
    }
    char position[32];
    snprintf(position, sizeof(position), "%d / %d", vocabSelected + 1, count);
    renderer.drawCenteredText(UI_10_FONT_ID, panel.y + panel.height + 6, position, true);
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void DictionaryActivity::renderVocabDetail() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_VOCAB_TITLE));
  if (vocabDetailIndex >= 0 && vocabDetailIndex < static_cast<int>(vocab.entries().size())) {
    const auto& entry = vocab.entries()[vocabDetailIndex];
    drawEntryHeader(entry.head, entry.reading);
    drawDefinition(vocabLines, vocabDetailScroll);
    char reviewed[64];
    snprintf(reviewed, sizeof(reviewed), tr(STR_SAM_VOCAB_REVIEWED),
             static_cast<unsigned>(entry.reviewCount));
    const char* pronNote =
        (sam::SamDict::isEnglishWord(entry.head) && !vocabHasPron)
            ? (pronPack ? tr(STR_SAM_DICT_NO_PRON_WORD) : tr(STR_SAM_DICT_NO_PRON_PACK))
            : nullptr;
    drawMetaLines(reviewed, pronNote, static_cast<int>(vocabLines.size()), vocabDetailScroll);
    if (vocabHasPron) {
      drawPronounceButton(renderer, pronButton(true), tr(STR_SAM_DICT_PRONOUNCE));
    }
    const Rect deleteButton = primaryButton(vocabHasPron);
    renderer.drawRoundedRect(deleteButton.x, deleteButton.y, deleteButton.width, deleteButton.height, 2,
                             12, true);
    drawButtonLabel(deleteButton, tr(STR_DELETE), true);
  }
  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

#endif  // SAMOS_PRODUCT
