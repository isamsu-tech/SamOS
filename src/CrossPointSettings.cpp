#include "CrossPointSettings.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include <Utf8.h>
#endif

#include <BoardConfig.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <ObfuscationUtils.h>
#include <Serialization.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <limits>
#include <string>

#include "I18nKeys.h"
#include "ReaderFontSizes.h"
#include "SettingsList.h"
#include "fontIds.h"
#include "util/ParagraphIndentMigration.h"

// Resolved here (not in the header) so I18nKeys.h — auto-generated and
// changed on every translation edit — doesn't pull a recompile of every
// file that includes CrossPointSettings.h.
uint8_t CrossPointSettings::defaultLanguageIndex() {
#ifdef SAMOS_PRODUCT
  return static_cast<uint8_t>(Language::ZH_TW);
#else
  return static_cast<uint8_t>(Language::EN);
#endif
}

namespace {

constexpr uint8_t SETTINGS_FILE_VERSION = 2;
constexpr char SETTINGS_FILE_BIN[] = "/.crosspoint/settings.bin";
constexpr char SETTINGS_FILE_BAK[] = "/.crosspoint/settings.bin.bak";
constexpr char LANG_FILE_BIN[] = "/.crosspoint/language.bin";
constexpr char LANG_FILE_BAK[] = "/.crosspoint/language.bin.bak";
constexpr uint8_t FAKE_BOLD_VERSION = 1;
// 1 = five-step line-spacing scale (20%..100%); files without it hold the
// old four-step value, which migrates +1 (see LINE_COMPRESSION).
// 2 = free percent 0..160 (v3.40); a stored step index 0..7 migrates
// to 20 + 20*step, the percent with the identical line factor.
constexpr uint8_t LINE_SPACING_SCALE_VERSION = 2;
constexpr std::array<uint8_t, 3> LEGACY_FAKE_BOLD_MIGRATION = {
    CrossPointSettings::SYNTHETIC_BOLD_OFF,
    CrossPointSettings::SYNTHETIC_BOLD_STANDARD,
    CrossPointSettings::SYNTHETIC_BOLD_HEAVY,
};
static_assert(LEGACY_FAKE_BOLD_MIGRATION[0] == CrossPointSettings::SYNTHETIC_BOLD_OFF);
static_assert(LEGACY_FAKE_BOLD_MIGRATION[1] == CrossPointSettings::SYNTHETIC_BOLD_STANDARD);
static_assert(LEGACY_FAKE_BOLD_MIGRATION[2] == CrossPointSettings::SYNTHETIC_BOLD_HEAVY);

constexpr CrossPointSettings::ContentProfile contentProfileForLanguage(const Language language) {
#ifdef SAMOS_PRODUCT
  // SamOS is Traditional Chinese for Taiwan: always the Global content
  // profile (font catalog / NTP / services), never the China profile.
  (void)language;
  return CrossPointSettings::ContentProfile::Global;
#else
  return language == Language::ZH_CN ? CrossPointSettings::ContentProfile::China
                                     : CrossPointSettings::ContentProfile::Global;
#endif
}

#ifndef SAMOS_PRODUCT
static_assert(contentProfileForLanguage(Language::ZH_CN) == CrossPointSettings::ContentProfile::China);
#endif
static_assert(contentProfileForLanguage(Language::EN) == CrossPointSettings::ContentProfile::Global);

constexpr uint8_t migrateLegacySoundFeedback(const bool enabled) {
  return enabled ? CrossPointSettings::SOUND_FEEDBACK_MEDIUM : CrossPointSettings::SOUND_FEEDBACK_OFF;
}
static_assert(migrateLegacySoundFeedback(false) == CrossPointSettings::SOUND_FEEDBACK_OFF);
static_assert(migrateLegacySoundFeedback(true) == CrossPointSettings::SOUND_FEEDBACK_MEDIUM);

// Stack buffer for "<key>_obf" key construction — avoids a std::string
// allocation per obfuscated setting on every save and load.
constexpr size_t OBF_KEY_BUF = 64;

// Null-terminated copy into a fixed-size settings field.
void copyToField(char* dest, const char* src, const size_t maxLen) {
  strncpy(dest, src, maxLen - 1);
  dest[maxLen - 1] = '\0';
}

// Convert the legacy aggregate status-bar mode into the split settings used now.
void applyLegacyStatusBarSettings(CrossPointSettings& settings) {
  switch (static_cast<CrossPointSettings::STATUS_BAR_MODE>(settings.statusBar)) {
    case CrossPointSettings::NONE:
      settings.statusBarChapterPageCount = 0;
      settings.statusBarBookProgressPercentage = 0;
      settings.statusBarProgressBar = CrossPointSettings::HIDE_PROGRESS;
      settings.statusBarTitle = CrossPointSettings::HIDE_TITLE;
      settings.statusBarBattery = 0;
      break;
    case CrossPointSettings::NO_PROGRESS:
      settings.statusBarChapterPageCount = 0;
      settings.statusBarBookProgressPercentage = 0;
      settings.statusBarProgressBar = CrossPointSettings::HIDE_PROGRESS;
      settings.statusBarTitle = CrossPointSettings::CHAPTER_TITLE;
      settings.statusBarBattery = 1;
      break;
    case CrossPointSettings::BOOK_PROGRESS_BAR:
      settings.statusBarChapterPageCount = 1;
      settings.statusBarBookProgressPercentage = 0;
      settings.statusBarProgressBar = CrossPointSettings::BOOK_PROGRESS;
      settings.statusBarTitle = CrossPointSettings::CHAPTER_TITLE;
      settings.statusBarBattery = 1;
      break;
    case CrossPointSettings::ONLY_BOOK_PROGRESS_BAR:
      settings.statusBarChapterPageCount = 1;
      settings.statusBarBookProgressPercentage = 0;
      settings.statusBarProgressBar = CrossPointSettings::BOOK_PROGRESS;
      settings.statusBarTitle = CrossPointSettings::HIDE_TITLE;
      settings.statusBarBattery = 0;
      break;
    case CrossPointSettings::CHAPTER_PROGRESS_BAR:
      settings.statusBarChapterPageCount = 0;
      settings.statusBarBookProgressPercentage = 1;
      settings.statusBarProgressBar = CrossPointSettings::CHAPTER_PROGRESS;
      settings.statusBarTitle = CrossPointSettings::CHAPTER_TITLE;
      settings.statusBarBattery = 1;
      break;
    case CrossPointSettings::FULL:
    default:
      settings.statusBarChapterPageCount = 1;
      settings.statusBarBookProgressPercentage = 1;
      settings.statusBarProgressBar = CrossPointSettings::HIDE_PROGRESS;
      settings.statusBarTitle = CrossPointSettings::CHAPTER_TITLE;
      settings.statusBarBattery = 1;
      break;
  }
}

// Convert legacy front button layout into explicit logical->hardware mapping.
void applyLegacyFrontButtonLayout(CrossPointSettings& settings) {
  switch (static_cast<CrossPointSettings::FRONT_BUTTON_LAYOUT>(settings.frontButtonLayout)) {
    case CrossPointSettings::LEFT_RIGHT_BACK_CONFIRM:
      settings.frontButtonBack = CrossPointSettings::FRONT_HW_LEFT;
      settings.frontButtonConfirm = CrossPointSettings::FRONT_HW_RIGHT;
      settings.frontButtonLeft = CrossPointSettings::FRONT_HW_BACK;
      settings.frontButtonRight = CrossPointSettings::FRONT_HW_CONFIRM;
      break;
    case CrossPointSettings::LEFT_BACK_CONFIRM_RIGHT:
      settings.frontButtonBack = CrossPointSettings::FRONT_HW_CONFIRM;
      settings.frontButtonConfirm = CrossPointSettings::FRONT_HW_LEFT;
      settings.frontButtonLeft = CrossPointSettings::FRONT_HW_BACK;
      settings.frontButtonRight = CrossPointSettings::FRONT_HW_RIGHT;
      break;
    case CrossPointSettings::BACK_CONFIRM_RIGHT_LEFT:
      settings.frontButtonBack = CrossPointSettings::FRONT_HW_BACK;
      settings.frontButtonConfirm = CrossPointSettings::FRONT_HW_CONFIRM;
      settings.frontButtonLeft = CrossPointSettings::FRONT_HW_RIGHT;
      settings.frontButtonRight = CrossPointSettings::FRONT_HW_LEFT;
      break;
    case CrossPointSettings::BACK_CONFIRM_LEFT_RIGHT:
    default:
      settings.frontButtonBack = CrossPointSettings::FRONT_HW_BACK;
      settings.frontButtonConfirm = CrossPointSettings::FRONT_HW_CONFIRM;
      settings.frontButtonLeft = CrossPointSettings::FRONT_HW_LEFT;
      settings.frontButtonRight = CrossPointSettings::FRONT_HW_RIGHT;
      break;
  }
}

bool isSettingAvailableForPersistence(const SettingInfo& setting) {
#if !defined(SIMULATOR)
  // Settings load before Frontlight.begin(), so persistence must use the board profile, not the runtime probe.
  if (setting.valuePtr == &CrossPointSettings::frontlightBrightness ||
      setting.valuePtr == &CrossPointSettings::frontlightOn ||
      setting.valuePtr == &CrossPointSettings::frontlightRestoreOnWake) {
    return BoardConfig::hasPwmFrontlight() || BoardConfig::hasI2cFrontlight();
  }
#if FREEINK_CAP_WARMLIGHT
  if (setting.valuePtr == &CrossPointSettings::frontlightWarmth) {
    return BoardConfig::hasColorTemperatureFrontlight();
  }
#endif
#endif
  return isSettingAvailableOnBoard(setting);
}

}  // namespace

