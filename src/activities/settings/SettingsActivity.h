#pragma once
#include <I18n.h>

#include <array>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "activities/UiTabListActivity.h"
#include "components/OptionPopup.h"

enum class SettingType { TOGGLE, ENUM, ACTION, VALUE, STRING };

enum class SettingAction {
  None,
  RemapFrontButtons,
  Bluetooth,
  CustomiseStatusBar,
  ReadingStatsSettings,
  AppVisibility,
  ClockSettings,
  KOReaderSync,
  OPDSBrowser,
  Network,
  ClearCache,
  RestoreSystemSettings,
  CheckForUpdates,
  SdFirmwareUpdate,
  Language,
  DownloadFonts,
  ManageDictionaries,
  TextSettings,
  About,
  Plugins,
  KeyboardLayouts,
  HomeButton,
#ifdef SAMOS_LEGACY_PRODUCT
  SamProfile,
  SamScreenRepair,
  SamGestures,
  SamKeys,
#endif
#ifdef SAMOS_PRODUCT
  SamAlarm,
  SamTouchZones,
  SamPowerOff,
  SamWebDavSync,
#endif
};

struct SettingInfo {
  StrId nameId;
  SettingType type;
  uint8_t CrossPointSettings::* valuePtr = nullptr;
  int8_t CrossPointSettings::* signedValuePtr = nullptr;
  std::vector<StrId> enumValues;
  std::span<const StrId> staticEnumValues;
  std::vector<std::string> enumStringValues;  // runtime alternative to StrId enumValues (for SD card fonts etc.)
  SettingAction action = SettingAction::None;

  struct ValueRange {
    int16_t min;
    int16_t max;
    int16_t step;
  };
  ValueRange valueRange = {};

  const char* key = nullptr;             // JSON API key (nullptr for ACTION types)
  StrId category = StrId::STR_NONE_OPT;  // Category for web UI grouping
  bool obfuscated = false;               // Save/load via base64 obfuscation (passwords)
  bool inTextSettings = false;           // Surfaced in the Text Settings screen; hidden from the flat Reader list
  bool inReadingStatsSettings = false;   // Surfaced in Reading Stats Settings; hidden from the flat Reader list
  bool managedEnumPicker = false;        // Always open a picker; the dynamic setter owns the change lifecycle

  // Direct char[] string fields (for settings stored in CrossPointSettings)
  size_t stringOffset = 0;
  size_t stringMaxLen = 0;

  // Dynamic accessors (for settings stored outside CrossPointSettings, e.g. KOReaderCredentialStore)
  std::function<uint8_t()> valueGetter;
  std::function<void(uint8_t)> valueSetter;
  std::function<std::string()> stringGetter;
  std::function<void(const std::string&)> stringSetter;

  SettingInfo& withObfuscated() {
    obfuscated = true;
    return *this;
  }

  SettingInfo& withTextSettings() {
    inTextSettings = true;
    return *this;
  }

  SettingInfo& withReadingStatsSettings() {
    inReadingStatsSettings = true;
    return *this;
  }

  SettingInfo& withManagedEnumPicker() {
    managedEnumPicker = true;
    return *this;
  }

  std::span<const StrId> enumLabels() const {
    return staticEnumValues.empty() ? std::span<const StrId>(enumValues) : staticEnumValues;
  }

