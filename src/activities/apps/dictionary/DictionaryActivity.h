#pragma once
// SamOS dictionary: Chinese (MOE, Zhuyin + definitions) and English
// (ECDICT, IPA + Chinese definitions) lookup from the SD data pack,
// plus the vocabulary book. English results also get an offline
// pronunciation button when the SD pronunciation pack holds a clip
// for the word (sam::SamPron; played through SamAudio). Data layer:
// src/sam/SamData.
#include <cstdint>
#include <string>
#include <vector>

#include "activities/Activity.h"
#include "sam/SamData.h"
#include "util/ButtonNavigator.h"

class DictionaryActivity final : public Activity {
 public:
  DictionaryActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  enum class View : uint8_t { Home, Result, VocabList, VocabDetail };
  // Home focus rows: search box, vocabulary entry.
  static constexpr int kHomeRows = 2;

  ButtonNavigator buttonNavigator;
  View view = View::Home;
  int homeSelected = 0;
  std::string query;
  bool hasResult = false;
  bool lookupFailed = false;
  sam::DictEntry result;
  std::vector<std::string> resultLines;
  int resultScroll = 0;
  bool sdData = false;
  bool pronPack = false;       // pronunciation pack present on card
  bool resultHasPron = false;  // clip available for the current result
  bool vocabHasPron = false;   // clip available for the vocab detail
  std::string notice;
  unsigned long noticeUntil = 0;

  sam::SamVocab vocab;
  int vocabSelected = 0;
  int vocabDetailIndex = -1;
  std::vector<std::string> vocabLines;
  int vocabDetailScroll = 0;

  void openSearch();
  void doLookup(const std::string& word);
  void playPronunciation(const std::string& head);
  void openVocabDetail();
  // Layout geometry shared by render() and loop() so drawn controls
  // and their hit regions cannot drift apart. All views lay out over
  // the full content band between the header and the button hints.
  int contentTop() const;
  int contentBottom() const;
  int homeInfoLineCount() const;
  Rect homeCard(int index) const;
  Rect homeInfoPanel() const;
  Rect vocabListPanel() const;
  int vocabVisibleRows() const;
  int vocabPageStart() const;
  Rect vocabRowRect(int visibleIndex) const;
  int definitionTop() const;
  int metaLineCount() const;
  int definitionVisibleLines() const;
  Rect pronButton(bool withPron) const;
  Rect primaryButton(bool withPron) const;
  void drawButtonLabel(const Rect& button, const char* text, bool black) const;
  void drawEntryHeader(const std::string& head, const std::string& reading) const;
  void drawDefinition(const std::vector<std::string>& lines, int scroll) const;
  void drawMetaLines(const char* first, const char* second, int totalLines, int scroll) const;
  void wrapResult();
  void showNotice(std::string text);
  void renderHome();
  void renderResult();
  void renderVocabList();
  void renderVocabDetail();
};