void CrossPointSettings::applyLanguageSelection(const uint8_t languageIndex) {
  language = languageIndex;
  contentProfile = contentProfileForLanguage(static_cast<Language>(languageIndex));
}

void CrossPointSettings::validateFrontButtonMapping(CrossPointSettings& settings) {
  const uint8_t mapping[] = {settings.frontButtonBack, settings.frontButtonConfirm, settings.frontButtonLeft,
                             settings.frontButtonRight};
  for (size_t i = 0; i < 4; i++) {
    for (size_t j = i + 1; j < 4; j++) {
      if (mapping[i] == mapping[j]) {
        settings.frontButtonBack = FRONT_HW_BACK;
        settings.frontButtonConfirm = FRONT_HW_CONFIRM;
        settings.frontButtonLeft = FRONT_HW_LEFT;
        settings.frontButtonRight = FRONT_HW_RIGHT;
        return;
      }
    }
  }
}

uint8_t CrossPointSettings::sleepTimeoutEnumToMinutes(const uint8_t legacyValue) {
  switch (legacyValue) {
    case SLEEP_1_MIN:
      return 1;
    case SLEEP_5_MIN:
      return 5;
    case SLEEP_15_MIN:
      return 15;
    case SLEEP_30_MIN:
      return 30;
    case SLEEP_10_MIN:
    default:
      return 10;
  }
}

#ifdef SAMOS_LEGACY_PRODUCT
void CrossPointSettings::enforceProductLayout() {
  uiTheme = INX;
  inxRecentLayout = static_cast<uint8_t>(InxRecentLayout::Flow);
  // inxLibraryLayout is the reader's own 清單/圖示 choice (list by default):
  // theme reloads and settings loads must not reset it back to icons.
  inxAppsLayout = static_cast<uint8_t>(InxItemLayout::Icons);
  inxTabPosition = INX_TAB_BOTTOM;
}
#endif

void CrossPointSettings::toJson(JsonDocument& doc) const {
  const CrossPointSettings& s = *this;

  for (const auto& info : getBaseSettingsList()) {
    if (!isSettingAvailableForPersistence(info)) continue;
    if (!info.key) continue;
    // Dynamic entries (KOReader etc.) are stored in their own files — skip.
    if (!info.valuePtr && !info.signedValuePtr && !info.stringOffset) continue;

    if (info.stringOffset) {
      const char* strPtr = (const char*)&s + info.stringOffset;
      if (info.obfuscated) {
        char obfKey[OBF_KEY_BUF];
        snprintf(obfKey, sizeof(obfKey), "%s_obf", info.key);
        doc[obfKey] = obfuscation::obfuscateToBase64(strPtr);
      } else {
        doc[info.key] = strPtr;
      }
    } else if (info.signedValuePtr) {
      doc[info.key] = s.*(info.signedValuePtr);
    } else {
      doc[info.key] = s.*(info.valuePtr);
    }
  }

  doc["fakeBoldVersion"] = FAKE_BOLD_VERSION;
  doc["lineSpacingScaleVersion"] = LINE_SPACING_SCALE_VERSION;
  // Front button remap — managed by RemapFrontButtons sub-activity, not in SettingsList.
  doc["frontButtonBack"] = frontButtonBack;
  doc["frontButtonConfirm"] = frontButtonConfirm;
  doc["frontButtonLeft"] = frontButtonLeft;
  doc["frontButtonRight"] = frontButtonRight;
  doc["bluetoothEnabled"] = bluetoothEnabled;
  JsonArray storedBleMap = doc["bleKeyMap"].to<JsonArray>();
  for (const auto& entry : bleKeyMap) {
    if (bleinput::isEmpty(entry)) continue;
    JsonObject object = storedBleMap.add<JsonObject>();
    object["k"] = entry.keyKind;
    object["v"] = entry.keyValue;
    object["b"] = entry.button;
  }
  // Apps use stable IDs beyond the uint8_t-only SettingsList, so persist the mask manually.
  doc["hiddenAppsMask"] = hiddenAppsMask;
  doc["appsCatalogVersion"] = appsCatalogVersion;
  doc["buddyClaimed"] = buddyClaimed;
  // Font family and size — both use dynamic getter/setters in SettingsList (the
  // option lists depend on the SD font registry), so the generic loop skips them.
  doc["fontFamily"] = fontFamily;
  doc["fontSize"] = fontPointSize;
  // SD card font family name — not in SettingsList, save manually
  if (sdFontFamilyName[0] != '\0') {
    doc["sdFontFamilyName"] = sdFontFamilyName;
  }
  doc["sdFontFlashPreload"] = sdFontFlashPreload;
#ifdef SAMOS_LEGACY_PRODUCT
  // Keep a fixed legacy-compatible value without exposing a mutable menu/API row.
  doc["uiTheme"] = static_cast<uint8_t>(INX);
  doc["inxRecentLayout"] = static_cast<uint8_t>(InxRecentLayout::Flow);
  // The library layout is a persisted reader choice now; the marker records
  // that the one-time list-default migration (fromJson) has run, so a saved
  // icons choice is honoured instead of being migrated again.
  doc["inxLibraryLayout"] =
      inxLibraryLayout < static_cast<uint8_t>(InxItemLayout::Count)
          ? inxLibraryLayout
          : static_cast<uint8_t>(InxItemLayout::List);
  doc["samLibraryListDefault"] = static_cast<uint8_t>(1);
  doc["inxAppsLayout"] = static_cast<uint8_t>(InxItemLayout::Icons);
  doc["inxTabPosition"] = static_cast<uint8_t>(INX_TAB_BOTTOM);
  doc["samNickname"] = samNickname;
  doc["samAvatarPath"] = samAvatarPath;
  doc["samHomePhrase"] = samHomePhrase;
  doc["samGestureBack"] = samGestureBack;
  doc["samGestureHome"] = samGestureHome;
  doc["samGestureControl"] = samGestureControl;
  doc["samGestureStatus"] = samGestureStatus;
  doc["samTextWeight"] = samTextWeight;
  doc["samStandbyFace"] = samStandbyFace;
  doc["samAutoOffIndex"] = samAutoOffIndex;
  doc["samPowerOffScreen"] = samPowerOffScreen;
#ifdef SAMOS_PRODUCT
  doc["samZhConvertMode"] = samZhConvertMode;
  doc["samReaderVertical"] = samReaderVertical;
  doc["samPomoFocusMin"] = samPomoFocusMin;
  doc["samPomoShortMin"] = samPomoShortMin;
  doc["samPomoLongMin"] = samPomoLongMin;
  doc["samPomoCycles"] = samPomoCycles;
  doc["samPomoAlert"] = samPomoAlert;
  doc["samVolume"] = samVolume;
  doc["samMusicLoop"] = samMusicLoop;
  doc["samAlarmEnabled"] = samAlarmEnabled;
  doc["samAlarmHour"] = samAlarmHour;
  doc["samAlarmMinute"] = samAlarmMinute;
  doc["samAlarmAlert"] = samAlarmAlert;
  doc["samUiFontSize"] = samUiFontSize;
  doc["samUiFontFamily"] = samUiFontFamily;
  doc["samBarcodeText"] = samBarcodeText;
  doc["samAutoOffHoursV2"] = 1;  // samAutoOffIndex is 0=never,1-8=hours
  doc["samTouchZonePreset"] = samTouchZonePreset;
  JsonArray storedTouchZones = doc["samTouchZones"].to<JsonArray>();
  for (const uint8_t zone : samTouchZones) storedTouchZones.add(zone);
  doc["samKeyVolUp"] = samKeyVolUp;
  doc["samKeyVolDown"] = samKeyVolDown;
  doc["samKeyBoot"] = samKeyBoot;
  doc["samKeyPowerShort"] = samKeyPowerShort;
  doc["samKeyCoverPrev"] = samKeyCoverPrev;
  doc["samKeyCoverNext"] = samKeyCoverNext;
#endif
  doc["samTapTurn"] = 1;       // the swipe-only default migration has run
  doc["samStandbyKeyOn"] = 1;  // the Back-key Standby shortcut was turned on once
#endif
  // Dictionary folder name — uses dynamic getter/setter in SettingsList, save manually
  if (dictionaryName[0] != '\0') {
    doc["dictionaryName"] = dictionaryName;
  }
  doc["otaNightlyEnabled"] = otaNightlyEnabled;

  // Language -- managed by LanguageSelectActivity, not in SettingsList.
  // Stored as ISO code string ("EN", "DE", ...) for stability across enum reorders.
  doc["language"] = (language < getLanguageCount()) ? LANGUAGE_CODES[language] : "EN";
  doc["contentProfile"] = static_cast<uint8_t>(contentProfile);
  doc["onboardingVersion"] = onboardingVersion;
  // Keep the legacy marker current so rollback to a split-SKU firmware retains
  // the selected service region.
  doc["langSku"] = contentProfile == ContentProfile::China ? "cn" : "global";

  // A uint16_t mask, so it does not fit the uint8_t generic loop. Omitted while
  // unconfigured, so the default keeps following the UI language.
  if (keyboardLayouts != 0) {
    doc["keyboardLayouts"] = keyboardLayouts;
  }
}