  static SettingInfo Toggle(StrId nameId, uint8_t CrossPointSettings::* ptr, const char* key = nullptr,
                            StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::TOGGLE;
    s.valuePtr = ptr;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo Enum(StrId nameId, uint8_t CrossPointSettings::* ptr, std::vector<StrId> values,
                          const char* key = nullptr, StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::ENUM;
    s.valuePtr = ptr;
    s.enumValues = std::move(values);
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo StaticEnum(StrId nameId, uint8_t CrossPointSettings::* ptr, std::span<const StrId> values,
                                const char* key = nullptr, StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::ENUM;
    s.valuePtr = ptr;
    s.staticEnumValues = values;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo Action(StrId nameId, SettingAction action) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::ACTION;
    s.action = action;
    return s;
  }

  static SettingInfo Value(StrId nameId, uint8_t CrossPointSettings::* ptr, const ValueRange valueRange,
                           const char* key = nullptr, StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::VALUE;
    s.valuePtr = ptr;
    s.valueRange = valueRange;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo SignedValue(StrId nameId, int8_t CrossPointSettings::* ptr, const ValueRange valueRange,
                                 const char* key = nullptr, StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::VALUE;
    s.signedValuePtr = ptr;
    s.valueRange = valueRange;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo String(StrId nameId, const char* ptr, size_t maxLen, const char* key = nullptr,
                            StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::STRING;
    s.stringOffset = (size_t)ptr - (size_t)&SETTINGS;
    s.stringMaxLen = maxLen;
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo DynamicEnum(StrId nameId, std::vector<StrId> values, std::function<uint8_t()> getter,
                                 std::function<void(uint8_t)> setter, const char* key = nullptr,
                                 StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::ENUM;
    s.enumValues = std::move(values);
    s.valueGetter = std::move(getter);
    s.valueSetter = std::move(setter);
    s.key = key;
    s.category = category;
    return s;
  }

  static SettingInfo DynamicString(StrId nameId, std::function<std::string()> getter,
                                   std::function<void(const std::string&)> setter, const char* key = nullptr,
                                   StrId category = StrId::STR_NONE_OPT) {
    SettingInfo s;
    s.nameId = nameId;
    s.type = SettingType::STRING;
    s.stringGetter = std::move(getter);
    s.stringSetter = std::move(setter);
    s.key = key;
    s.category = category;
    return s;
  }
};

class SettingsActivity final : public UiTabListActivity {
  int selectedCategoryIndex = 0;  // Currently selected category
  int settingsCount = 0;
  uint8_t expandedCategories = 0;

  // Per-category settings derived from shared list + device-only actions
  std::vector<SettingInfo> displaySettings;
  std::vector<SettingInfo> readerSettings;
  std::vector<SettingInfo> controlsSettings;
  std::vector<SettingInfo> systemSettings;
#ifdef SAMOS_LEGACY_PRODUCT
  // SamOS v3.11: one scrolling page. The profile card stays fixed on top;
  // below it the five section headings (顯示/閱讀/網路與同步/書庫與檔案/系統)
  // each own a rounded box of rows. Selection and touch use a flat index
  // across all sections (nav.selected); samScrollY_ is the pixel offset of
  // the section list inside its viewport, clamped in buildScreen against
  // samScrollMax_ (both re-derived every build, so font-size changes and
  // rebuilt lists cannot strand the viewport past the end).
  int samScrollY_ = 0;
  int samScrollMax_ = 0;
  int samViewportH_ = 0;
  int samLastSelected_ = -1;
  // Move existing entries into these on rebuild; never clone the settings.
  std::vector<SettingInfo> librarySettings;
  std::vector<SettingInfo> connectionSettings;
  void reorganizeSamSettings();
  static const char* samSettingDescription(const SettingInfo& setting);
  int samFlatCount() const;
  bool samLocateFlat(int flat, int& category, int& index) const;
  int samFlatIndex(int category, int index) const;
  void drawSamSettings(UiScreen& screen);
#endif
  const std::vector<SettingInfo>* currentSettings = nullptr;

  bool preserveQuickResumeTimeoutOn = false;
  bool quickResumeTimeoutAutoEnabled = false;
  bool dictionariesLoaded = false;

  OptionPopup optionPopup;

  // Row structure (label/actionValue) for *currentSettings, rebuilt only when
  // the active category or a category's setting list changes
  // (rebuildRowItems(), called from selectCategory()/rebuildSettingsLists())
  // — not on every repaint. rowValues_ holds the live per-row value text,
  // refreshed every buildScreen() call by assigning into the existing
  // strings (no vector growth).
  std::vector<std::string> rowValues_;
  std::vector<std::string> rowLabels_;
  std::vector<freeink::ui::ListItem> rowItems_;
  void rebuildRowItems();
  void rebuildAccordionRows();

#ifdef SAMOS_LEGACY_PRODUCT
  // v3.11 headings, in page order. There is no 字型管理 heading any more:
  // the font-library entry lives on the Storage page, and the system font
  // family/size rows sit at the top of 顯示.
  static constexpr int categoryCount = 5;
  static constexpr StrId categoryNames[categoryCount] = {StrId::STR_SAM_CAT_DISPLAY, StrId::STR_SAM_CAT_READER,
                                                         StrId::STR_SAM_CAT_CONNECTION, StrId::STR_SAM_CAT_LIBRARY,
                                                         StrId::STR_SAM_CAT_SYSTEM};
  static constexpr StrId categoryDescriptions[categoryCount] = {
      StrId::STR_SAM_DESC_DISPLAY, StrId::STR_SAM_DESC_READER, StrId::STR_SAM_DESC_CONNECTION,
      StrId::STR_SAM_DESC_SLEEP,   StrId::STR_SAM_DESC_SYSTEM};
#else
  static constexpr int categoryCount = 4;
  static constexpr StrId categoryNames[categoryCount] = {StrId::STR_CAT_DISPLAY, StrId::STR_CAT_READER,
                                                         StrId::STR_CAT_CONTROLS, StrId::STR_CAT_SYSTEM};
#endif

  // --- UiTabListActivity contract ---
  int listCount() const override;
  int tabCount() const override { return categoryCount; }
  int activeTab() const override { return selectedCategoryIndex; }
  const char* tabLabel(int index) const override { return I18N.get(categoryNames[index]); }
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  freeink::ui::ListNav& activeNav() override;
  void onRowAction(const freeink::ui::ActionEvent& event) override;
  void navigateButtons() override;
  void onTabAction(int index) override;
  void stepTab(int direction) override;
  bool handleButtons() override;
  bool handleCustomInput() override;

  static std::string settingValueText(const SettingInfo& setting);
  void selectCategory(int categoryIndex);
  void applyUiSettingChange(uint8_t CrossPointSettings::* valuePtr);

  void toggleCurrentSetting();
  void toggleAccordionSetting(int categoryIndex, int settingIndex);
  void toggleAccordionCategory(int categoryIndex);
  bool usesAccordion() const;
  const std::vector<SettingInfo>& settingsForCategory(int categoryIndex) const;
  std::array<int, categoryCount> accordionSettingCounts() const;
  void openOtaUpdate();
  void openSleepTimeoutPicker();
  void openReadingBackgroundMenu();
  void openReadingBackgroundPicker();
  void confirmRestoreSystemSettings();
#ifdef SAMOS_PRODUCT
  void confirmPowerOff();
#endif
  void releaseListsForMemoryHungryChild();
  void rebuildSettingsLists();
  void syncQuickResumeTimeoutForSleepScreen(bool sleepScreenChanged, bool quickResumeTimeoutChanged);

  void drawChrome() override;
  void drawFooter() override;

 public:
  explicit SettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void onExit() override;
  void render(RenderLock&&) override;
  MainTab mainTab() const override { return MainTab::Settings; }
  bool mainTabBackReturnsToTabs() const override {
#ifdef SAMOS_LEGACY_PRODUCT
    return true;  // the single scrolling page is the tab root
#else
    return !usesAccordion() || expandedCategories == 0;
#endif
  }
  void selectMainTabContentEdge(MainTabContentEdge edge) override;
};