bool CrossPointSettings::fromJson(JsonVariantConst doc) {
  CrossPointSettings& s = *this;
  bool needsResave = false;

  auto clamp = [](uint8_t val, uint8_t maxVal, uint8_t def) -> uint8_t { return val < maxVal ? val : def; };

#if CROSSPOINT_CAP_SOUND_FEEDBACK
  if (doc["soundFeedbackLevel"].isNull() && !doc["soundFeedbackEnabled"].isNull()) {
    soundFeedbackLevel = migrateLegacySoundFeedback(doc["soundFeedbackEnabled"].as<uint8_t>() != 0);
    needsResave = true;
  }
#endif

  // Legacy migration: the aggregate statusBar field predates the split fields.
  if (doc["statusBarChapterPageCount"].isNull()) {
    statusBar = clamp(doc["statusBar"] | static_cast<uint8_t>(FULL), STATUS_BAR_MODE_COUNT, FULL);
    applyLegacyStatusBarSettings(s);
    needsResave = true;
  }

  for (const auto& info : getBaseSettingsList()) {
    if (!isSettingAvailableForPersistence(info)) continue;
    if (!info.key) continue;
    // Dynamic entries (KOReader etc.) are stored in their own files — skip.
    if (!info.valuePtr && !info.signedValuePtr && !info.stringOffset) continue;

    if (info.stringOffset) {
      // destPtr starts out holding the struct-initializer default; it stays that
      // way unless the document actually carries a value for this key.
      char* destPtr = (char*)&s + info.stringOffset;
      if (info.stringMaxLen == 0) {
        LOG_ERR("CPS", "Misconfigured SettingInfo: stringMaxLen is 0 for key '%s'", info.key);
        destPtr[0] = '\0';
        needsResave = true;
        continue;
      }

      bool loaded = false;
      if (info.obfuscated) {
        char obfKey[OBF_KEY_BUF];
        snprintf(obfKey, sizeof(obfKey), "%s_obf", info.key);
        bool ok = false;
        bool tooLong = false;
        const std::string decoded =
            obfuscation::deobfuscateFromBase64(doc[obfKey] | "", info.stringMaxLen - 1, &ok, &tooLong);
        if (tooLong) {
          LOG_ERR("CPS", "Oversized obfuscated value for key '%s'", info.key);
          needsResave = true;
        }
        if (ok && !decoded.empty()) {
          copyToField(destPtr, decoded.c_str(), info.stringMaxLen);
          loaded = true;
        }
      }
      if (!loaded) {
        // Read as const char*, never `| std::string(...)`: ArduinoJson's
        // std::string converter drags a per-TU copy of the serializer into
        // flash. See the note in PersistableStore.h.
        const char* raw = doc[info.key].is<const char*>() ? doc[info.key].as<const char*>() : nullptr;
        if (raw) {
          // Obfuscated field recovered from a legacy plaintext value -> resave.
          if (info.obfuscated && strcmp(raw, destPtr) != 0) needsResave = true;
          copyToField(destPtr, raw, info.stringMaxLen);
        }
      }
    } else if (info.signedValuePtr) {
      const int8_t fieldDefault = s.*(info.signedValuePtr);
      int value = doc[info.key] | static_cast<int>(fieldDefault);
      if (value < info.valueRange.min || value > info.valueRange.max) value = fieldDefault;
      s.*(info.signedValuePtr) = static_cast<int8_t>(value);
    } else {
      const uint8_t fieldDefault = s.*(info.valuePtr);  // struct-initializer default, read before we overwrite it
      uint8_t v = doc[info.key] | fieldDefault;
      if (info.type == SettingType::ENUM) {
        const uint8_t count = info.valuePtr == &CrossPointSettings::uiTheme
                                  ? static_cast<uint8_t>(COVER_GRID + 1)
                                  : static_cast<uint8_t>(info.enumLabels().size());
        v = clamp(v, count, fieldDefault);
      } else if (info.type == SettingType::TOGGLE) {
        v = clamp(v, (uint8_t)2, fieldDefault);
      } else if (info.type == SettingType::VALUE) {
        if (v < info.valueRange.min)
          v = info.valueRange.min;
        else if (v > info.valueRange.max)
          v = info.valueRange.max;
      }
      s.*(info.valuePtr) = v;
    }
  }

  if ((doc["fakeBoldVersion"] | static_cast<uint8_t>(0)) < FAKE_BOLD_VERSION) {
    if (doc["fakeBold"].is<uint8_t>()) {
      const uint8_t legacyFakeBold = doc["fakeBold"].as<uint8_t>();
      if (legacyFakeBold < LEGACY_FAKE_BOLD_MIGRATION.size()) {
        fakeBold = LEGACY_FAKE_BOLD_MIGRATION[legacyFakeBold];
      }
    }
    needsResave = true;
  }
  const uint8_t lineSpacingVersion = doc["lineSpacingScaleVersion"] | static_cast<uint8_t>(0);
  if (lineSpacingVersion < LINE_SPACING_SCALE_VERSION) {
    // Stored value is a step index, not a percent. Version 0 files
    // hold the old four-step value: shift +1 first (old TIGHT 0
    // becomes 40% slot 1, as the five-step migration did). Version
    // 1 files hold the eight-step index 0..7. Either way the step
    // then maps to the percent with the identical line factor
    // (step s = 20 + 20*s percent), so an upgraded device keeps
    // exactly its spacing. A file with no stored value keeps the
    // struct default (100%).
    if (doc["lineSpacing"].is<uint8_t>()) {
      uint8_t step = doc["lineSpacing"].as<uint8_t>();
      if (lineSpacingVersion < 1) {
        step = step < CrossPointSettings::EXTRA_WIDE
                   ? static_cast<uint8_t>(step + 1)
                   : static_cast<uint8_t>(CrossPointSettings::EXTRA_WIDE);
      }
      if (step >= CrossPointSettings::LINE_COMPRESSION_COUNT) {
        step = CrossPointSettings::LINE_COMPRESSION_COUNT - 1;
      }
      lineSpacing = static_cast<uint8_t>(20 + 20 * step);
    }
    needsResave = true;
  }
  const auto indentSpaces = doc["paragraphIndentSpaces"];
  const bool hasSavedWidth = indentSpaces.is<int>();
  const int savedWidth = hasSavedWidth ? indentSpaces.as<int>() : 0;
  paragraphIndentSpaces = migrateParagraphIndentSpaces(hasSavedWidth, savedWidth);
  if (!hasSavedWidth || savedWidth < 0 || savedWidth > 5) needsResave = true;

  // Older files stored one combined touch mode under "touchReaderControls":
  // 0=off, 1=tap, 2=swipe, 3=inverted tap. Split it into the master toggle
  // plus the per-direction gesture pair (the generic loop above already folded
  // out-of-range toggle values back to the On default).
  if (doc["pageTurnGesture"].isNull() && doc["previousPageGesture"].isNull() &&
      doc["touchReaderControls"].is<uint8_t>()) {
    const uint8_t mode = doc["touchReaderControls"].as<uint8_t>();
    if (mode >= 1 && mode <= 3) {
      touchReaderControls = TOUCH_READER_ON;
      pageTurnGesture = mode == 1 ? TAP_ONLY : mode == 2 ? SWIPE_ONLY : INVERTED_TAP;
      previousPageGesture = pageTurnGesture;
      needsResave = true;
    }
  }

  if (doc["sleepTimeoutMinutes"].isNull() && !doc["sleepTimeout"].isNull()) {
    const uint8_t legacyValue =
        clamp(doc["sleepTimeout"] | (uint8_t)SLEEP_10_MIN, SLEEP_TIMEOUT_COUNT, (uint8_t)SLEEP_10_MIN);
    sleepTimeoutMinutes = sleepTimeoutEnumToMinutes(legacyValue);
    needsResave = true;
  }
  // Front button remap — managed by RemapFrontButtons sub-activity, not in SettingsList.
  frontButtonBack = clamp(doc["frontButtonBack"] | (uint8_t)FRONT_HW_BACK, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_BACK);
  frontButtonConfirm =
      clamp(doc["frontButtonConfirm"] | (uint8_t)FRONT_HW_CONFIRM, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_CONFIRM);
  frontButtonLeft = clamp(doc["frontButtonLeft"] | (uint8_t)FRONT_HW_LEFT, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_LEFT);
  frontButtonRight =
      clamp(doc["frontButtonRight"] | (uint8_t)FRONT_HW_RIGHT, FRONT_BUTTON_HARDWARE_COUNT, FRONT_HW_RIGHT);
  validateFrontButtonMapping(s);
  bluetoothEnabled = clamp(doc["bluetoothEnabled"] | static_cast<uint8_t>(0), static_cast<uint8_t>(2), 0);
  bleKeyMap = {};
  const JsonArrayConst storedBleMap = doc["bleKeyMap"];
  if (!storedBleMap.isNull()) {
    for (const JsonObjectConst object : storedBleMap) {
      bleinput::appendValidated(bleKeyMap, object["k"] | static_cast<uint8_t>(0xFF),
                                object["v"] | static_cast<uint8_t>(0), object["b"] | static_cast<uint8_t>(0xFF));
    }
  }
  hiddenAppsMask =
      doc["hiddenAppsMask"].isNull() ? appVisibility::DEFAULT_HIDDEN_APPS_MASK : doc["hiddenAppsMask"].as<uint32_t>();
  const uint8_t storedAppsCatalogVersion = doc["appsCatalogVersion"] | static_cast<uint8_t>(0);
  // Buddy was added at catalog version 1. Hide it exactly once during the
  // upgrade, then preserve the user's visibility choice on later boots.
  if (storedAppsCatalogVersion < APPS_CATALOG_VERSION) {
    hiddenAppsMask |= appVisibility::appBit(appVisibility::AppId::Buddy);
    needsResave = true;
  }
  appsCatalogVersion = APPS_CATALOG_VERSION;
  buddyClaimed = clamp(doc["buddyClaimed"] | static_cast<uint8_t>(0), static_cast<uint8_t>(2), static_cast<uint8_t>(0));

  // Reader font size — an actual point size since 1.5. Files written by 1.4 and
  // earlier hold the old SMALL/MEDIUM/LARGE/EXTRA_LARGE slot in 0..3; no font is
  // renderable at those sizes, so the range is unambiguous and folds to the
  // point sizes those slots used to mean. Drop this once 1.4 upgrades are done.
  uint8_t storedFontSize = doc["fontSize"] | DEFAULT_FONT_POINT_SIZE;
  if (storedFontSize <= LEGACY_FONT_SIZE_MAX) {
    storedFontSize = 12 + storedFontSize * 2;  // 0,1,2,3 -> 12,14,16,18
    needsResave = true;
  }
  fontPointSize = storedFontSize;

  // Font family — uses dynamic getter/setter in SettingsList so the generic loop skips it.
  const uint8_t storedFontFamily = doc["fontFamily"] | (uint8_t)0;
  fontFamily = clamp(storedFontFamily, BUILTIN_FONT_COUNT, 0);
  if (BoardConfig::hasHomeKey() && doc["homeButtonLongPressAction"].isNull() &&
      !doc["longPressMenuFunction"].isNull()) {
    static constexpr HomeButtonAction LEGACY[] = {HomeButtonAction::Sync, HomeButtonAction::Ignore,
                                                  HomeButtonAction::Bookmark, HomeButtonAction::Dictionary,
                                                  HomeButtonAction::ReaderMenu};
    if (s.longPressMenuFunction < sizeof(LEGACY) / sizeof(LEGACY[0])) {
      s.homeButtonLongPressAction = static_cast<uint8_t>(LEGACY[s.longPressMenuFunction]);
      needsResave = true;
    }
  }

  // SD card font family name — not in SettingsList, load manually
  const char* sfn = doc["sdFontFamilyName"] | "";
  strncpy(sdFontFamilyName, sfn, sizeof(sdFontFamilyName) - 1);
  sdFontFamilyName[sizeof(sdFontFamilyName) - 1] = '\0';
#ifdef SAMOS_LEGACY_PRODUCT
  uiTheme = INX;
  if (!doc["uiTheme"].isNull() && (!doc["uiTheme"].is<uint8_t>() || doc["uiTheme"].as<uint8_t>() != INX)) {
    needsResave = true;
  }
  copyToField(samNickname, doc["samNickname"] | "", sizeof(samNickname));
  copyToField(samAvatarPath, doc["samAvatarPath"] | "", sizeof(samAvatarPath));
  copyToField(samHomePhrase, doc["samHomePhrase"] | "", sizeof(samHomePhrase));
  samHomePhrase[utf8SafeTruncateBuffer(samHomePhrase, strlen(samHomePhrase))] = '\0';
  // Missing keys take the defaults: Home swipe starts off for everyone, as agreed.
  samGestureBack = (doc["samGestureBack"] | 1) ? 1 : 0;
  samGestureHome = (doc["samGestureHome"] | 0) ? 1 : 0;
  samGestureControl = (doc["samGestureControl"] | 1) ? 1 : 0;
  samGestureStatus = (doc["samGestureStatus"] | 1) ? 1 : 0;
  samTextWeight = doc["samTextWeight"] | static_cast<uint8_t>(SAM_TEXT_WEIGHT_STANDARD);
  if (samTextWeight >= SAM_TEXT_WEIGHT_COUNT) samTextWeight = SAM_TEXT_WEIGHT_STANDARD;
#ifdef SAMOS_PRODUCT
  samZhConvertMode = doc["samZhConvertMode"] | static_cast<uint8_t>(0);
  if (samZhConvertMode > 2) samZhConvertMode = 0;
  samReaderVertical = (doc["samReaderVertical"] | static_cast<uint8_t>(0)) ? 1 : 0;
  samPomoFocusMin = doc["samPomoFocusMin"] | static_cast<uint8_t>(25);
  if (samPomoFocusMin < 1 || samPomoFocusMin > 180) samPomoFocusMin = 25;
  samPomoShortMin = doc["samPomoShortMin"] | static_cast<uint8_t>(5);
  if (samPomoShortMin < 1 || samPomoShortMin > 90) samPomoShortMin = 5;
  samPomoLongMin = doc["samPomoLongMin"] | static_cast<uint8_t>(15);
  if (samPomoLongMin < 1 || samPomoLongMin > 180) samPomoLongMin = 15;
  samPomoCycles = doc["samPomoCycles"] | static_cast<uint8_t>(4);
  if (samPomoCycles < 1 || samPomoCycles > 12) samPomoCycles = 4;
  samPomoAlert = doc["samPomoAlert"] | static_cast<uint8_t>(0);
  if (samPomoAlert > 2) samPomoAlert = 0;
  samVolume = doc["samVolume"] | static_cast<uint8_t>(70);
  if (samVolume > 100) samVolume = 70;
  samMusicLoop = doc["samMusicLoop"] | static_cast<uint8_t>(1);
  if (samMusicLoop > 3) samMusicLoop = 1;
  samAlarmEnabled = (doc["samAlarmEnabled"] | static_cast<uint8_t>(0)) ? 1 : 0;
  samAlarmHour = doc["samAlarmHour"] | static_cast<uint8_t>(7);
  if (samAlarmHour > 23) samAlarmHour = 7;
  samAlarmMinute = doc["samAlarmMinute"] | static_cast<uint8_t>(0);
  if (samAlarmMinute > 59) samAlarmMinute = 0;
  samAlarmAlert = doc["samAlarmAlert"] | static_cast<uint8_t>(2);
  if (samAlarmAlert > 2) samAlarmAlert = 2;
  // Six levels since v3.11 (小/中/正常/大/較大/特大); stored 0..3 keep
  // their old meaning (old 特大 is now 大), 4/5 are the new larger steps.
  samUiFontSize = doc["samUiFontSize"] | static_cast<uint8_t>(1);
  if (samUiFontSize > 5) samUiFontSize = 1;
  samUiFontFamily = doc["samUiFontFamily"] | static_cast<uint8_t>(0);
  if (samUiFontFamily > 2) samUiFontFamily = 0;
  copyToField(samBarcodeText, doc["samBarcodeText"] | "", sizeof(samBarcodeText));
  samTouchZonePreset = doc["samTouchZonePreset"] | static_cast<uint8_t>(SAM_ZONE_PRESET_CLASSIC);
  if (samTouchZonePreset >= SAM_ZONE_PRESET_COUNT) samTouchZonePreset = SAM_ZONE_PRESET_CLASSIC;
  {
    const JsonArrayConst storedTouchZones = doc["samTouchZones"].as<JsonArrayConst>();
    if (storedTouchZones.size() == 9) {
      for (int i = 0; i < 9; ++i) {
        const uint8_t zone = storedTouchZones[i] | static_cast<uint8_t>(SAM_ZONE_NONE);
        samTouchZones[i] = zone < SAM_ZONE_ACTION_COUNT ? zone : static_cast<uint8_t>(SAM_ZONE_NONE);
      }
    } else if (samTouchZonePreset == SAM_ZONE_PRESET_CUSTOM) {
      // A custom layout without its cells cannot be honoured; fall back to
      // the classic map rather than leaving stale cells behind.
      applySamTouchZonePreset(SAM_ZONE_PRESET_CLASSIC);
    } else {
      // Older saves have no zones: materialise the selected preset (the
      // classic default reproduces the historical tap map).
      applySamTouchZonePreset(samTouchZonePreset);
    }
  }
  // Physical-key actions. Out-of-range values fall back to each key's
  // historical default. Saves from before key customisation carry no samKey*
  // keys: derive the volume keys from the legacy side-button layout (already
  // loaded above) so an existing swap/disable choice survives the upgrade.
  {
    const auto loadKeyAction = [&doc](const char* key, const uint8_t fallback) {
      const uint8_t value = doc[key] | fallback;
      return value < SAM_KEY_ACTION_COUNT ? value : fallback;
    };
    if (doc["samKeyVolUp"].isNull() && doc["samKeyVolDown"].isNull()) {
      switch (sideButtonLayout) {
        case NEXT_PREV:
          samKeyVolUp = SAM_KEY_NEXT_PAGE;
          samKeyVolDown = SAM_KEY_PREV_PAGE;
          break;
        case SIDE_BUTTONS_DISABLED:
          samKeyVolUp = SAM_KEY_NONE;
          samKeyVolDown = SAM_KEY_NONE;
          break;
        case NEXT_NEXT:
          samKeyVolUp = SAM_KEY_NEXT_PAGE;
          samKeyVolDown = SAM_KEY_NEXT_PAGE;
          break;
        case PREV_PREV:
          samKeyVolUp = SAM_KEY_PREV_PAGE;
          samKeyVolDown = SAM_KEY_PREV_PAGE;
          break;
        default:  // PREV_NEXT: the struct defaults already match.
          break;
      }
      if (sideButtonLayout != PREV_NEXT) needsResave = true;
    } else {
      samKeyVolUp = loadKeyAction("samKeyVolUp", SAM_KEY_PREV_PAGE);
      samKeyVolDown = loadKeyAction("samKeyVolDown", SAM_KEY_NEXT_PAGE);
    }
    samKeyBoot = loadKeyAction("samKeyBoot", SAM_KEY_CONFIRM);
    samKeyPowerShort = loadKeyAction("samKeyPowerShort", SAM_KEY_STANDBY);
    samKeyCoverPrev = loadKeyAction("samKeyCoverPrev", SAM_KEY_LEFT);
    samKeyCoverNext = loadKeyAction("samKeyCoverNext", SAM_KEY_RIGHT);
  }
#endif
  samStandbyFace = doc["samStandbyFace"] | static_cast<uint8_t>(SAM_STANDBY_PICTURE);
  if (samStandbyFace >= SAM_STANDBY_FACE_COUNT) samStandbyFace = SAM_STANDBY_PICTURE;
#ifdef SAMOS_PRODUCT
  samAutoOffIndex = doc["samAutoOffIndex"] | static_cast<uint8_t>(6);
  if (doc["samAutoOffHoursV2"].isNull() && !doc["samAutoOffIndex"].isNull()) {
    // Pre-v1.3 index into {0,1,3,6,12,24} hours; convert to hours clamped
    // to the new 1-8 range (12/24h become 8h, never stays never).
    static constexpr uint8_t kLegacyHours[] = {0, 1, 3, 6, 12, 24};
    const uint8_t legacy = samAutoOffIndex < 6 ? kLegacyHours[samAutoOffIndex] : 6;
    samAutoOffIndex = legacy > 8 ? 8 : legacy;
    needsResave = true;
  }
  if (samAutoOffIndex >= SAM_AUTO_OFF_COUNT) samAutoOffIndex = 6;
#else
  samAutoOffIndex = doc["samAutoOffIndex"] | static_cast<uint8_t>(3);
  if (samAutoOffIndex >= SAM_AUTO_OFF_COUNT) samAutoOffIndex = 3;
#endif
  if (doc["samPowerOffScreen"].isNull()) {
    // Before 1.1.3 the device powered off whenever it was left, so the sleep screen was
    // what people saw every day. That choice now belongs to Standby, which is what
    // leaving the device does; power-off keeps showing the same thing.
    samPowerOffScreen = SAM_POWER_OFF_SAME;
    switch (sleepScreen) {
      case COVER:
      case COVER_CUSTOM:
        if (samStandbyFace == SAM_STANDBY_PICTURE) samStandbyFace = SAM_STANDBY_COVER;
        break;
      case QUICK_RESUME:
      case TRANSPARENT:
        if (samStandbyFace == SAM_STANDBY_PICTURE) samStandbyFace = SAM_STANDBY_KEEP_PAGE;
        break;
      case BLANK:
        samPowerOffScreen = SAM_POWER_OFF_BLANK;
        break;
      case LIGHT:
      case DARK:
        samPowerOffScreen = SAM_POWER_OFF_DEFAULT;
        break;
      default:  // CUSTOM: the picture, as Standby already shows
        break;
    }
    needsResave = true;
  } else {
    samPowerOffScreen = doc["samPowerOffScreen"] | static_cast<uint8_t>(SAM_POWER_OFF_DEFAULT);
    if (samPowerOffScreen >= SAM_POWER_OFF_SCREEN_COUNT) samPowerOffScreen = SAM_POWER_OFF_DEFAULT;
  }
  // Old backups/direct JSON edits must not select a different product layout.
  struct FixedLayout {
    const char* key;
    uint8_t expected;
  };
  static constexpr FixedLayout fixedLayouts[] = {{"inxRecentLayout", static_cast<uint8_t>(InxRecentLayout::Flow)},
                                                 {"inxAppsLayout", static_cast<uint8_t>(InxItemLayout::Icons)},
                                                 {"inxTabPosition", INX_TAB_BOTTOM}};
  for (const auto& layout : fixedLayouts) {
    const auto saved = doc[layout.key];
    if (!saved.isNull() && (!saved.is<uint8_t>() || saved.as<uint8_t>() != layout.expected)) needsResave = true;
  }
  // Library layout: saves from before v3.50 always carry the forced icons
  // value, indistinguishable from a reader choice, so the first load under
  // the new default migrates to list once and stamps samLibraryListDefault;
  // after that the saved 清單/圖示 choice is honoured as-is.
  if (doc["samLibraryListDefault"].isNull()) {
    inxLibraryLayout = static_cast<uint8_t>(InxItemLayout::List);
    needsResave = true;
  } else {
    const auto saved = doc["inxLibraryLayout"];
    inxLibraryLayout = saved.is<uint8_t>() && saved.as<uint8_t>() < static_cast<uint8_t>(InxItemLayout::Count)
                           ? saved.as<uint8_t>()
                           : static_cast<uint8_t>(InxItemLayout::List);
  }
  enforceProductLayout();
  // The side key's hold is power-off (main.cpp) and power-on needs the key
  // held, not a tap. Its short press defaults to Standby; on SamOS the user
  // may reassign it via samKeyPowerShort, so the legacy shortPwrBtn actions
  // stay off to keep one gesture to one action.
  shortPwrBtn = IGNORE;
  // 1.1.0 and earlier saved the old swipe-only default, so readers never found tap turns.
  // Move that untouched default over once; any other choice is the reader's own.
  if (doc["samTapTurn"].isNull()) {
    if (pageTurnGesture == SWIPE_ONLY && previousPageGesture == SWIPE_ONLY) {
      pageTurnGesture = TAP_AND_SWIPE;
      previousPageGesture = TAP_AND_SWIPE;
    }
    needsResave = true;
  }
  // The Back key (the ring under the screen) opens Standby from Home by default. Only
  // the key: touch Back gestures no longer do (ActivityManager::handleHomeStandbyInput),
  // which is what made the shortcut misfire. Turned on once for existing settings.
  if (doc["samStandbyKeyOn"].isNull()) {
    standbyShortcutEnabled = 1;
    needsResave = true;
  }
#endif
  sdFontFlashPreload =
      clamp(static_cast<uint8_t>(doc["sdFontFlashPreload"] | 0), static_cast<uint8_t>(2), static_cast<uint8_t>(0));
  if (storedFontFamily == LEGACY_OPENDYSLEXIC && sdFontFamilyName[0] == '\0') {
    fontFamily = NOTOSERIF;
    strncpy(sdFontFamilyName, "OpenDyslexic", sizeof(sdFontFamilyName) - 1);
    sdFontFamilyName[sizeof(sdFontFamilyName) - 1] = '\0';
    needsResave = true;
  } else if (storedFontFamily >= BUILTIN_FONT_COUNT) {
    needsResave = true;
  }
  if (sdFontFamilyName[0] == '\0' && fontFamily != NOTOSANS) {
    fontFamily = NOTOSANS;
    needsResave = true;
  }
  // Dictionary folder name — uses dynamic getter/setter in SettingsList, load manually
  copyToField(dictionaryName, doc["dictionaryName"] | "", sizeof(dictionaryName));
  otaNightlyEnabled =
      clamp(static_cast<uint8_t>(doc["otaNightlyEnabled"] | 0), static_cast<uint8_t>(2), static_cast<uint8_t>(0));

  // Language -- stored as code string for stability across enum reorders.
  if (doc["language"].is<const char*>()) {
    language = static_cast<uint8_t>(I18n::languageFromCode(doc["language"].as<const char*>()));
  }
#ifdef SAMOS_PRODUCT
  // SamOS ships Traditional Chinese only: migrate any stored language
  // (ZH_CN, EN, or a code this build does not contain) to ZH_TW.
  if (language != static_cast<uint8_t>(Language::ZH_TW)) {
    language = static_cast<uint8_t>(Language::ZH_TW);
    needsResave = true;
  }
#endif

  // Migrate the split-build region marker before enforcing the current rule
  // that UI language and service region move together.
  const char* langSku = doc["langSku"] | "";
  const uint8_t storedProfile = doc["contentProfile"].is<uint8_t>() ? doc["contentProfile"].as<uint8_t>() : UINT8_MAX;
  if (storedProfile <= static_cast<uint8_t>(ContentProfile::China)) {
    contentProfile = static_cast<ContentProfile>(storedProfile);
  } else {
    if (strcmp(langSku, "cn") == 0) {
      contentProfile = ContentProfile::China;
    } else if (strcmp(langSku, "global") == 0) {
      contentProfile = ContentProfile::Global;
    } else {
#ifdef SAMOS_PRODUCT
      contentProfile = ContentProfile::Global;
#else
      contentProfile =
          static_cast<Language>(language) == Language::ZH_CN ? ContentProfile::China : ContentProfile::Global;
#endif
    }
    needsResave = true;
  }
  if (!I18n::isLanguageAvailable(static_cast<Language>(language))) {
    language = defaultLanguageIndex();
    needsResave = true;
  }
  if (contentProfile != contentProfileForLanguage(static_cast<Language>(language))) {
    applyLanguageSelection(language);
    needsResave = true;
  }
  onboardingVersion = doc["onboardingVersion"].is<uint8_t>() ? doc["onboardingVersion"].as<uint8_t>() : 0;

  // Absent means unconfigured, which is the default.
#ifdef SAMOS_PRODUCT
  // No layout setting on SamOS: ignore/clamp any saved mask to the default
  // (0 = unconfigured) so it drops out of settings.json on the resave.
  keyboardLayouts = 0;
  if (doc["keyboardLayouts"].is<uint16_t>() && doc["keyboardLayouts"].as<uint16_t>() != 0) {
    needsResave = true;
  }
#else
  if (doc["keyboardLayouts"].is<uint16_t>()) {
    keyboardLayouts = doc["keyboardLayouts"].as<uint16_t>();
  }
#endif

  if (needsResave) {
    LOG_DBG("CPS", "Resaving settings to update format");
    requestResave();
  }

  LOG_DBG("CPS", "Settings loaded from file");

  return true;
}

bool CrossPointSettings::loadFromFile() {
  if (Storage.exists(getFilePath()) && PersistableStore<CrossPointSettings>::loadFromFile()) {
    migrateLanguageBinaryFile();
    return true;
  }

  if (Storage.exists(SETTINGS_FILE_BIN) && loadFromBinaryFile()) {
    migrateLanguageBinaryFile();
    if (saveToFile()) {
      Storage.rename(SETTINGS_FILE_BIN, SETTINGS_FILE_BAK);
      LOG_DBG("CPS", "Migrated settings.bin to settings.json");
      return true;
    }
    LOG_ERR("CPS", "Failed to save migrated settings to JSON");
    return false;
  }

  // No settings file: an old standalone language selection can still be migrated.
  return migrateLanguageBinaryFile();
}

bool CrossPointSettings::migrateLanguageBinaryFile() {
  // V1_LANGUAGES / V1_LANGUAGE_COUNT are emitted by gen_i18n.py with the
  // frozen enum order from the original binary format.
  if (!Storage.exists(LANG_FILE_BIN)) return false;

  HalFile file;
  if (!Storage.openFileForRead("CPS", LANG_FILE_BIN, file)) return false;

  uint8_t version = 0;
  uint8_t oldIndex = 0;
  if (!serialization::readPod(file, version) || version != 1 || !serialization::readPod(file, oldIndex) ||
      oldIndex >= V1_LANGUAGE_COUNT) {
    LOG_ERR("CPS", "Invalid or truncated language.bin");
    return false;
  }

  applyLanguageSelection(static_cast<uint8_t>(V1_LANGUAGES[oldIndex]));
  Storage.rename(LANG_FILE_BIN, LANG_FILE_BAK);
  saveToFile();
  LOG_DBG("CPS", "Migrated language.bin into settings.json");
  return true;
}

bool CrossPointSettings::loadFromBinaryFile() {
  HalFile inputFile;
  if (!Storage.openFileForRead("CPS", SETTINGS_FILE_BIN, inputFile)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(storeMutex);

  uint8_t version = 0;
  if (!serialization::readPod(inputFile, version) || version != SETTINGS_FILE_VERSION) {
    LOG_ERR("CPS", "Deserialization failed: Unknown version %u", version);
    return false;
  }

  uint8_t fileSettingsCount = 0;
  constexpr size_t LEGACY_SETTING_COUNT = 28;
  std::array<uint8_t, LEGACY_SETTING_COUNT> values{};
  if (!serialization::readPod(inputFile, fileSettingsCount) || fileSettingsCount > values.size()) {
    LOG_ERR("CPS", "Deserialization failed: Invalid settings count %u", fileSettingsCount);
    return false;
  }
  for (uint8_t i = 0; i < fileSettingsCount; i++) {
    if (!serialization::readPod(inputFile, values[i])) {
      LOG_ERR("CPS", "Deserialization failed: Truncated setting %u", i);
      return false;
    }
  }

  auto value = [&](const size_t index, const uint8_t current) {
    return index < fileSettingsCount ? values[index] : current;
  };
  auto validated = [&](const size_t index, const uint8_t current, const uint8_t maxValue) {
    const uint8_t next = value(index, current);
    return next < maxValue ? next : current;
  };

  sleepScreen = validated(0, sleepScreen, SLEEP_SCREEN_MODE_COUNT);
  extraParagraphSpacing = value(1, extraParagraphSpacing);
  shortPwrBtn = validated(2, shortPwrBtn, SHORT_PWRBTN_COUNT);
  statusBar = validated(3, statusBar, STATUS_BAR_MODE_COUNT);
  orientation = validated(4, orientation, ORIENTATION_COUNT);
  frontButtonLayout = validated(5, frontButtonLayout, FRONT_BUTTON_LAYOUT_COUNT);
  sideButtonLayout = validated(6, sideButtonLayout, SIDE_BUTTON_LAYOUT_COUNT);
  if (fileSettingsCount > 7) {
    const uint8_t legacyFontFamily = values[7];
    if (legacyFontFamily < BUILTIN_FONT_COUNT) {
      fontFamily = legacyFontFamily;
    } else if (legacyFontFamily == LEGACY_OPENDYSLEXIC) {
      fontFamily = NOTOSERIF;
      copyToField(sdFontFamilyName, "OpenDyslexic", sizeof(sdFontFamilyName));
    }
  }
  if (fileSettingsCount > 8) {
    const uint8_t legacyFontSize = validated(8, 1, LEGACY_FONT_SIZE_MAX + 1);
    fontPointSize = 12 + legacyFontSize * 2;
  }
  // Binary files predate the five-step line-spacing scale: same
  // migration as fromJson() (old TIGHT..EXTRA_WIDE 0..3 -> step
  // 1..4 -> percent 40..100, identical line factor).
  if (fileSettingsCount > 9) {
    const uint8_t step = values[9] < EXTRA_WIDE ? static_cast<uint8_t>(values[9] + 1)
                                                : static_cast<uint8_t>(EXTRA_WIDE);
    lineSpacing = static_cast<uint8_t>(20 + 20 * step);
  }
  paragraphAlignment = validated(10, paragraphAlignment, PARAGRAPH_ALIGNMENT_COUNT);
  if (fileSettingsCount > 11) {
    sleepTimeoutMinutes = sleepTimeoutEnumToMinutes(validated(11, SLEEP_10_MIN, SLEEP_TIMEOUT_COUNT));
  }
  refreshFrequency = validated(12, refreshFrequency, REFRESH_FREQUENCY_COUNT);
  screenMargin = value(13, screenMargin);
  sleepScreenCoverMode = validated(14, sleepScreenCoverMode, SLEEP_SCREEN_COVER_MODE_COUNT);
  textAntiAliasing = value(15, textAntiAliasing);
  hideBatteryPercentage = validated(16, hideBatteryPercentage, HIDE_BATTERY_PERCENTAGE_COUNT);
  longPressButtonBehavior = validated(17, longPressButtonBehavior, LONG_PRESS_BUTTON_BEHAVIOR_COUNT);
  hyphenationEnabled = value(18, hyphenationEnabled);
  sleepScreenCoverFilter = validated(19, sleepScreenCoverFilter, SLEEP_SCREEN_COVER_FILTER_COUNT);
#ifdef SAMOS_LEGACY_PRODUCT
  uiTheme = INX;
  enforceProductLayout();
#else
  uiTheme = value(20, uiTheme);
#endif
  frontButtonBack = validated(21, frontButtonBack, FRONT_BUTTON_HARDWARE_COUNT);
  frontButtonConfirm = validated(22, frontButtonConfirm, FRONT_BUTTON_HARDWARE_COUNT);
  frontButtonLeft = validated(23, frontButtonLeft, FRONT_BUTTON_HARDWARE_COUNT);
  frontButtonRight = validated(24, frontButtonRight, FRONT_BUTTON_HARDWARE_COUNT);
  fadingFix = value(25, fadingFix);
  embeddedStyle = value(26, embeddedStyle);
  frontButtonFollowOrientation = value(27, frontButtonFollowOrientation);

  if (fileSettingsCount >= 25) {
    validateFrontButtonMapping(*this);
  } else {
    applyLegacyFrontButtonLayout(*this);
  }
  applyLegacyStatusBarSettings(*this);

  LOG_DBG("CPS", "Settings loaded from binary file");
  return true;
}

CrossPointSettings::StatusBarSpec CrossPointSettings::statusBarSpec() const {
  StatusBarSpec spec;
  spec.showChapterPageCount = statusBarChapterPageCount != 0;
  spec.showBookProgressPercent = statusBarBookProgressPercentage != 0;
  spec.titleMode = statusBarTitle;
  spec.showBattery = statusBarBattery != 0;
  spec.showBatteryPercent = hideBatteryPercentage == HIDE_NEVER;
  spec.clockMode = statusBarClock;
  spec.clock12h = clockFormat == 1;
  spec.progressBarMode = statusBarProgressBar;
  spec.progressBarHeightPx =
      statusBarProgressBar != HIDE_PROGRESS ? static_cast<uint8_t>((statusBarProgressBarThickness + 1) * 2) : 0;
  spec.xtcMode = xtcStatusBarMode;
  return spec;
}

ReaderRenderSpec CrossPointSettings::readerRenderSpec(const uint16_t viewportWidth,
                                                      const uint16_t viewportHeight) const {
  ReaderRenderSpec spec;
  spec.fontId = getReaderFontId();
  spec.lineCompression = getReaderLineCompression();
  spec.extraParagraphSpacing = extraParagraphSpacing;
  spec.firstLineIndent = firstLineIndent;
  spec.paragraphIndentSpaces = paragraphIndentSpaces;
  spec.characterSpacing = getCharacterSpacing();
  spec.wordSpacingPercent = wordSpacing;
  spec.paragraphAlignment = paragraphAlignment;
  spec.viewportWidth = viewportWidth;
  spec.viewportHeight = viewportHeight;
  spec.hyphenationEnabled = hyphenationEnabled != 0;
  spec.embeddedStyle = embeddedStyle != 0;
  spec.imageRendering = imageRendering;
  spec.focusReadingEnabled = focusReadingEnabled != 0;
  return spec;
}

float CrossPointSettings::getReaderLineCompression() const {
  // Free percent 0..160 (v3.40) on the old eight-step scale's line:
  // v3.10 set 20%/40%/60%/80%/100% at 0.9125 / 0.975 / 1.0375 /
  // 1.10 / 1.1625 (equal 0.0625 per 20%), v3.11 extended it with
  // 120% = 1.225, 140% = 1.2875, 160% = 1.35. The factor is
  // therefore 0.9125 + (percent - 20) * 0.003125 for every percent:
  // old labels keep their exact factors (anchors unmoved), values
  // between interpolate, and 0% lands at 0.85 -- lines tighter than
  // the font's advance but still a positive line height, so layout
  // cannot divide by or step zero. The percent is clamped here as
  // the last line of defence whatever storage held. The factor is
  // part of the section-cache key (ReaderRenderSpec), so a changed
  // percent repaginates on next open and progress restores by
  // offset as before.
  const int percent = std::clamp<int>(lineSpacing, LINE_SPACING_MIN, LINE_SPACING_MAX);
  return 0.9125f + static_cast<float>(percent - 20) * 0.003125f;
}

unsigned long CrossPointSettings::getSleepTimeoutMs() const {
  if (sleepTimeoutMinutes >= SLEEP_TIMEOUT_NEVER_MINUTES) return 0UL;
  const uint8_t minutes =
      std::clamp(sleepTimeoutMinutes, MIN_SLEEP_TIMEOUT_MINUTES, static_cast<uint8_t>(SLEEP_TIMEOUT_NEVER_MINUTES - 1));
  return static_cast<unsigned long>(minutes) * 60UL * 1000UL;
}

#ifdef SAMOS_LEGACY_PRODUCT
uint8_t CrossPointSettings::samSleepScreenMode() const {
  if (samPowerOffScreen == SAM_POWER_OFF_BLANK) return BLANK;
  if (samPowerOffScreen == SAM_POWER_OFF_SAME) {
    switch (samStandbyFace) {
      case SAM_STANDBY_PICTURE:
        return CUSTOM;
      case SAM_STANDBY_COVER:
        return COVER_CUSTOM;  // the book being read, else the picture, as Standby
      case SAM_STANDBY_KEEP_PAGE:
        return QUICK_RESUME;
      default:
        break;  // the calendar would show a clock that no longer runs
    }
  }
  return sleepScreen == DARK ? DARK : LIGHT;
}
#endif

uint64_t CrossPointSettings::getDailyGoalMs() const {
  switch (dailyGoalTarget) {
    case DAILY_GOAL_15_MIN:
      return 15ULL * 60ULL * 1000ULL;
    case DAILY_GOAL_30_MIN:
    default:
      return 30ULL * 60ULL * 1000ULL;
    case DAILY_GOAL_45_MIN:
      return 45ULL * 60ULL * 1000ULL;
    case DAILY_GOAL_60_MIN:
      return 60ULL * 60ULL * 1000ULL;
  }
}

int CrossPointSettings::getRefreshFrequency() const {
  switch (refreshFrequency) {
    case REFRESH_1:
      return 1;
    case REFRESH_5:
      return 5;
    case REFRESH_10:
      return 10;
    case REFRESH_15:
    default:
      return 15;
    case REFRESH_30:
      return 30;
    case REFRESH_NEVER:
      // Effectively disables the periodic full refresh; the page counter
      // counts down from here and never reaches the threshold in practice.
      return std::numeric_limits<int>::max();
  }
}

void CrossPointSettings::clearSdFontFamily() {
  sdFontFamilyName[0] = '\0';
  sdFontFlashPreload = 0;
  fontFamily = NOTOSANS;
#ifndef CROSSMUX_UI_PROFILE_HIGH_DPI
  fontPointSize =
      snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES), fontPointSize);
#endif
  saveToFile();
}

int CrossPointSettings::getReaderFontId() const {
  // Check SD card font first
  if (sdFontFamilyName[0] != '\0' && sdFontIdResolver) {
    int id = sdFontIdResolver(sdFontResolverCtx, sdFontFamilyName, fontPointSize);
    if (id != 0) return id;
    // Fall through to built-in if SD font not found
  }

  // A built-in family only exists at BUILTIN_READER_POINT_SIZES, so a size
  // carried over from an SD family may not be one of them. ensureLoaded()
  // normally persists the snap; snap again here (without allocating — this runs
  // in the page render loop) so rendering is correct even before it has run.
  const uint8_t pt =
      snapToNearestPointSize(BUILTIN_READER_POINT_SIZES, std::size(BUILTIN_READER_POINT_SIZES), fontPointSize);
  if (UiHighDpiProfile::enabled) return UiHighDpiProfile::reader12FontId;
  const bool sans = (fontFamily == NOTOSANS);
  switch (pt) {
    case 12:
      return sans ? NOTOSANS_12_FONT_ID : NOTOSERIF_12_FONT_ID;
    case 16:
      return sans ? NOTOSANS_16_FONT_ID : NOTOSERIF_16_FONT_ID;
    case 18:
      return sans ? NOTOSANS_18_FONT_ID : NOTOSERIF_18_FONT_ID;
    case 14:
    default:
      return sans ? NOTOSANS_14_FONT_ID : NOTOSERIF_14_FONT_ID;
  }
}
