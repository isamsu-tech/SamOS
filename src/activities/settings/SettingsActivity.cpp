#include "SettingsActivity.h"

#include <BoardConfig.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#if (FREEINK_DEVICE_MURPHY_M4 || FREEINK_CAP_HAPTIC) && !defined(SIMULATOR)
#include <HalGPIO.h>
#endif
#include <Memory.h>
#include <WiFi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>

#include "AboutActivity.h"
#include "AppVisibilitySettingsActivity.h"
#include "BluetoothSettingsActivity.h"
#include "ButtonRemapActivity.h"
#include "ClearCacheActivity.h"
#include "ClockSettingsActivity.h"
#include "CrossPointSettings.h"
#include "DictionaryDownloadActivity.h"
#include "FontDownloadActivity.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "FontLibraryActivity.h"
#include "SamProfileActivity.h"
#include "activities/util/ImageViewerActivity.h"
#include "components/SamPageUi.h"
#include "components/SamProfile.h"
#endif
#include "HomeButtonSettingsActivity.h"
#include "InxItemLayout.h"
#ifndef SAMOS_PRODUCT
#include "KOReaderSettingsActivity.h"
#endif
#include "KeyboardLayoutsActivity.h"
#include "LanguageSelectActivity.h"
#include "MappedInputManager.h"
#include "OpdsServerListActivity.h"
#ifndef SAMOS_PRODUCT
#include "OtaUpdateActivity.h"
#endif
#include "ReadingStatsSettingsActivity.h"
#include "SdCardFontSystem.h"
#ifndef SAMOS_PRODUCT
#include "SdFirmwareUpdateActivity.h"
#endif
#include "SettingsList.h"
#include "SilentRestart.h"
#include "StatusBarSettingsActivity.h"
#include "TextSettingsActivity.h"
#include "activities/home/FileBrowserActivity.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/plugins/PluginCatalogActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/IntervalSelectionActivity.h"
#include "components/SubpageLayout.h"
#include "components/UITheme.h"
#include "components/UIThemeTokens.h"
#include "components/UiAppHelpers.h"
#include "fontIds.h"
#include "util/ButtonNavigator.h"
#include "util/ReadingBackground.h"
#include "util/SystemSettingsReset.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "activities/settings/SamOptionListActivity.h"
#include "util/SamStorageLayout.h"
#endif
#ifdef SAMOS_PRODUCT
#include "activities/settings/SamAlarmActivity.h"
#include "activities/settings/SamTouchZoneActivity.h"
#include "activities/settings/SamWebDavSettingsActivity.h"
#include "sam/SamUiFont.h"
#endif

namespace fui = freeink::ui;

namespace {
// Image pickers open where SamOS keeps pictures; other builds start at the root.
#ifdef SAMOS_LEGACY_PRODUCT
constexpr const char* kImagePickerStart = SamStorageLayout::IMAGES;
#else
constexpr const char* kImagePickerStart = "/";
#endif
constexpr StrId OK_OPTION[] = {StrId::STR_OK_BUTTON};
constexpr uint64_t BYTES_PER_TENTH_GB = 100000000ULL;

enum class AboutRow : uint8_t {
  FirmwareName,
  FirmwareVersion,
  License,
  DeviceModel,
  ChipModel,
  ChipTemperature,
  WifiMacAddress,
  Uptime,
  HeapFreeTotal,
  LargestHeapBlock,
  PsramHeapFreeTotal,
  SdUsedTotal,
  Count,
};

enum class StorageLoadState : uint8_t { Loading, Available, Unavailable };

class InxAboutActivity final : public Activity {
 public:
  InxAboutActivity(GfxRenderer& renderer, MappedInputManager& mappedInput) : Activity("About", renderer, mappedInput) {}

  void onEnter() override {
    Activity::onEnter();
    heapInfo = HalSystem::getHeapInfo();
    deviceName = BoardConfig::ACTIVE.name;
#ifdef SIMULATOR
    chipModel = "Simulator";
    wifiMacAvailable = HalSystem::getDeviceId(wifiMac);
    uptimeSeconds = millis() / 1000;
#else
    chipModel = HalSystem::getChipModel();
    wifiMacAvailable = HalSystem::getWifiStationMac(wifiMac);
    float temperature = 0.0f;
    temperatureAvailable = HalSystem::getChipTemperatureCelsius(temperature);
    if (temperatureAvailable) chipTemperatureCelsius = static_cast<int>(std::lround(temperature));
    uptimeSeconds = HalSystem::getUptimeSeconds();
#endif
    storageLoadState = StorageLoadState::Loading;
    requestUpdateAndWait();
    storageLoadState =
        Storage.getSpace(sdTotalBytes, sdFreeBytes) ? StorageLoadState::Available : StorageLoadState::Unavailable;
    requestUpdate();
  }

  void loop() override {
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      finish();
      return;
    }

    const int pageItems = GUI.getListPageItems(contentRect().height, false);
    if (pageItems <= 0 || rowCount() <= pageItems) return;
    int nextPageStart = pageStart;
    const auto swipe = mappedInput.wasSwipe();
    if (mappedInput.wasReleased(MappedInputManager::Button::NavNext) || swipe == MappedInputManager::SwipeDir::Up) {
      nextPageStart = ButtonNavigator::nextPageIndex(pageStart, rowCount(), pageItems);
    } else if (mappedInput.wasReleased(MappedInputManager::Button::NavPrevious) ||
               swipe == MappedInputManager::SwipeDir::Down) {
      nextPageStart = ButtonNavigator::previousPageIndex(pageStart, rowCount(), pageItems);
    }
    if (nextPageStart == pageStart) return;
    pageStart = nextPageStart;
    requestUpdate();
  }

  void render(RenderLock&&) override {
    renderer.clearScreen();
    const auto& metrics = UITheme::getInstance().getMetrics();
  (void)metrics;
    const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
    GUI.drawHeader(renderer, Rect{safeArea.x, safeArea.y + metrics.topPadding, safeArea.width, metrics.headerHeight},
                   tr(STR_ABOUT));
    const Rect content = contentRect();
    GUI.drawList(
        renderer, content, rowCount(), pageStart,
        [this](const int index) {
          static constexpr StrId LABELS[] = {
              StrId::STR_ABOUT_FIRMWARE_NAME,
              StrId::STR_ABOUT_FIRMWARE_VERSION,
              StrId::STR_ABOUT_LICENSE,
              StrId::STR_ABOUT_DEVICE_MODEL,
              StrId::STR_ABOUT_CHIP_MODEL,
              StrId::STR_ABOUT_CHIP_TEMPERATURE,
              StrId::STR_ABOUT_WIFI_MAC_ADDRESS,
              StrId::STR_ABOUT_UPTIME,
              StrId::STR_ABOUT_HEAP_FREE_TOTAL,
              StrId::STR_ABOUT_LARGEST_HEAP_BLOCK,
              StrId::STR_ABOUT_PSRAM_HEAP_FREE_TOTAL,
              StrId::STR_ABOUT_SD_USED_TOTAL,
          };
          static_assert(sizeof(LABELS) / sizeof(*LABELS) == static_cast<size_t>(AboutRow::Count));
          return std::string(I18N.get(LABELS[static_cast<size_t>(rowAt(index))]));
        },
        nullptr, nullptr, [this](const int index) { return rowValue(rowAt(index)); }, false, nullptr, false);
    const bool canPage = rowCount() > GUI.getListPageItems(content.height, false);
    const auto labels =
        mappedInput.mapLabels(tr(STR_BACK), "", canPage ? tr(STR_DIR_UP) : "", canPage ? tr(STR_DIR_DOWN) : "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
  }

 private:
  Rect contentRect() const {
    const auto& metrics = UITheme::getInstance().getMetrics();
    const Rect safeArea = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
    return Rect{safeArea.x, safeArea.y + metrics.topPadding + metrics.headerHeight, safeArea.width,
                safeArea.height - metrics.topPadding - metrics.headerHeight};
  }

  bool hasPsram() const {
#ifdef SIMULATOR
    return false;
#else
    return heapInfo.totalPsramBytes > 0;
#endif
  }

  int rowCount() const {
    constexpr int psramRows = 1;
    return static_cast<int>(AboutRow::Count) - (hasPsram() ? 0 : psramRows);
  }

  AboutRow rowAt(const int index) const {
    if (!hasPsram() && index >= static_cast<int>(AboutRow::PsramHeapFreeTotal)) {
      return static_cast<AboutRow>(index + 1);
    }
    return static_cast<AboutRow>(index);
  }

  std::string rowValue(const AboutRow row) const {
    char value[48];
    switch (row) {
      case AboutRow::FirmwareName:
        return tr(STR_CROSSPOINT);
      case AboutRow::FirmwareVersion:
        return CROSSPOINT_VERSION;
      case AboutRow::DeviceModel:
        return deviceName ? deviceName : tr(STR_NOT_AVAILABLE);
      case AboutRow::ChipModel:
        return chipModel ? chipModel : tr(STR_NOT_AVAILABLE);
      case AboutRow::WifiMacAddress:
        if (!wifiMacAvailable) return tr(STR_NOT_AVAILABLE);
        snprintf(value, sizeof(value), "%02X:%02X:%02X:%02X:%02X:%02X", wifiMac[0], wifiMac[1], wifiMac[2], wifiMac[3],
                 wifiMac[4], wifiMac[5]);
        return value;
      case AboutRow::ChipTemperature:
        if (!temperatureAvailable) return tr(STR_NOT_AVAILABLE);
        snprintf(value, sizeof(value), "%d", chipTemperatureCelsius);
        return value;
      case AboutRow::Uptime: {
        const uint64_t totalMinutes = uptimeSeconds / 60;
        snprintf(value, sizeof(value), "%llu:%02llu:%02llu", static_cast<unsigned long long>(totalMinutes / (24 * 60)),
                 static_cast<unsigned long long>(totalMinutes / 60 % 24),
                 static_cast<unsigned long long>(totalMinutes % 60));
        return value;
      }
      case AboutRow::HeapFreeTotal:
        snprintf(value, sizeof(value), "%lu / %lu", static_cast<unsigned long>(heapInfo.freeBytes / 1024),
                 static_cast<unsigned long>(heapInfo.totalBytes / 1024));
        return value;
      case AboutRow::LargestHeapBlock:
        snprintf(value, sizeof(value), "%lu", static_cast<unsigned long>(heapInfo.largestFreeBlockBytes / 1024));
        return value;
      case AboutRow::PsramHeapFreeTotal:
#ifdef SIMULATOR
        return tr(STR_NOT_AVAILABLE);
#else
        snprintf(value, sizeof(value), "%lu / %lu", static_cast<unsigned long>(heapInfo.freePsramBytes / 1024),
                 static_cast<unsigned long>(heapInfo.totalPsramBytes / 1024));
        return value;
#endif
      case AboutRow::License:
        // MIT: the notice travels with the firmware (full text: LICENSE, and the install site).
        return "MIT";
      case AboutRow::SdUsedTotal: {
        switch (storageLoadState) {
          case StorageLoadState::Loading:
            return tr(STR_LOADING);
          case StorageLoadState::Unavailable:
            return tr(STR_NOT_AVAILABLE);
          case StorageLoadState::Available:
            break;
        }
        const uint64_t usedTenths = (sdTotalBytes - sdFreeBytes + BYTES_PER_TENTH_GB / 2) / BYTES_PER_TENTH_GB;
        const uint64_t totalTenths = (sdTotalBytes + BYTES_PER_TENTH_GB / 2) / BYTES_PER_TENTH_GB;
        snprintf(value, sizeof(value), "%llu.%llu / %llu.%llu", static_cast<unsigned long long>(usedTenths / 10),
                 static_cast<unsigned long long>(usedTenths % 10), static_cast<unsigned long long>(totalTenths / 10),
                 static_cast<unsigned long long>(totalTenths % 10));
        return value;
      }
      case AboutRow::Count:
        return {};
    }
    return {};
  }

  HalSystem::HeapInfo heapInfo{};
  HalSystem::DeviceId wifiMac{};
  const char* deviceName = nullptr;
  const char* chipModel = nullptr;
  uint64_t uptimeSeconds = 0;
  uint64_t sdTotalBytes = 0;
  uint64_t sdFreeBytes = 0;
  int chipTemperatureCelsius = 0;
  bool wifiMacAvailable = false;
  bool temperatureAvailable = false;
  StorageLoadState storageLoadState = StorageLoadState::Loading;
  int pageStart = 0;
};

#ifdef SAMOS_LEGACY_PRODUCT
// Thin-line row icons for the scrolling settings page (settings-mockup.png),
// drawn procedurally in a 32-unit box so every row shares one weight and no
// bitmap assets are added. `ink`/`bg` swap on the focused (inverted) row.
void drawSamSettingIcon(fui::DrawTarget& target, const SettingInfo& setting, const fui::Rect box,
                        const fui::Color ink, const fui::Color bg, fui::TextStyle textStyle) {
  const auto paint = fui::Paint::solid(ink);
  const auto bgPaint = fui::Paint::solid(bg);
  const auto X = [&](const int v) { return static_cast<int16_t>(box.x + v * box.width / 32); };
  const auto Y = [&](const int v) { return static_cast<int16_t>(box.y + v * box.height / 32); };
  const auto line = [&](const int x1, const int y1, const int x2, const int y2, const int w = 2) {
    target.line({X(x1), Y(y1)}, {X(x2), Y(y2)}, static_cast<uint8_t>(w), paint);
  };
  const auto rect = [&](const int x, const int y, const int w, const int h, const int radius = 0) {
    target.stroke(fui::Rect{X(x), Y(y), static_cast<int16_t>(w * box.width / 32),
                            static_cast<int16_t>(h * box.height / 32)},
                  paint, 2, static_cast<uint8_t>(radius * box.width / 32));
  };
  const auto circle = [&](const int cx, const int cy, const int r, const bool filled = false) {
    const fui::Rect bounds{X(cx - r), Y(cy - r), static_cast<int16_t>(2 * r * box.width / 32),
                           static_cast<int16_t>(2 * r * box.height / 32)};
    if (filled)
      target.fill(bounds, paint, static_cast<uint8_t>(bounds.width / 2));
    else
      target.stroke(bounds, paint, 2, static_cast<uint8_t>(bounds.width / 2));
  };
  const auto glyph = [&](const char* text) {
    textStyle.color = ink;
    textStyle.bold = true;
    textStyle.maxLines = 1;
    textStyle.align = fui::TextAlign::Center;
    target.text(box, text, textStyle);
  };
  const auto clock = [&] {
    circle(16, 16, 11);
    line(16, 16, 16, 9);
    line(16, 16, 21, 19);
  };
  const auto power = [&] {
    line(16, 4, 16, 14, 3);
    // Open-top ring: circle with the top arc erased back to the row colour.
    circle(16, 18, 10);
    target.fill(fui::Rect{X(12), Y(5), static_cast<int16_t>(8 * box.width / 32),
                          static_cast<int16_t>(6 * box.height / 32)},
                bgPaint);
    line(16, 4, 16, 14, 3);
  };
  const auto image = [&] {
    rect(4, 7, 24, 18, 3);
    circle(11, 13, 2, true);
    line(5, 23, 13, 15);
    line(13, 15, 18, 20);
    line(18, 20, 22, 16);
    line(22, 16, 27, 23);
  };
  const auto book = [&] {
    line(16, 8, 8, 5);
    line(8, 5, 8, 26);
    line(8, 26, 16, 29);
    line(16, 8, 24, 5);
    line(24, 5, 24, 26);
    line(24, 26, 16, 29);
    line(16, 8, 16, 29);
  };
  const auto globe = [&] {
    circle(16, 16, 11);
    line(5, 16, 27, 16);
    line(16, 5, 11, 16);
    line(11, 16, 16, 27);
    line(16, 5, 21, 16);
    line(21, 16, 16, 27);
  };

  const auto field = setting.valuePtr;
  if (field == &CrossPointSettings::samUiFontFamily) return glyph("Aa");
  if (field == &CrossPointSettings::samUiFontSize) return glyph("A");
  if (field == &CrossPointSettings::sleepTimeoutMinutes) return clock();
  if (field == &CrossPointSettings::samAutoOffIndex) return power();
  if (field == &CrossPointSettings::hideBatteryPercentage) {
    rect(3, 10, 22, 12, 3);
    line(28, 14, 28, 18, 3);
    target.fill(fui::Rect{X(6), Y(13), static_cast<int16_t>(10 * box.width / 32),
                          static_cast<int16_t>(6 * box.height / 32)},
                paint);
    return;
  }
  if (field == &CrossPointSettings::refreshFrequency) {
    circle(16, 16, 10);
    target.fill(fui::Rect{X(19), Y(3), static_cast<int16_t>(9 * box.width / 32),
                          static_cast<int16_t>(8 * box.height / 32)},
                bgPaint);
    line(26, 4, 26, 11);
    line(26, 11, 19, 11);
    return;
  }
  if (field == &CrossPointSettings::screenInverted) {
    circle(15, 16, 11, true);
    target.fill(fui::Rect{X(13), Y(4), static_cast<int16_t>(18 * box.width / 32),
                          static_cast<int16_t>(24 * box.height / 32)},
                bgPaint, static_cast<uint8_t>(9 * box.width / 32));
    return;
  }
  if (field == &CrossPointSettings::readingBackgroundEnabled || field == &CrossPointSettings::imageRendering ||
      field == &CrossPointSettings::imageScaling)
    return image();
  if (field == &CrossPointSettings::orientation) {
    rect(10, 4, 12, 24, 3);
    line(14, 24, 18, 24);
    return;
  }
  if (field == &CrossPointSettings::readerMenuStyle) {
    line(11, 9, 26, 9);
    line(11, 16, 26, 16);
    line(11, 23, 26, 23);
    circle(6, 9, 1, true);
    circle(6, 16, 1, true);
    circle(6, 23, 1, true);
    return;
  }
  if (field == &CrossPointSettings::libraryUseMetadata) {
    rect(7, 5, 18, 22, 2);
    line(12, 5, 12, 27);
    line(16, 12, 22, 12);
    line(16, 18, 22, 18);
    return;
  }
  if (field == &CrossPointSettings::removeReadBooksFromRecents) {
    circle(16, 16, 11);
    line(10, 16, 14, 21, 3);
    line(14, 21, 22, 10, 3);
    return;
  }
  if (field == &CrossPointSettings::moveFinishedToReadFolder) {
    line(4, 9, 12, 9);
    line(12, 9, 15, 13);
    line(15, 13, 28, 13);
    line(28, 13, 28, 25);
    line(28, 25, 4, 25);
    line(4, 25, 4, 9);
    return;
  }
  if (field == &CrossPointSettings::showHiddenFiles) {
    line(3, 16, 10, 9);
    line(10, 9, 22, 9);
    line(22, 9, 29, 16);
    line(29, 16, 22, 23);
    line(22, 23, 10, 23);
    line(10, 23, 3, 16);
    circle(16, 16, 4);
    return;
  }
  if (setting.nameId == StrId::STR_DICTIONARY) {
    rect(8, 4, 17, 24, 2);
    line(13, 4, 13, 28);
    return glyph("A");
  }

  switch (setting.action) {
    case SettingAction::TextSettings:
      return book();
    case SettingAction::ManageDictionaries:
      rect(8, 4, 17, 24, 2);
      line(13, 4, 13, 28);
      line(17, 12, 22, 12);
      line(17, 18, 22, 18);
      return;
    case SettingAction::CustomiseStatusBar:
      rect(4, 7, 24, 18, 3);
      line(4, 13, 28, 13);
      circle(23, 10, 1, true);
      return;
    case SettingAction::ReadingStatsSettings:
      line(6, 5, 6, 27);
      line(6, 27, 27, 27);
      rect(10, 18, 4, 9);
      rect(17, 13, 4, 14);
      rect(24, 8, 4, 19);
      return;
    case SettingAction::Network:
      line(5, 13, 11, 8);
      line(11, 8, 21, 8);
      line(21, 8, 27, 13);
      line(9, 18, 13, 14);
      line(13, 14, 19, 14);
      line(19, 14, 23, 18);
      circle(16, 24, 2, true);
      return;
    case SettingAction::Bluetooth:
      line(11, 8, 21, 16);
      line(21, 16, 11, 24);
      line(11, 24, 11, 8);
      line(11, 8, 21, 16);
      line(16, 12, 16, 20);
      return;
    case SettingAction::OPDSBrowser:
      return globe();
    case SettingAction::ClearCache:
      line(6, 9, 26, 9, 3);
      line(12, 9, 12, 5);
      line(12, 5, 20, 5);
      line(20, 5, 20, 9);
      line(9, 9, 11, 27);
      line(11, 27, 21, 27);
      line(21, 27, 23, 9);
      line(14, 14, 14, 22);
      line(18, 14, 18, 22);
      return;
    case SettingAction::AppVisibility:
      rect(5, 5, 10, 10, 2);
      rect(17, 5, 10, 10, 2);
      rect(5, 17, 10, 10, 2);
      rect(17, 17, 10, 10, 2);
      return;
    case SettingAction::ClockSettings:
      return clock();
    case SettingAction::RestoreSystemSettings:
      circle(16, 16, 10);
      target.fill(fui::Rect{X(3), Y(3), static_cast<int16_t>(9 * box.width / 32),
                          static_cast<int16_t>(8 * box.height / 32)},
                bgPaint);
      line(5, 4, 5, 11);
      line(5, 11, 12, 11);
      return;
    case SettingAction::Language:
      return globe();
    case SettingAction::About:
      circle(16, 16, 11);
      circle(16, 11, 1, true);
      line(16, 15, 16, 22, 3);
      return;
    case SettingAction::SamGestures:
      line(8, 26, 8, 14);
      line(8, 14, 12, 10);
      line(12, 10, 12, 20);
      line(12, 20, 16, 8);
      line(16, 8, 16, 20);
      line(16, 20, 20, 12);
      line(20, 12, 20, 22);
      line(20, 22, 24, 18);
      line(24, 18, 24, 26);
      line(8, 26, 24, 26);
      return;
    case SettingAction::SamKeys:
      rect(4, 9, 24, 15, 3);
      circle(9, 14, 1, true);
      circle(14, 14, 1, true);
      circle(19, 14, 1, true);
      circle(24, 14, 1, true);
      line(10, 20, 22, 20, 3);
      return;
    case SettingAction::SamScreenRepair:
      rect(5, 7, 22, 15, 2);
      line(16, 22, 16, 27);
      line(10, 27, 22, 27);
      line(16, 10, 16, 17);
      line(12, 14, 20, 14);
      return;
#ifdef SAMOS_PRODUCT
    case SettingAction::SamAlarm:
      circle(16, 18, 10);
      line(16, 18, 16, 12);
      line(16, 18, 20, 20);
      line(8, 7, 12, 10);
      line(24, 7, 20, 10);
      return;
    case SettingAction::SamTouchZones:
      rect(7, 4, 18, 24, 3);
      line(13, 4, 13, 28);
      line(19, 4, 19, 28);
      line(7, 12, 25, 12);
      line(7, 20, 25, 20);
      return;
    case SettingAction::SamWebDavSync:
      circle(13, 20, 7);
      circle(21, 17, 6);
      line(7, 24, 26, 24);
      line(16, 24, 16, 12);
      line(11, 16, 16, 11);
      line(21, 16, 16, 11);
      return;
    case SettingAction::SamPowerOff:
      return power();
#endif
    default:
      circle(16, 16, 4);
      return;
  }
}
#endif  // SAMOS_LEGACY_PRODUCT
}  // namespace

SettingsActivity::SettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiTabListActivity("Settings", renderer, mappedInput) {}

#ifdef SAMOS_LEGACY_PRODUCT
void SettingsActivity::reorganizeSamSettings() {
  // These bounded vectors live only with this Activity and are released with
  // the other lists before a memory-hungry child. Moves retain all enum values,
  // persistence keys, accessors and action handlers without cloning settings.
  librarySettings.reserve(6);
  connectionSettings.reserve(8);
  const auto moveMatching = [](std::vector<SettingInfo>& source, std::vector<SettingInfo>& destination,
                               const auto& matches) {
    for (auto it = source.begin(); it != source.end();) {
      if (matches(*it)) {
        destination.push_back(std::move(*it));
        it = source.erase(it);
      } else {
        ++it;
      }
    }
  };
  const auto removeMatching = [](std::vector<SettingInfo>& list, const auto& matches) {
    list.erase(std::remove_if(list.begin(), list.end(), matches), list.end());
  };

  // Rows that live on their own pages or do nothing on this device leave the lists:
  // - the Standby & power-off page has what Standby and power-off show, the picture's
  //   fit and filter, when Standby starts and when it powers off;
  // - every touch gesture is on the Gestures page, every key on the Keys page;
  // - Read Pico has no Confirm key for the long-press function, and plugins / SD
  //   firmware update are not part of SamOS (Profile is the card on top of Settings).
  const auto elsewhere = [](const SettingInfo& setting) {
    const auto field = setting.valuePtr;
    if (field == &CrossPointSettings::sleepScreen || field == &CrossPointSettings::standbyOverlay ||
        field == &CrossPointSettings::quickResumeSleepScreen || field == &CrossPointSettings::sleepScreenCoverMode ||
        field == &CrossPointSettings::sleepScreenCoverFilter) {
      return true;
    }
#ifndef SAMOS_PRODUCT
    // SamOS keeps the auto-standby row: it moves to the Display page below
    // (with the font rows and the standby power-off delay). Other builds
    // leave both delays on the Standby & power-off page only.
    if (field == &CrossPointSettings::sleepTimeoutMinutes) return true;
#endif
    return field == &CrossPointSettings::touchReaderControls || field == &CrossPointSettings::pageTurnGesture ||
           field == &CrossPointSettings::previousPageGesture || field == &CrossPointSettings::showReaderMenu ||
           field == &CrossPointSettings::pageTurnDirection || field == &CrossPointSettings::sideButtonLayout ||
           field == &CrossPointSettings::longPressButtonBehavior ||
           field == &CrossPointSettings::standbyShortcutEnabled || field == &CrossPointSettings::shortPwrBtn ||
           field == &CrossPointSettings::pwrBtnFootnoteBack || field == &CrossPointSettings::longPressMenuFunction ||
           setting.action == SettingAction::SdFirmwareUpdate || setting.action == SettingAction::Plugins;
  };
  for (auto* list : {&displaySettings, &readerSettings, &controlsSettings, &systemSettings}) {
    removeMatching(*list, elsewhere);
  }

  // Standby & power-off lives in Apps (one entry); Display keeps the display rows.
  // Network & Sync.
  moveMatching(systemSettings, connectionSettings, [](const SettingInfo& setting) {
    return setting.action == SettingAction::Network || setting.action == SettingAction::KOReaderSync ||
           setting.action == SettingAction::OPDSBrowser
#ifdef SAMOS_PRODUCT
           || setting.action == SettingAction::SamWebDavSync
#endif
        ;
  });
  moveMatching(controlsSettings, connectionSettings,
               [](const SettingInfo& setting) { return setting.action == SettingAction::Bluetooth; });
  // No 字型管理 entry on the settings page (v3.11 mockup): the font
  // library stays reachable from the Storage page, and the reader's own
  // font family/size live inside 文字設定. Drop the row outright instead
  // of parking it in a heading the page no longer has.
  removeMatching(readerSettings,
                 [](const SettingInfo& setting) { return setting.action == SettingAction::DownloadFonts; });
#ifdef SAMOS_PRODUCT
  // SamOS 顯示 section, first rows in this order: system font family,
  // system font size, auto-standby delay, standby power-off delay.
  moveMatching(systemSettings, displaySettings, [](const SettingInfo& setting) {
    return setting.valuePtr == &CrossPointSettings::sleepTimeoutMinutes;
  });
  {
    // Stable move-to-front in the order above; other Display rows keep
    // their relative order below them.
    const auto priority = [](const SettingInfo& setting) {
      if (setting.valuePtr == &CrossPointSettings::samUiFontFamily) return 0;
      if (setting.valuePtr == &CrossPointSettings::samUiFontSize) return 1;
      if (setting.valuePtr == &CrossPointSettings::sleepTimeoutMinutes) return 2;
      if (setting.valuePtr == &CrossPointSettings::samAutoOffIndex) return 3;
      return 4;
    };
    std::stable_sort(displaySettings.begin(), displaySettings.end(),
                     [&priority](const SettingInfo& a, const SettingInfo& b) { return priority(a) < priority(b); });
  }
#endif
  // Library & Files: how books are listed and found, and the reading cache.
  moveMatching(systemSettings, librarySettings, [](const SettingInfo& setting) {
    return setting.valuePtr == &CrossPointSettings::libraryUseMetadata ||
           setting.valuePtr == &CrossPointSettings::removeReadBooksFromRecents ||
           setting.valuePtr == &CrossPointSettings::moveFinishedToReadFolder ||
           setting.valuePtr == &CrossPointSettings::showHiddenFiles || setting.action == SettingAction::ClearCache;
  });
  // System: Gestures and Keys first, then what is left.
  systemSettings.reserve(systemSettings.size() + controlsSettings.size() + 2);
  moveMatching(controlsSettings, systemSettings, [](const SettingInfo&) { return true; });
  systemSettings.insert(systemSettings.begin(), SettingInfo::Action(StrId::STR_SAM_KEYS, SettingAction::SamKeys));
  systemSettings.insert(systemSettings.begin(),
                        SettingInfo::Action(StrId::STR_SAM_GESTURES, SettingAction::SamGestures));
#ifdef SAMOS_PRODUCT
  // Power-off last on the System page (appended here, after the controls
  // rows moved in above, so it really is the final row): easy to find, away
  // from the everyday rows so a stray tap lands on nothing destructive, and
  // it confirms first. (Standby-now lives in the control center only.)
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SAM_POWER_OFF_NOW, SettingAction::SamPowerOff));
#endif
  // About is the final row of the System page: the controls rows moved in
  // above (and Power-off) land after it in the shared list, so rotate it to
  // the end here, after every append.
  for (auto it = systemSettings.begin(); it != systemSettings.end(); ++it) {
    if (it->action == SettingAction::About) {
      std::rotate(it, it + 1, systemSettings.end());
      break;
    }
  }
  for (auto& setting : displaySettings) {
    if (setting.valuePtr == &CrossPointSettings::sleepScreenCoverMode) {
      setting.nameId = StrId::STR_SAM_COVER_FIT;
    } else if (setting.valuePtr == &CrossPointSettings::sleepScreenCoverFilter) {
      setting.nameId = StrId::STR_SAM_COVER_FILTER;
    }
  }
}

const char* SettingsActivity::samSettingDescription(const SettingInfo& setting) {
  if (setting.valuePtr == &CrossPointSettings::sleepScreen) return tr(STR_SAM_HELP_LOCK);
  if (setting.valuePtr == &CrossPointSettings::quickResumeSleepScreen) return tr(STR_SAM_HELP_KEEP_PAGE);
  if (setting.valuePtr == &CrossPointSettings::sleepTimeoutMinutes) return tr(STR_SAM_HELP_TIMEOUT);
  if (setting.valuePtr == &CrossPointSettings::samAutoOffIndex) return tr(STR_SAM_HELP_AUTO_OFF);
  if (setting.valuePtr == &CrossPointSettings::shortPwrBtn) return tr(STR_SAM_HELP_POWER);
  if (setting.valuePtr == &CrossPointSettings::refreshFrequency) return tr(STR_SAM_HELP_REFRESH);
  if (setting.action == SettingAction::RestoreSystemSettings) return tr(STR_SAM_HELP_RESET);
  if (setting.action == SettingAction::AppVisibility) return tr(STR_SAM_HELP_APPS);
  if (setting.action == SettingAction::SamScreenRepair) return tr(STR_SAM_HELP_SCREEN_REPAIR);
#ifdef SAMOS_PRODUCT
  if (setting.action == SettingAction::SamPowerOff) return tr(STR_SAM_POWER_OFF_HELP);
#endif
  return nullptr;
}
#endif

void SettingsActivity::selectMainTabContentEdge(const MainTabContentEdge edge) {
  if (usesAccordion()) {
    moveSelectionTo(MainTabs::contentEdgeIndex(edge, listCount()));
    return;
  }
  moveRingTo(MainTabs::contentEdgeIndex(edge, settingsCount) + (settingsCount > 0 ? 1 : 0));
}

void SettingsActivity::rebuildSettingsLists() {
  displaySettings.clear();
  readerSettings.clear();
  controlsSettings.clear();
  systemSettings.clear();
#ifdef SAMOS_LEGACY_PRODUCT
  librarySettings.clear();
  connectionSettings.clear();
#endif

  // Pick up any fonts uploaded/deleted over the web server since the last
  // reader activity ran — otherwise the font-family picker shows stale list.
  sdFontSystem.refreshIfDirty();

  std::vector<DictionaryEntry> dictionaries;
  if (!usesAccordion() || dictionariesLoaded) DictionaryRegistry::discover(dictionaries);

  for (auto& setting : getSettingsList(&sdFontSystem.registry(), &dictionaries)) {
    if (setting.category == StrId::STR_NONE_OPT || home_button::isSetting(setting.valuePtr)) continue;
    if (!usesAccordion() && (setting.valuePtr == &CrossPointSettings::inxRecentLayout ||
                             setting.valuePtr == &CrossPointSettings::inxLibraryLayout ||
                             setting.valuePtr == &CrossPointSettings::inxAppsLayout ||
                             setting.valuePtr == &CrossPointSettings::inxTabPosition)) {
      continue;
    }
    if (setting.category == StrId::STR_CAT_DISPLAY) {
      // The sunlight fading fix is a grayscale-waveform compensation that does
      // not apply on the X4 Pro / X4 Classic (plain OTP waveform, same panels).
      if (setting.valuePtr == &CrossPointSettings::fadingFix && (BoardConfig::isX4Pro() || FREEINK_DEVICE_X4CLASSIC)) {
        continue;
      }
      displaySettings.push_back(setting);
    } else if (setting.category == StrId::STR_CAT_READER) {
      // Settings merged into "Text Settings"
      // (they stay in the shared list for the web settings API)
      if (setting.inTextSettings || setting.inReadingStatsSettings) continue;
      readerSettings.push_back(setting);
    } else if (setting.category == StrId::STR_CAT_CONTROLS) {
      if (BoardConfig::hasHomeKey() && setting.valuePtr == &CrossPointSettings::longPressMenuFunction) continue;
      if (setting.valuePtr == &CrossPointSettings::pwrBtnFootnoteBack &&
          SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::FOOTNOTES) {
        continue;
      }
      controlsSettings.push_back(setting);
    } else if (setting.category == StrId::STR_CAT_SYSTEM) {
      // These stay in the shared list for persistence and the web API, but the
      // device UI owns them in the Date & Time submenu.
      if (setting.valuePtr == &CrossPointSettings::clockAutoSync ||
          setting.valuePtr == &CrossPointSettings::clockUtcOffsetQ ||
          setting.valuePtr == &CrossPointSettings::clockFormat) {
        continue;
      }
      systemSettings.push_back(setting);
    }
  }

  // Append device-only ACTION items
  if (!BoardConfig::hasTouch()) {
    controlsSettings.insert(controlsSettings.begin(),
                            SettingInfo::Action(StrId::STR_REMAP_FRONT_BUTTONS, SettingAction::RemapFrontButtons));
  }
#if FREEINK_CAP_BLE_HID_HOST
  controlsSettings.push_back(SettingInfo::Action(StrId::STR_BLUETOOTH, SettingAction::Bluetooth));
#endif
  systemSettings.push_back(SettingInfo::Action(StrId::STR_APP_VISIBILITY, SettingAction::AppVisibility));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_DATE_AND_TIME, SettingAction::ClockSettings));
#ifdef SAMOS_PRODUCT
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SAM_ALARM, SettingAction::SamAlarm));
#endif
  if (BoardConfig::hasHomeKey()) {
    controlsSettings.insert(controlsSettings.begin(),
                            SettingInfo::Action(StrId::STR_HOME_BUTTON, SettingAction::HomeButton));
  }
  systemSettings.push_back(SettingInfo::Action(StrId::STR_WIFI_NETWORKS, SettingAction::Network));
#ifndef SAMOS_PRODUCT
  systemSettings.push_back(SettingInfo::Action(StrId::STR_KOREADER_SYNC, SettingAction::KOReaderSync));
#else
  // SamOS progress sync is WebDAV (the KOReader row above stays hidden).
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SAM_WEBDAV_SYNC, SettingAction::SamWebDavSync));
#endif
  systemSettings.push_back(SettingInfo::Action(StrId::STR_OPDS_SERVERS, SettingAction::OPDSBrowser));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_CLEAR_READING_CACHE, SettingAction::ClearCache));
  systemSettings.push_back(
      SettingInfo::Action(StrId::STR_RESTORE_SYSTEM_SETTINGS, SettingAction::RestoreSystemSettings));
#if FREEINK_DEVICE_MURPHY_M4 && !defined(SIMULATOR)
  systemSettings.push_back(
      SettingInfo::DynamicEnum(
          StrId::STR_M4_HARDWARE_BATCH, {StrId::STR_M4_BATCH_1, StrId::STR_M4_BATCH_2},
          [] { return gpio.murphyM4Batch() == freeink::MurphyM4Batch::First ? 0 : 1; },
          [this](const uint8_t value) {
            const auto batch = value == 0 ? freeink::MurphyM4Batch::First : freeink::MurphyM4Batch::Second;
            if (gpio.saveMurphyM4Batch(batch)) {
              silentRestart();
              return;
            }
            optionPopup.show(StrId::STR_FAILED_LOWER, OK_OPTION, static_cast<int>(std::size(OK_OPTION)), 0, [](int) {});
            requestUpdate();
          })
          .withManagedEnumPicker());
#endif
  // The product uses only its owned, accepted stable channel. Other targets
  // retain the upstream proxy and release-channel UI.
#ifdef SAMOS_PRODUCT
  // Single-slot layout: no OTA or SD firmware update; whole-image flashing only.
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SAM_SCREEN_REPAIR, SettingAction::SamScreenRepair));
#elif defined(SAMOS_LEGACY_PRODUCT)
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SAMOS_FIRMWARE_UPDATE, SettingAction::CheckForUpdates));
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SAM_SCREEN_REPAIR, SettingAction::SamScreenRepair));
#else
  systemSettings.push_back(SettingInfo::Action(StrId::STR_CHECK_UPDATES, SettingAction::CheckForUpdates));
#endif
#ifndef SAMOS_PRODUCT
  systemSettings.push_back(SettingInfo::Action(StrId::STR_SD_FIRMWARE_UPDATE, SettingAction::SdFirmwareUpdate));
#endif
  systemSettings.push_back(SettingInfo::Action(StrId::STR_PLUGINS, SettingAction::Plugins));
#ifndef SAMOS_PRODUCT
  // SamOS fixes the keyboard to the default layout (Zhuyin + QWERTY); there
  // is no layout picker. See keyboard_layouts::enabled().
  systemSettings.push_back(SettingInfo::Action(StrId::STR_KEYBOARD_LAYOUTS, SettingAction::KeyboardLayouts));
#endif
  if (usesAccordion()) {
    systemSettings.push_back(SettingInfo::Action(StrId::STR_LANGUAGE, SettingAction::Language));
    systemSettings.push_back(SettingInfo::Action(StrId::STR_ABOUT, SettingAction::About));
  } else {
    systemSettings.push_back(SettingInfo::Action(StrId::STR_ABOUT, SettingAction::About));
    systemSettings.push_back(SettingInfo::Action(StrId::STR_LANGUAGE, SettingAction::Language));
  }
  readerSettings.insert(readerSettings.begin(),
                        SettingInfo::Action(StrId::STR_TEXT_SETTINGS, SettingAction::TextSettings));
  readerSettings.insert(readerSettings.begin() + 1,
                        SettingInfo::Action(StrId::STR_MANAGE_FONTS, SettingAction::DownloadFonts));
  readerSettings.insert(readerSettings.begin() + 2,
                        SettingInfo::Action(StrId::STR_MANAGE_DICTIONARIES, SettingAction::ManageDictionaries));
#ifdef SAMOS_PRODUCT
  // Reader 3x3 touch zones sit in the Reader category with the other
  // reading-surface settings.
  readerSettings.push_back(SettingInfo::Action(StrId::STR_SAM_TOUCH_ZONES, SettingAction::SamTouchZones));
#endif
  readerSettings.push_back(SettingInfo::Action(StrId::STR_CUSTOMISE_STATUS_BAR, SettingAction::CustomiseStatusBar));
  readerSettings.push_back(SettingInfo::Action(StrId::STR_READING_STATS, SettingAction::ReadingStatsSettings));

#ifdef SAMOS_LEGACY_PRODUCT
  reorganizeSamSettings();
  currentSettings = &settingsForCategory(selectedCategoryIndex);
#else
  // Update currentSettings pointer and count for the active category
  switch (selectedCategoryIndex) {
    case 0:
      currentSettings = &displaySettings;
      break;
    case 1:
      currentSettings = &readerSettings;
      break;
    case 2:
      currentSettings = &controlsSettings;
      break;
    case 3:
      currentSettings = &systemSettings;
      break;
  }
#endif
  settingsCount = static_cast<int>(currentSettings->size());
  rebuildRowItems();
}

void SettingsActivity::onEnter() {
  RenderLock lock(*this);
  UiTabListActivity::onEnter();

  // Reset selection to first category (ring position 0, the tab bar, comes
  // from the base's per-tab nav reset)
  selectedCategoryIndex = 0;
  expandedCategories = 0;
#ifdef SAMOS_LEGACY_PRODUCT
  nav.reset();
  samScrollY_ = 0;
  samScrollMax_ = 0;
  samLastSelected_ = -1;
  app.on(
      ACTION_TAB_USER + 20,
      [](const fui::ActionEvent&, void* user) {
        auto& self = *static_cast<SettingsActivity*>(user);
        self.app.clearTapFlash();
        self.startActivityForResultWith<SamProfileActivity>([](const ActivityResult&) {});
      },
      this);
#endif
#ifdef SAMOS_LEGACY_PRODUCT
  // The single page shows the 閱讀 section immediately, so the dictionary
  // selection row must be discovered up front (it used to load lazily when
  // the Reader category was opened).
  dictionariesLoaded = true;
#else
  dictionariesLoaded = !usesAccordion();
#endif
  preserveQuickResumeTimeoutOn =
      SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT;
  quickResumeTimeoutAutoEnabled = false;
  syncQuickResumeTimeoutForSleepScreen(/*sleepScreenChanged=*/true, /*quickResumeTimeoutChanged=*/false);

  rebuildSettingsLists();
}

void SettingsActivity::selectCategory(const int categoryIndex) {
  selectedCategoryIndex = categoryIndex;
#ifdef SAMOS_LEGACY_PRODUCT
  currentSettings = &settingsForCategory(selectedCategoryIndex);
#else
  switch (selectedCategoryIndex) {
    case 0:
      currentSettings = &displaySettings;
      break;
    case 1:
      currentSettings = &readerSettings;
      break;
    case 2:
      currentSettings = &controlsSettings;
      break;
    case 3:
      currentSettings = &systemSettings;
      break;
  }
#endif
  settingsCount = static_cast<int>(currentSettings->size());
  activeNav().top = 0;  // category switches start the list at the top (no per-tab memory here)
  rebuildRowItems();
}

// Rebuilds rowValues_/rowItems_ (label + actionValue) for *currentSettings.
// Structural — call only when the active category or a category's setting
// list changes, never from buildScreen(), which only refreshes rowValues_
// content and rowItems_[].value pointers in place.
void SettingsActivity::rebuildRowItems() {
#ifdef SAMOS_LEGACY_PRODUCT
  // The scrolling page draws rows itself (drawSamSettings) and only needs
  // per-row value strings, refreshed for the visible rows each build.
  rowValues_.assign(static_cast<size_t>(listCount()), std::string());
  rowItems_.clear();
  return;
#endif
  if (usesAccordion()) {
    rebuildAccordionRows();
    return;
  }
  const auto& settings = *currentSettings;
  rowValues_.assign(settings.size(), std::string());
  rowItems_.clear();
  rowItems_.reserve(settings.size());
  for (size_t i = 0; i < settings.size(); i++) {
    fui::ListItem item;
    item.label = I18N.get(settings[i].nameId);
    item.actionValue = static_cast<int16_t>(i);
    rowItems_.push_back(item);
  }
}

int SettingsActivity::listCount() const {
#ifdef SAMOS_LEGACY_PRODUCT
  return samFlatCount();
#else
  return usesAccordion() ? InxAccordionGeometry::visibleCount(accordionSettingCounts(), expandedCategories)
                         : settingsCount;
#endif
}

freeink::ui::ListNav& SettingsActivity::activeNav() {
#ifdef SAMOS_LEGACY_PRODUCT
  return nav;
#else
  return usesAccordion() ? nav : UiTabListActivity::activeNav();
#endif
}

#ifdef SAMOS_LEGACY_PRODUCT
int SettingsActivity::samFlatCount() const {
  int count = 0;
  for (int category = 0; category < categoryCount; ++category) {
    count += static_cast<int>(settingsForCategory(category).size());
  }
  return count;
}

bool SettingsActivity::samLocateFlat(const int flat, int& category, int& index) const {
  int rest = flat;
  for (int cat = 0; cat < categoryCount; ++cat) {
    const int size = static_cast<int>(settingsForCategory(cat).size());
    if (rest >= 0 && rest < size) {
      category = cat;
      index = rest;
      return true;
    }
    rest -= size;
  }
  return false;
}

int SettingsActivity::samFlatIndex(const int category, const int index) const {
  int flat = index;
  for (int cat = 0; cat < category && cat < categoryCount; ++cat) {
    flat += static_cast<int>(settingsForCategory(cat).size());
  }
  return flat;
}
#endif

void SettingsActivity::rebuildAccordionRows() {
  const auto counts = accordionSettingCounts();
  const int count = InxAccordionGeometry::visibleCount(counts, expandedCategories);
  rowLabels_.resize(static_cast<size_t>(count));
  rowValues_.resize(static_cast<size_t>(count));
  rowItems_.clear();
  rowItems_.reserve(static_cast<size_t>(count));
  for (int index = 0; index < count; ++index) {
    const auto row = InxAccordionGeometry::rowAt(counts, expandedCategories, index);
    const bool category = row.isCategory();
    rowLabels_[index] = category ? I18N.get(categoryNames[row.category])
                                 : std::string("  ") + I18N.get(settingsForCategory(row.category)[row.setting].nameId);
    fui::ListItem item;
    item.label = rowLabels_[index].c_str();
#ifdef SAMOS_LEGACY_PRODUCT
    item.subtitle = category ? I18N.get(categoryDescriptions[row.category])
                             : samSettingDescription(settingsForCategory(row.category)[row.setting]);
#endif
    item.actionValue = static_cast<int16_t>(index);
    if (category) item.state = fui::StateEmphasized;
    rowItems_.push_back(item);
  }
}

void SettingsActivity::onTabAction(const int index) {
  if (optionPopup.isActive()) return;
  selectCategory(index);
  activeNav().selected = 0;  // tab taps land with the tab bar focused
  // The switched-to tab repaints as the selected pill; a flash overlay on top
  // of it just repaints the pill in the focused style.
  app.clearTapFlash();
}

void SettingsActivity::activateIndex(const int index) {
  if (optionPopup.isActive()) return;
#ifdef SAMOS_LEGACY_PRODUCT
  int category = 0;
  int settingIndex = 0;
  if (!samLocateFlat(index, category, settingIndex)) return;
  app.clearTapFlash();
  nav.selected = index;
  selectedCategoryIndex = category;
  currentSettings = &settingsForCategory(category);
  settingsCount = static_cast<int>(currentSettings->size());
  // Existing action/value bindings read a one-based per-category ring.
  tabNavs[selectedCategoryIndex].selected = settingIndex + 1;
  toggleCurrentSetting();
  requestUpdate();
  return;
#endif
  if (usesAccordion()) {
    const auto row = InxAccordionGeometry::rowAt(accordionSettingCounts(), expandedCategories, index);
    if (row.isCategory())
      toggleAccordionCategory(row.category);
    else
      toggleAccordionSetting(row.category, row.setting);
    app.clearTapFlash();
    return;
  }
  (void)index;  // toggleCurrentSetting reads the ring position
  // Most rows repaint a different surface (popup, sub-activity, new value);
  // a lingering tap flash would gray an unrelated element.
  app.clearTapFlash();
  toggleCurrentSetting();
  // Tap-first: a tapped row is not a cursor position. Leaving it focused
  // (inverted) after the tap meant the row stayed black once its sub-screen or
  // popup closed, and Back then had to clear that focus before a second Back
  // left Settings. Hand the focus back to the tab band; the viewport stays put.
  if (mappedInput.hasTouch()) {
    activeNav().selected = 0;
  }
}

void SettingsActivity::onRowAction(const fui::ActionEvent& event) {
#ifdef SAMOS_LEGACY_PRODUCT
  UiListActivity::onRowAction(event);
  return;
#endif
  if (!usesAccordion()) {
    UiTabListActivity::onRowAction(event);
    return;
  }
  nav.selected = event.value;
  activateIndex(event.value);
}

void SettingsActivity::onExit() {
  Activity::onExit();

  UITheme::getInstance().reload();  // Re-apply theme in case it was changed
}

void SettingsActivity::applyUiSettingChange(uint8_t CrossPointSettings::* valuePtr) {
#ifdef SAMOS_PRODUCT
  // System UI font family/size take effect immediately: rebind the UI
  // font ids, then rebuild so row metrics re-derive from the new face.
  if (valuePtr == &CrossPointSettings::samUiFontSize || valuePtr == &CrossPointSettings::samUiFontFamily) {
    sam::applyUiFont(renderer);
    rebuildSettingsLists();
    resetUi();
    requestUpdate();
    return;
  }
#endif
  // Theme changes take effect immediately, on this screen — reload the theme
  // and re-derive the app's tokens so the very next repaint is in the new look.
  if (valuePtr != &CrossPointSettings::uiTheme) {
    return;
  }
  RenderLock lock(*this);
  UITheme::getInstance().reload();
  expandedCategories = 0;
  nav.reset();
  rebuildSettingsLists();
  // Re-derive the shared tokens for the new look; the gate stays closed until
  // the repaint that rebuilds the interaction table in the new layout.
  resetUi();
}

bool SettingsActivity::handleCustomInput() {
  if (optionPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return true;
#ifdef SAMOS_LEGACY_PRODUCT
  // Vertical swipes page the section list under the fixed profile card.
  // Consumed here (before touch routing) so a swipe can never also land as
  // a row tap; the selection stays where it was, like the old list pages.
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
    const int page = std::max(120, samViewportH_ - 64);
    const int next = std::clamp(samScrollY_ + (swipe == MappedInputManager::SwipeDir::Up ? page : -page), 0,
                                std::max(0, samScrollMax_));
    if (next != samScrollY_) {
      samScrollY_ = next;
      requestUpdate();
    }
    return true;
  }
#endif
  return false;
}

void SettingsActivity::navigateButtons() {
  if (usesAccordion()) {
    UiListActivity::navigateButtons();
    return;
  }
  UiTabListActivity::navigateButtons();
}

void SettingsActivity::stepTab(const int direction) {
  // Ring position 0 stays on the tab bar; a row selection collapses to the
  // new category's first row (per-tab memory is deliberately not kept here).
  const bool onTabBar = ringPos() == 0;
  selectedCategoryIndex = direction > 0 ? ButtonNavigator::nextIndex(selectedCategoryIndex, categoryCount)
                                        : ButtonNavigator::previousIndex(selectedCategoryIndex, categoryCount);
  selectCategory(selectedCategoryIndex);
  activeNav().selected = onTabBar ? 0 : 1;
  requestUpdate();
}

bool SettingsActivity::handleButtons() {
#ifdef SAMOS_LEGACY_PRODUCT
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (!usesMainTabBar()) {
      SETTINGS.saveToFile();
      onGoHome();
    }
    return true;
  }
  return false;
#else
  if (usesAccordion()) {
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      activateIndex(nav.selected);
      return true;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
      if (expandedCategories != 0) {
        const auto row = InxAccordionGeometry::rowAt(accordionSettingCounts(), expandedCategories, nav.selected);
        const uint8_t mask = row.category >= 0 ? static_cast<uint8_t>(uint8_t{1} << row.category) : 0;
        expandedCategories =
            (mask != 0 && (expandedCategories & mask) != 0) ? static_cast<uint8_t>(expandedCategories & ~mask) : 0;
        rebuildAccordionRows();
        nav.selected = std::min<int>(nav.selected, listCount() - 1);
        nav.follow(listCount());
        requestUpdate();
      }
#ifdef SAMOS_LEGACY_PRODUCT
      else if (!UITheme::getInstance().hasMainTabs()) {
        // SamOS keeps the same grouped settings in legacy themes too.
        SETTINGS.saveToFile();
        onGoHome();
      }
#endif
      return true;
    }
    return false;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (ringPos() == 0) {
      stepTab(1);
    } else {
      toggleCurrentSetting();
      requestUpdate();
    }
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (ringPos() > 0) {
      activeNav().selected = 0;
      requestUpdate();
    } else {
      SETTINGS.saveToFile();
      onGoHome();
    }
    return true;
  }

  return false;
#endif
}

bool SettingsActivity::usesAccordion() const {
#ifdef SAMOS_LEGACY_PRODUCT
  return true;
#else
  return UITheme::getInstance().hasMainTabs();
#endif
}

const std::vector<SettingInfo>& SettingsActivity::settingsForCategory(const int categoryIndex) const {
  switch (categoryIndex) {
    case 0:
      return displaySettings;
    case 1:
      return readerSettings;
    case 2:
#ifdef SAMOS_LEGACY_PRODUCT
      return connectionSettings;
    case 3:
      return librarySettings;
    case 4:
#else
      return controlsSettings;
    case 3:
#endif
      return systemSettings;
  }
  return displaySettings;
}

std::array<int, SettingsActivity::categoryCount> SettingsActivity::accordionSettingCounts() const {
  return {static_cast<int>(displaySettings.size()),    static_cast<int>(readerSettings.size()),
#ifdef SAMOS_LEGACY_PRODUCT
          static_cast<int>(connectionSettings.size()), static_cast<int>(librarySettings.size()),
#else
          static_cast<int>(controlsSettings.size()),
#endif
          static_cast<int>(systemSettings.size())};
}

void SettingsActivity::toggleAccordionCategory(const int categoryIndex) {
  if (categoryIndex < 0 || categoryIndex >= categoryCount) return;
  const uint8_t mask = static_cast<uint8_t>(uint8_t{1} << categoryIndex);
  if (categoryIndex == 1 && !dictionariesLoaded && (expandedCategories & mask) == 0) {
    dictionariesLoaded = true;
    rebuildSettingsLists();
  }
#ifdef SAMOS_LEGACY_PRODUCT
  // One open group at a time keeps the small-screen list understandable.
  expandedCategories = (expandedCategories & mask) ? 0 : mask;
#else
  expandedCategories ^= mask;
#endif
  rebuildAccordionRows();
  nav.selected = InxAccordionGeometry::categoryRow(accordionSettingCounts(), expandedCategories, categoryIndex);
  nav.follow(listCount());
  requestUpdate();
}

void SettingsActivity::toggleAccordionSetting(const int categoryIndex, const int settingIndex) {
  if (categoryIndex < 0 || categoryIndex >= categoryCount) return;
  const auto& settings = settingsForCategory(categoryIndex);
  if (settingIndex < 0 || settingIndex >= static_cast<int>(settings.size())) return;
  selectedCategoryIndex = categoryIndex;
  currentSettings = &settings;
  settingsCount = static_cast<int>(settings.size());
  tabNavs[static_cast<size_t>(categoryIndex)].selected = settingIndex + 1;
  toggleCurrentSetting();
  if (!usesAccordion()) return;
  rebuildAccordionRows();
  nav.selected =
      InxAccordionGeometry::categoryRow(accordionSettingCounts(), expandedCategories, categoryIndex) + 1 + settingIndex;
  nav.follow(listCount());
  requestUpdate();
}

void SettingsActivity::toggleCurrentSetting() {
  mappedInput.resetHomeButtonInput();
  int selectedSetting = ringPos() - 1;
  if (selectedSetting < 0 || selectedSetting >= settingsCount) {
    return;
  }

  const auto& setting = (*currentSettings)[selectedSetting];
  const auto changedValuePtr = setting.valuePtr;
  const bool sleepScreenChanged = setting.valuePtr == &CrossPointSettings::sleepScreen;
  const bool quickResumeTimeoutChanged = setting.valuePtr == &CrossPointSettings::quickResumeSleepScreen;

  if (setting.nameId == StrId::STR_TIME_TO_SLEEP) {
    openSleepTimeoutPicker();
    return;
  }

  if (setting.valuePtr == &CrossPointSettings::readingBackgroundEnabled) {
    openReadingBackgroundMenu();
    return;
  }

  if (setting.type == SettingType::TOGGLE && setting.valuePtr != nullptr) {
    // Toggle the boolean value using the member pointer
    const bool currentValue = SETTINGS.*(setting.valuePtr);
    SETTINGS.*(setting.valuePtr) = !currentValue;
  } else if (setting.type == SettingType::ENUM && setting.valuePtr != nullptr) {
    const uint8_t currentValue = SETTINGS.*(setting.valuePtr);
    const auto enumLabels = setting.enumLabels();
    bool showPicker = enumLabels.size() > 2;
#ifdef SAMOS_LEGACY_PRODUCT
    const bool switchLabels =
        enumLabels.size() == 2 && enumLabels[0] == StrId::STR_STATE_OFF && enumLabels[1] == StrId::STR_STATE_ON;
    showPicker = enumLabels.size() > 1 && !switchLabels;
#endif
    if (showPicker) {
      const auto valuePtr = setting.valuePtr;
      optionPopup.show(
          setting.nameId, enumLabels.data(), static_cast<int>(enumLabels.size()), currentValue,
          [this, valuePtr, sleepScreenChanged, quickResumeTimeoutChanged](int idx) {
            if (SETTINGS.*valuePtr == idx) return;
            SETTINGS.*valuePtr = idx;
#if FREEINK_CAP_HAPTIC && !defined(SIMULATOR)
            if (valuePtr == &CrossPointSettings::hapticFeedbackLevel && idx == CrossPointSettings::HAPTIC_FEEDBACK_OFF)
              gpio.stopHapticFeedback();
#endif
            syncQuickResumeTimeoutForSleepScreen(sleepScreenChanged, quickResumeTimeoutChanged);
            SETTINGS.saveToFile();
#ifdef SAMOS_PRODUCT
            if (valuePtr == &CrossPointSettings::uiTheme || valuePtr == &CrossPointSettings::samUiFontSize ||
                valuePtr == &CrossPointSettings::samUiFontFamily)
#else
            if (valuePtr == &CrossPointSettings::uiTheme)
#endif
              applyUiSettingChange(valuePtr);
            else
              rebuildSettingsLists();
          });
      requestUpdate();
      return;
    }
    SETTINGS.*(setting.valuePtr) = (currentValue + 1) % static_cast<uint8_t>(enumLabels.size());
  } else if (setting.type == SettingType::ENUM && setting.valueGetter && setting.valueSetter) {
    const uint8_t totalValues = setting.enumStringValues.empty()
                                    ? static_cast<uint8_t>(setting.enumLabels().size())
                                    : static_cast<uint8_t>(setting.enumStringValues.size());
    const uint8_t cur = setting.valueGetter();
    bool showPicker = totalValues > 2 || setting.managedEnumPicker;
#ifdef SAMOS_LEGACY_PRODUCT
    const auto enumLabels = setting.enumLabels();
    const bool switchLabels =
        enumLabels.size() == 2 && enumLabels[0] == StrId::STR_STATE_OFF && enumLabels[1] == StrId::STR_STATE_ON;
    showPicker = showPicker || (totalValues > 1 && !switchLabels);
#endif
    if (showPicker) {
      const auto valueSetter = setting.valueSetter;
      const bool managedPicker = setting.managedEnumPicker;
      auto onSelect = [this, valueSetter, sleepScreenChanged, quickResumeTimeoutChanged, managedPicker,
                       cur](const int idx) {
        if (idx == cur) return;
        valueSetter(static_cast<uint8_t>(idx));
        if (managedPicker) return;
        syncQuickResumeTimeoutForSleepScreen(sleepScreenChanged, quickResumeTimeoutChanged);
        SETTINGS.saveToFile();
        rebuildSettingsLists();
      };
      if (!setting.enumStringValues.empty()) {
        optionPopup.show(setting.nameId, setting.enumStringValues, cur, std::move(onSelect));
      } else {
        const auto enumLabels = setting.enumLabels();
        optionPopup.show(setting.nameId, enumLabels.data(), static_cast<int>(enumLabels.size()), cur,
                         std::move(onSelect));
      }
      requestUpdate();
      return;
    }
    setting.valueSetter((cur + 1) % totalValues);
  } else if (setting.type == SettingType::VALUE && setting.valuePtr != nullptr) {
    const int8_t currentValue = SETTINGS.*(setting.valuePtr);
    if (currentValue + setting.valueRange.step > setting.valueRange.max) {
      SETTINGS.*(setting.valuePtr) = setting.valueRange.min;
    } else {
      SETTINGS.*(setting.valuePtr) = currentValue + setting.valueRange.step;
    }
  } else if (setting.type == SettingType::ACTION) {
    // Every child page returns here through ActivityManager's Pop; make sure the
    // settings list is both rebuilt (values may have changed) and repainted.
    auto resultHandler = [this](const ActivityResult&) {
      SETTINGS.saveToFile();
      rebuildSettingsLists();
      requestUpdate();
    };

    switch (setting.action) {
      case SettingAction::HomeButton: {
        // Activities must outlive this call and are owned by the activity stack.
        auto activity = makeUniqueNoThrow<HomeButtonSettingsActivity>(renderer, mappedInput);
        if (!activity) {
          LOG_ERR("SET", "OOM: Home button settings");
          return;
        }
        startActivityForResult(std::move(activity), [this](const ActivityResult&) { requestUpdate(); });
        return;
      }
      case SettingAction::RemapFrontButtons:
        startActivityForResultWith<ButtonRemapActivity>(resultHandler);
        break;
      case SettingAction::Bluetooth:
#if FREEINK_CAP_BLE_HID_HOST
        releaseListsForMemoryHungryChild();
        if (!startActivityForResultWith<BluetoothSettingsActivity>(resultHandler)) {
          rebuildSettingsLists();
          requestUpdate();
        }
#endif
        break;
      case SettingAction::CustomiseStatusBar:
        startActivityForResultWith<StatusBarSettingsActivity>(resultHandler);
        break;
      case SettingAction::ReadingStatsSettings:
        startActivityForResultWith<ReadingStatsSettingsActivity>(resultHandler);
        break;
      case SettingAction::AppVisibility:
        startActivityForResultWith<AppVisibilitySettingsActivity>(resultHandler);
        break;
      case SettingAction::ClockSettings:
        if (auto activity = makeUniqueNoThrow<ClockSettingsActivity>(renderer, mappedInput)) {
          startActivityForResult(std::move(activity), resultHandler);
        } else {
          LOG_ERR("SETTINGS", "OOM: ClockSettingsActivity");
        }
        break;
#ifdef SAMOS_PRODUCT
      case SettingAction::SamAlarm:
        startActivityForResultWith<SamAlarmActivity>(resultHandler);
        break;
      case SettingAction::SamTouchZones:
        startActivityForResultWith<SamTouchZoneActivity>(resultHandler);
        break;
      case SettingAction::SamPowerOff:
        confirmPowerOff();
        break;
      case SettingAction::SamWebDavSync:
        startActivityForResultWith<SamWebDavSettingsActivity>(resultHandler);
        break;
#endif
#ifndef SAMOS_PRODUCT
      case SettingAction::KOReaderSync:
        startActivityForResultWith<KOReaderSettingsActivity>(resultHandler);
        break;
#endif
      case SettingAction::OPDSBrowser:
        startActivityForResultWith<OpdsServerListActivity>(resultHandler);
        break;
      case SettingAction::Network: {
        // SamOS keeps the join up after Settings (see the result handler),
        // so a saved network found by the scan connects automatically
        // instead of waiting for a tap (v1.4 report). Other products use
        // this row only to save credentials and stay manual.
#ifdef SAMOS_PRODUCT
        auto activity = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput, true);
#else
        auto activity = makeUniqueNoThrow<WifiSelectionActivity>(renderer, mappedInput, false);
#endif
        if (!activity) {
          LOG_ERR("SETTINGS", "OOM: WifiSelectionActivity");
          return;
        }
        startActivityForResult(std::move(activity), [this](const ActivityResult&) {
          SETTINGS.saveToFile();
#ifdef SAMOS_PRODUCT
          // SamOS: joining a network from Settings keeps the connection up
          // (home Wi-Fi tile, clock sync and OPDS all expect it to stay).
          // The WiFi driver heap stays allocated while connected; that is
          // the same state the home tile's Wi-Fi toggle produces, and the
          // user can turn Wi-Fi off there. No disconnect, no silent restart.
          rebuildSettingsLists();
          requestUpdate();
#else
          // Every other WiFi consumer hands the radio to a session it owns;
          // these rows only save credentials, so nothing here would ever
          // release the driver's heap. The scan alone brings it up, so tear
          // down whether or not the user joined a network.
          if (WiFi.getMode() == WIFI_MODE_NULL) return;
          WiFi.disconnect(false);
          delay(30);
          // Unlike the onExit() teardowns, this runs from the loop task with
          // no lock held; the restart popup paints straight to the panel.
          RenderLock lock;
          silentRestartToSettings();
#endif
        });

        break;
      }
      case SettingAction::ClearCache:
        startActivityForResultWith<ClearCacheActivity>(resultHandler);
        break;
#ifdef SAMOS_LEGACY_PRODUCT
      case SettingAction::SamGestures:
        startActivityForResultWith<SamOptionListActivity>(resultHandler, SamOptionLists::gestures());
        break;
      case SettingAction::SamKeys:
        startActivityForResultWith<SamOptionListActivity>(resultHandler, SamOptionLists::keys());
        break;
      case SettingAction::SamScreenRepair: {
        // Residual charge in the film shows old screens through new ones. Full GC16
        // black/white pairs are DC-balanced and drive every pixel through both
        // extremes, which is the usual way to bring a stressed panel back.
        constexpr int kCycles = 5;
        RenderLock lock;
#if !defined(SIMULATOR)
        // A scan path that drifted out of step draws every frame with a shifted copy and
        // survives full refreshes; rebuilding it first is what a reboot used to fix.
        display.restartPanel();
#endif
        GUI.drawPopup(renderer, tr(STR_SAM_SCREEN_REPAIRING));
        for (int i = 0; i < kCycles; ++i) {
          renderer.clearScreen(0x00);
          renderer.displayBuffer(HalDisplay::FULL_REFRESH);
          renderer.clearScreen(0xFF);
          renderer.displayBuffer(HalDisplay::FULL_REFRESH);
        }
        renderer.requestNextFullRefresh();
        requestUpdate();
        break;
      }
      case SettingAction::SamProfile:
        startActivityForResultWith<SamProfileActivity>(resultHandler);
        break;
#endif
      case SettingAction::RestoreSystemSettings:
        confirmRestoreSystemSettings();
        break;
#ifndef SAMOS_PRODUCT
      case SettingAction::CheckForUpdates:
        openOtaUpdate();
        break;
      case SettingAction::SdFirmwareUpdate:
        startActivityForResultWith<SdFirmwareUpdateActivity>(resultHandler);
        break;
#endif
      case SettingAction::DownloadFonts:
        releaseListsForMemoryHungryChild();
#ifdef SAMOS_LEGACY_PRODUCT
        if (!startActivityForResultWith<FontLibraryActivity>(resultHandler)) {
#else
        if (!startActivityForResultWith<FontDownloadActivity>(resultHandler)) {
#endif
          rebuildSettingsLists();
          requestUpdate();
        }
        break;
      case SettingAction::ManageDictionaries:
        startActivityForResultWith<DictionaryDownloadActivity>([this](const ActivityResult&) {
          SETTINGS.saveToFile();
          rebuildSettingsLists();
          requestUpdate();
        });
        break;
      case SettingAction::TextSettings:
        startActivityForResultWith<TextSettingsActivity>(
            [this](const ActivityResult&) {
              // TextSettingsActivity saves on each change; no save needed here.
              {
                RenderLock lock(*this);
                sdFontSystem.ensureLoaded(renderer);
              }
              rebuildSettingsLists();
              requestUpdate();
            },
            &sdFontSystem.registry(), TextSettingsActivity::Tab::Family);
        break;
      case SettingAction::Language:
        // Row labels are translated once in rebuildRowItems() and don't
        // re-run on Pop (see ActivityManager::loop()), so a language switch
        // needs an explicit rebuild here rather than the generic resultHandler.
        startActivityForResultWith<LanguageSelectActivity>([this](const ActivityResult&) {
          SETTINGS.saveToFile();
          rebuildSettingsLists();
        });
        break;
      case SettingAction::About:
        if (usesAccordion())
          startActivityForResultWith<InxAboutActivity>(resultHandler);
        else
          startActivityForResultWith<AboutActivity>(resultHandler);
        break;
      case SettingAction::Plugins:
        startActivityForResultWith<PluginCatalogActivity>(resultHandler);
        break;
      case SettingAction::KeyboardLayouts:
        if (auto activity = makeUniqueNoThrow<KeyboardLayoutsActivity>(renderer, mappedInput)) {
          startActivityForResult(std::move(activity), nullptr);
        } else {
          LOG_ERR("SETTINGS", "OOM: KeyboardLayoutsActivity");
        }
        break;
      case SettingAction::None:
        // Do nothing
        break;
    }
    return;  // Results will be handled in the result handler, so we can return early here
  } else {
    return;
  }

  syncQuickResumeTimeoutForSleepScreen(sleepScreenChanged, quickResumeTimeoutChanged);
  SETTINGS.saveToFile();
#ifdef SAMOS_PRODUCT
  if (changedValuePtr == &CrossPointSettings::uiTheme || changedValuePtr == &CrossPointSettings::samUiFontSize ||
                changedValuePtr == &CrossPointSettings::samUiFontFamily) {
#else
  if (changedValuePtr == &CrossPointSettings::uiTheme) {
#endif
    applyUiSettingChange(changedValuePtr);
  } else {
    rebuildSettingsLists();
#ifdef SAMOS_LEGACY_PRODUCT
    activeNav().selected =
        samFlatIndex(selectedCategoryIndex, std::clamp(selectedSetting, 0, std::max(0, settingsCount - 1)));
#else
    activeNav().selected = std::min(ringPos(), settingsCount);
#endif
  }
}

void SettingsActivity::confirmRestoreSystemSettings() {
  const bool started = startActivityForResultWith<ConfirmationActivity>(
      [this](const ActivityResult& firstResult) {
        if (firstResult.isCancelled) return;

        const bool finalStarted = startActivityForResultWith<ConfirmationActivity>(
            [this](const ActivityResult& finalResult) {
              if (finalResult.isCancelled) return;
              if (systemSettingsReset::clearPersistedSettings()) {
                silentRestart();
                return;
              }
              optionPopup.show(StrId::STR_RESTORE_SYSTEM_SETTINGS_FAILED, OK_OPTION,
                               static_cast<int>(std::size(OK_OPTION)), 0, [](int) {});
              requestUpdate();
            },
            tr(STR_RESTORE_SYSTEM_SETTINGS), tr(STR_RESTORE_SYSTEM_SETTINGS_FINAL_WARNING));
        if (finalStarted) return;
        optionPopup.show(StrId::STR_MEMORY_ERROR, OK_OPTION, static_cast<int>(std::size(OK_OPTION)), 0, [](int) {});
        requestUpdate();
      },
      tr(STR_RESTORE_SYSTEM_SETTINGS), tr(STR_RESTORE_SYSTEM_SETTINGS_WARNING));
  if (started) return;
  optionPopup.show(StrId::STR_MEMORY_ERROR, OK_OPTION, static_cast<int>(std::size(OK_OPTION)), 0, [](int) {});
  requestUpdate();
}

#ifdef SAMOS_PRODUCT
void SettingsActivity::confirmPowerOff() {
  // One confirmation, then the existing power-off path: requestPowerOff() is
  // what Standby's auto power-off uses; main.cpp consumes it and runs the
  // same enterDeepSleep() (shutdown picture included) as a power-key hold.
  const bool started = startActivityForResultWith<ConfirmationActivity>(
      [this](const ActivityResult& result) {
        if (result.isCancelled) return;
        activityManager.requestPowerOff();
      },
      tr(STR_SAM_POWER_OFF_NOW), tr(STR_SAM_POWER_OFF_CONFIRM));
  if (started) return;
  optionPopup.show(StrId::STR_MEMORY_ERROR, OK_OPTION, static_cast<int>(std::size(OK_OPTION)), 0, [](int) {});
  requestUpdate();
}
#endif

void SettingsActivity::syncQuickResumeTimeoutForSleepScreen(bool sleepScreenChanged, bool quickResumeTimeoutChanged) {
  if (quickResumeTimeoutChanged) {
    preserveQuickResumeTimeoutOn =
        SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT;
    quickResumeTimeoutAutoEnabled = false;
  }

  if (SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME) {
    if (SETTINGS.quickResumeSleepScreen != CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT) {
      SETTINGS.quickResumeSleepScreen = CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT;
      quickResumeTimeoutAutoEnabled = !preserveQuickResumeTimeoutOn;
    } else if (sleepScreenChanged && !preserveQuickResumeTimeoutOn) {
      quickResumeTimeoutAutoEnabled = true;
    }
    return;
  }

  if (sleepScreenChanged && quickResumeTimeoutAutoEnabled && !preserveQuickResumeTimeoutOn) {
    SETTINGS.quickResumeSleepScreen = CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_NEVER;
    quickResumeTimeoutAutoEnabled = false;
  }
}

void SettingsActivity::releaseListsForMemoryHungryChild() {
  RenderLock lock(*this);
  closeRouting();
  // clear() keeps vector capacity; swap it out so a stacked Settings activity
  // leaves that heap to the child.
  std::vector<freeink::ui::ListItem>().swap(rowItems_);
  std::vector<std::string>().swap(rowValues_);
  std::vector<std::string>().swap(rowLabels_);
  std::vector<SettingInfo>().swap(displaySettings);
  std::vector<SettingInfo>().swap(readerSettings);
  std::vector<SettingInfo>().swap(controlsSettings);
  std::vector<SettingInfo>().swap(systemSettings);
#ifdef SAMOS_LEGACY_PRODUCT
  std::vector<SettingInfo>().swap(librarySettings);
  std::vector<SettingInfo>().swap(connectionSettings);
#endif
  settingsCount = 0;
}

#ifndef SAMOS_PRODUCT
void SettingsActivity::openOtaUpdate() {
  releaseListsForMemoryHungryChild();

  if (startActivityForResultWith<OtaUpdateActivity>([this](const ActivityResult&) {
        SETTINGS.saveToFile();
        rebuildSettingsLists();
      })) {
    return;
  }

  rebuildSettingsLists();
  requestUpdate();
}
#endif

void SettingsActivity::openSleepTimeoutPicker() {
#ifdef SAMOS_PRODUCT
  // SamOS range: every minute 1-10, then 永不. The picker value 11 is the
  // never slot; it persists as SLEEP_TIMEOUT_NEVER_MINUTES, which
  // getSleepTimeoutMs() already treats as "no auto-standby". A legacy
  // 15/30-minute value stays in force until the user confirms a new one
  // (the picker opens clamped at 10, cancelling keeps the legacy value).
  constexpr int kNeverSlot = 11;
  const int initial = SETTINGS.sleepTimeoutMinutes >= CrossPointSettings::SLEEP_TIMEOUT_NEVER_MINUTES
                          ? kNeverSlot
                          : std::min<int>(SETTINGS.sleepTimeoutMinutes, 10);
  startActivityForResultWith<IntervalSelectionActivity>(
      [this](const ActivityResult& result) {
        if (!result.isCancelled) {
          const int value = std::get<IntervalResult>(result.data).value;
          SETTINGS.sleepTimeoutMinutes =
              value >= kNeverSlot ? CrossPointSettings::SLEEP_TIMEOUT_NEVER_MINUTES : static_cast<uint8_t>(value);
          SETTINGS.saveToFile();
        }
        requestUpdate();
      },
      "SleepTimeoutInterval", StrId::STR_TIME_TO_SLEEP, initial, 1, kNeverSlot, 1, 1,
      StrId::STR_SLEEP_TIMER_VALUE_FORMAT, false, StrId::STR_SLEEP_NEVER);
#else
  startActivityForResultWith<IntervalSelectionActivity>(
      [this](const ActivityResult& result) {
        if (!result.isCancelled) {
          SETTINGS.sleepTimeoutMinutes = static_cast<uint8_t>(std::get<IntervalResult>(result.data).value);
          SETTINGS.saveToFile();
        }
        requestUpdate();
      },
      "SleepTimeoutInterval", StrId::STR_TIME_TO_SLEEP, SETTINGS.sleepTimeoutMinutes,
      CrossPointSettings::MIN_SLEEP_TIMEOUT_MINUTES, CrossPointSettings::MAX_SLEEP_TIMEOUT_MINUTES, 1, 5,
      StrId::STR_SLEEP_TIMER_VALUE_FORMAT, false, StrId::STR_SLEEP_NEVER);
#endif
}

void SettingsActivity::openReadingBackgroundMenu() {
  static constexpr StrId OPTIONS[] = {StrId::STR_STATE_OFF, StrId::STR_CUSTOM_IMAGE};
  optionPopup.show(StrId::STR_READING_BACKGROUND, OPTIONS, static_cast<int>(std::size(OPTIONS)),
                   SETTINGS.readingBackgroundEnabled ? 1 : 0, [this](const int selected) {
                     if (selected == 0) {
                       SETTINGS.readingBackgroundEnabled = 0;
                       SETTINGS.saveToFile();
                       requestUpdate();
                       return;
                     }
                     openReadingBackgroundPicker();
                   });
  requestUpdate();
}

void SettingsActivity::openReadingBackgroundPicker() {
  const bool started = startActivityForResultWith<FileBrowserActivity>(
      [this](const ActivityResult& result) {
        if (result.isCancelled) return;
        const auto* selected = std::get_if<FilePathResult>(&result.data);
        if (!selected) {
          LOG_ERR("SET", "PNG picker returned no path");
          return;
        }

        GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
        if (readingBackground::createCacheFromPng(renderer, selected->path.c_str())) {
          SETTINGS.readingBackgroundEnabled = 1;
          SETTINGS.saveToFile();
          requestUpdate();
        } else {
          optionPopup.show(StrId::STR_FAILED_LOWER, OK_OPTION, static_cast<int>(std::size(OK_OPTION)), 0, [](int) {});
        }
      },
      kImagePickerStart, FileBrowserActivity::Mode::PickPng);
  if (!started) {
    optionPopup.show(StrId::STR_MEMORY_ERROR, OK_OPTION, static_cast<int>(std::size(OK_OPTION)), 0, [](int) {});
    requestUpdate();
  }
}

std::string SettingsActivity::settingValueText(const SettingInfo& setting) {
  if (setting.valuePtr == &CrossPointSettings::readingBackgroundEnabled) {
    return SETTINGS.readingBackgroundEnabled ? tr(STR_CUSTOM_IMAGE) : tr(STR_STATE_OFF);
  }
  if (setting.action == SettingAction::HomeButton) return tr(STR_CONFIGURE);
  if (setting.type == SettingType::ENUM && setting.valuePtr != nullptr) {
    // Guard like the valueGetter branch below: a corrupt/migrated settings
    // byte must not index past the enum table.
    const uint8_t value = setting.valuePtr == &CrossPointSettings::uiTheme &&
                                  SETTINGS.uiTheme == CrossPointSettings::COVER_GRID && !UITheme::supportsCoverGrid()
                              ? CrossPointSettings::LYRA
                              : SETTINGS.*(setting.valuePtr);
    const auto enumLabels = setting.enumLabels();
    if (value >= enumLabels.size()) return "";
    return I18N.get(enumLabels[value]);
  }
  if (setting.type == SettingType::ENUM && setting.valueGetter) {
    const uint8_t value = setting.valueGetter();
    if (!setting.enumStringValues.empty() && value < setting.enumStringValues.size()) {
      return setting.enumStringValues[value];
    }
    const auto enumLabels = setting.enumLabels();
    if (value < enumLabels.size()) {
      return I18N.get(enumLabels[value]);
    }
    return "";
  }
  if (setting.type == SettingType::VALUE && setting.valuePtr != nullptr) {
    if (setting.nameId == StrId::STR_TIME_TO_SLEEP) {
      if (SETTINGS.sleepTimeoutMinutes >= CrossPointSettings::SLEEP_TIMEOUT_NEVER_MINUTES) {
        return tr(STR_SLEEP_NEVER);
      }
      char valueBuffer[32];
      snprintf(valueBuffer, sizeof(valueBuffer), tr(STR_SLEEP_TIMER_VALUE_FORMAT),
               static_cast<unsigned int>(SETTINGS.*(setting.valuePtr)));
      return valueBuffer;
    }
    return std::to_string(SETTINGS.*(setting.valuePtr));
  }
  return "";
}

#ifdef SAMOS_LEGACY_PRODUCT
void SettingsActivity::drawSamSettings(UiScreen& screen) {
  const auto& theme = screen.theme();
  auto& target = screen.target();
  // No 「設定」 page title (v3.11 mockup): the status bar stays, the profile
  // card moves up under it and stays fixed while the sections scroll below.
  screen.insetContent(fui::Insets{theme.spaceSm, theme.spaceLg, theme.spaceSm, theme.spaceLg});
  const int gap = std::max<int>(12, theme.spaceSm);
  const int bodyHeight = target.lineHeight(theme.bodyText.font);
  const int smallHeight = target.lineHeight(theme.smallText.font);
#ifdef SAMOS_PRODUCT
  // Same avatar edge as the old card (its height minus the old 18px pads,
  // extra 44px included); only the frame shrinks, to 10px above/below the
  // avatar, so the avatar is neither smaller nor clipped by the frame.
  const int avatarSize = bodyHeight + smallHeight + gap + 44;
#else
  const int avatarSize = bodyHeight + smallHeight + gap;
#endif
  const int profileHeight = avatarSize + 20;
  SamProfile::drawCard(screen, renderer, screen.takeTop(profileHeight, 18), ACTION_TAB_USER + 20, 0, avatarSize);

  const fui::Rect viewport = screen.body();
  const int rowHeight = std::clamp(bodyHeight + 24, 56, 80);
  const int headingHeight = bodyHeight + 8;
  constexpr int kHeadingGap = 8;
  constexpr int kSectionGap = 24;
  const int flatCount = samFlatCount();
  if (static_cast<int>(rowValues_.size()) != flatCount) {
    rowValues_.assign(static_cast<size_t>(flatCount), std::string());
  }
  if (flatCount > 0) nav.selected = std::clamp(static_cast<int>(nav.selected), 0, flatCount - 1);

  // Virtual layout pass: total height (for the scroll clamp) and the
  // selected row's span (button navigation pulls it into view; swipe
  // scrolling does not move the selection, so it never snaps back).
  int totalHeight = 0;
  int selectedTop = 0;
  int selectedBottom = 0;
  {
    int y = 0;
    int flat = 0;
    for (int category = 0; category < categoryCount; ++category) {
      const int rows = static_cast<int>(settingsForCategory(category).size());
      const int boxTop = y + headingHeight + kHeadingGap;
      for (int i = 0; i < rows; ++i, ++flat) {
        if (flat == nav.selected) {
          selectedTop = boxTop + i * rowHeight - (i == 0 ? headingHeight + kHeadingGap : 0);
          selectedBottom = boxTop + (i + 1) * rowHeight;
        }
      }
      y = boxTop + rows * rowHeight + (category + 1 < categoryCount ? kSectionGap : 8);
    }
    totalHeight = y;
  }
  samViewportH_ = viewport.height;
  samScrollMax_ = std::max(0, totalHeight - viewport.height);
  if (nav.selected != samLastSelected_) {
    if (selectedTop < samScrollY_) samScrollY_ = selectedTop;
    if (selectedBottom > samScrollY_ + viewport.height) samScrollY_ = selectedBottom - viewport.height;
  }
  samLastSelected_ = nav.selected;
  samScrollY_ = std::clamp(samScrollY_, 0, samScrollMax_);

  const bool showFocus = showMainTabContentSelection();
  int drawnRows = 0;
  {
    // Rows/boxes partially under the profile card or the tab bar are
    // clipped to the viewport; their hit rects are clipped the same way.
    GfxRenderer::ClipScope clip(renderer, viewport.x, viewport.y, viewport.width, viewport.height);
    int y = viewport.y - samScrollY_;
    int flat = 0;
    for (int category = 0; category < categoryCount; ++category) {
      const auto& settings = settingsForCategory(category);
      const int rows = static_cast<int>(settings.size());
      if (y + headingHeight > viewport.y && y < viewport.bottom()) {
        auto heading = theme.bodyText;
        heading.bold = true;
        heading.maxLines = 1;
        SamPageUi::Bold bold(renderer, 1);
        target.text(fui::Rect{viewport.x, static_cast<int16_t>(y), viewport.width,
                              static_cast<int16_t>(bodyHeight)},
                    I18N.get(categoryNames[category]), heading);
      }
      const int boxTop = y + headingHeight + kHeadingGap;
      const int boxHeight = rows * rowHeight;
      const fui::Rect box{viewport.x, static_cast<int16_t>(boxTop), viewport.width,
                          static_cast<int16_t>(boxHeight)};
      if (box.bottom() > viewport.y && box.y < viewport.bottom()) {
        target.fill(box, fui::Paint::solid(fui::Color::White), SamPageUi::CARD_RADIUS);
        target.stroke(box, fui::Paint::solid(fui::Color::Black), 2, SamPageUi::CARD_RADIUS);
        for (int i = 1; i < rows; ++i) {
          const int16_t sepY = static_cast<int16_t>(boxTop + i * rowHeight);
          if (sepY > viewport.y && sepY < viewport.bottom()) {
            target.line({static_cast<int16_t>(box.x + 2), sepY},
                        {static_cast<int16_t>(box.right() - 3), sepY}, 1,
                        fui::Paint::solid(fui::Color::Black));
          }
        }
      }
      for (int i = 0; i < rows; ++i, ++flat) {
        const int rowY = boxTop + i * rowHeight;
        if (rowY + rowHeight <= viewport.y || rowY >= viewport.bottom()) continue;
        ++drawnRows;
        const SettingInfo& setting = settings[static_cast<size_t>(i)];
        const bool focused = showFocus && flat == nav.selected;
        const fui::Color ink = focused ? fui::Color::White : fui::Color::Black;
        const fui::Color bg = focused ? fui::Color::Black : fui::Color::White;
        if (focused) {
          target.fill(fui::Rect{static_cast<int16_t>(box.x + 4), static_cast<int16_t>(rowY + 3),
                                static_cast<int16_t>(box.width - 8), static_cast<int16_t>(rowHeight - 6)},
                      fui::Paint::solid(fui::Color::Black), 10);
        }
        constexpr int kIconSize = 32;
        const int iconX = box.x + 16;
        drawSamSettingIcon(target, setting,
                           fui::Rect{static_cast<int16_t>(iconX),
                                     static_cast<int16_t>(rowY + (rowHeight - kIconSize) / 2), kIconSize,
                                     kIconSize},
                           ink, bg, theme.bodyText);
        const int labelX = iconX + kIconSize + 12;
        const int textY = rowY + (rowHeight - bodyHeight) / 2;
        // Right side: a switch for on/off rows, value + chevron otherwise.
        const auto labels = setting.enumLabels();
        // Reading background is a toggle in storage but opens a menu
        // (off / custom image), so it shows its value like an enum row.
        const bool toggle = (setting.type == SettingType::TOGGLE &&
                             setting.valuePtr != &CrossPointSettings::readingBackgroundEnabled) ||
                            (setting.type == SettingType::ENUM && setting.enumStringValues.empty() &&
                             labels.size() == 2 && labels[0] == StrId::STR_STATE_OFF &&
                             labels[1] == StrId::STR_STATE_ON);
        int labelRight = box.right() - 16;
        if (toggle && (setting.valuePtr || setting.valueGetter)) {
          const bool checked = setting.valuePtr ? SETTINGS.*(setting.valuePtr) != 0 : setting.valueGetter() != 0;
          constexpr int kSwitchW = 52;
          constexpr int kSwitchH = 30;
          const fui::Rect track{static_cast<int16_t>(box.right() - 16 - kSwitchW),
                                static_cast<int16_t>(rowY + (rowHeight - kSwitchH) / 2), kSwitchW, kSwitchH};
          const int knob = kSwitchH - 8;
          const int knobX = checked ? track.right() - knob - 4 : track.x + 4;
          const fui::Rect knobRect{static_cast<int16_t>(knobX), static_cast<int16_t>(track.y + 4),
                                   static_cast<int16_t>(knob), static_cast<int16_t>(knob)};
          if (checked) {
            target.fill(track, fui::Paint::solid(ink), kSwitchH / 2);
            target.fill(knobRect, fui::Paint::solid(bg), static_cast<uint8_t>(knob / 2));
          } else {
            target.stroke(track, fui::Paint::solid(ink), 2, kSwitchH / 2);
            target.stroke(knobRect, fui::Paint::solid(ink), 2, static_cast<uint8_t>(knob / 2));
          }
          labelRight = track.x - 12;
        } else {
          const int chevronX = box.right() - 16 - 14;
          const int16_t mid = static_cast<int16_t>(rowY + rowHeight / 2);
          target.line({static_cast<int16_t>(chevronX), static_cast<int16_t>(mid - 8)},
                      {static_cast<int16_t>(chevronX + 9), mid}, 2, fui::Paint::solid(ink));
          target.line({static_cast<int16_t>(chevronX + 9), mid},
                      {static_cast<int16_t>(chevronX), static_cast<int16_t>(mid + 8)}, 2,
                      fui::Paint::solid(ink));
          rowValues_[static_cast<size_t>(flat)] = settingValueText(setting);
          const std::string& value = rowValues_[static_cast<size_t>(flat)];
          labelRight = chevronX - 10;
          if (!value.empty()) {
            auto valueStyle = theme.bodyText;
            valueStyle.color = ink;
            valueStyle.maxLines = 1;
            valueStyle.align = fui::TextAlign::Right;
            const int valueWidth = target.measureText(valueStyle.font, value.c_str(), valueStyle).width;
            target.text(fui::Rect{static_cast<int16_t>(labelRight - valueWidth), static_cast<int16_t>(textY),
                                  static_cast<int16_t>(valueWidth), static_cast<int16_t>(bodyHeight)},
                        value.c_str(), valueStyle);
            labelRight -= valueWidth + 12;
          }
        }
        auto labelStyle = theme.bodyText;
        labelStyle.color = ink;
        labelStyle.maxLines = 1;
        target.text(fui::Rect{static_cast<int16_t>(labelX), static_cast<int16_t>(textY),
                              static_cast<int16_t>(std::max(0, labelRight - labelX)),
                              static_cast<int16_t>(bodyHeight)},
                    I18N.get(setting.nameId), labelStyle);
        const int hitTop = std::max(rowY, static_cast<int>(viewport.y));
        const int hitBottom = std::min(rowY + rowHeight, static_cast<int>(viewport.bottom()));
        if (hitBottom - hitTop >= 24) {
          screen.frame().hit(fui::Rect{box.x, static_cast<int16_t>(hitTop), box.width,
                                       static_cast<int16_t>(hitBottom - hitTop)},
                             ACTION_ROW, static_cast<int16_t>(flat), fui::InputTouch);
        }
      }
      y = boxTop + boxHeight + kSectionGap;
    }
  }
  if (samScrollMax_ > 0 && totalHeight > 0) {
    // Scroll thumb in the side margin, like the mockup's right-edge bar.
    const int thumbHeight = std::max(48, viewport.height * viewport.height / totalHeight);
    const int thumbY = viewport.y + (viewport.height - thumbHeight) * samScrollY_ / samScrollMax_;
    target.fill(fui::Rect{static_cast<int16_t>(viewport.right() + 10), static_cast<int16_t>(thumbY), 5,
                          static_cast<int16_t>(thumbHeight)},
                fui::Paint::solid(fui::Color::Black), 2);
  }
  // Publish the drawn page size for hold-to-page button navigation.
  nav.visibleRows = std::max(1, viewport.height / rowHeight);
  nav.onListRendered(0, drawnRows > 0 ? drawnRows : 1, true);
  nav.drawnCount = flatCount;
}
#endif  // SAMOS_LEGACY_PRODUCT

void SettingsActivity::buildScreen(UiScreen& screen) {
  const auto applyCheckbox = [](const SettingInfo& setting, fui::ListItem& item) {
    item.toggle = false;
    const auto labels = setting.enumLabels();
    const bool checkbox = setting.type == SettingType::TOGGLE ||
                          (setting.type == SettingType::ENUM && setting.enumStringValues.empty() &&
                           labels.size() == 2 && labels[0] == StrId::STR_STATE_OFF && labels[1] == StrId::STR_STATE_ON);
    if (checkbox && (setting.valuePtr || setting.valueGetter)) {
      const bool checked = setting.valuePtr ? SETTINGS.*(setting.valuePtr) != 0 : setting.valueGetter() != 0;
      GUI.setCheckboxRow(item, checked);
    }
  };
  const auto& metrics = UITheme::getInstance().getMetrics();
#ifdef SAMOS_LEGACY_PRODUCT
  // Do not thicken every glyph in the list (including small help text).
  // Category emphasis uses the list's font style; reading bold stays independent.
  constexpr bool boldChineseCategories = false;
#else
#ifdef SAMOS_PRODUCT
  const bool boldChineseCategories = usesAccordion() && I18N.getLanguage() == Language::ZH_TW;
#else
  const bool boldChineseCategories = usesAccordion() && I18N.getLanguage() == Language::ZH_CN;
#endif
#endif
  const Rect content = pageContentRect();
  screen.setContentMarginFromScreen(fui::Insets{
      static_cast<int16_t>(content.y), static_cast<int16_t>(renderer.getScreenWidth() - content.x - content.width),
      static_cast<int16_t>(renderer.getScreenHeight() - content.y - content.height), static_cast<int16_t>(content.x)});

#ifdef SAMOS_LEGACY_PRODUCT
  drawSamSettings(screen);
  return;
#endif
  if (usesAccordion()) {
    const auto counts = accordionSettingCounts();
    for (int i = 0; i < listCount(); ++i) {
      const auto row = InxAccordionGeometry::rowAt(counts, expandedCategories, i);
#ifdef SAMOS_LEGACY_PRODUCT
      // The whole category row is already interactive; no redundant command label.
      rowValues_[i] = row.isCategory() ? "" : settingValueText(settingsForCategory(row.category)[row.setting]);
#else
      rowValues_[i] = row.isCategory() ? ((expandedCategories & (uint8_t{1} << row.category)) != 0 ? "-" : "+")
                                       : settingValueText(settingsForCategory(row.category)[row.setting]);
#endif
      rowItems_[i].value = rowValues_[i].empty() ? nullptr : rowValues_[i].c_str();
      rowItems_[i].toggle = false;
      if (!row.isCategory()) applyCheckbox(settingsForCategory(row.category)[row.setting], rowItems_[i]);
    }
    fui::ListProps props;
    props.items = rowItems_.data();
    props.count = static_cast<uint16_t>(rowItems_.size());
    props.action = ACTION_ROW;
    props.inputMask = fui::InputTouch;
    props.labelText = screen.theme().bodyText;
    props.valueText = screen.theme().bodyText;
#ifdef SAMOS_LEGACY_PRODUCT
    props.labelText.maxLines = 2;
    props.subtitleText = screen.theme().smallText;
    props.subtitleText.maxLines = 2;
    props.rowGap = std::max<int16_t>(6, screen.theme().listRowGap);
#endif
    syncListViewport(screen, props);
    if (!showMainTabContentSelection()) props.selectedIndex = -1;
    if (boldChineseCategories) {
      props.labelText.bold = false;
      props.valueText.bold = false;
    }
    GfxRenderer::SyntheticBoldScope syntheticBold(renderer, boldChineseCategories
                                                                ? CrossPointSettings::SYNTHETIC_BOLD_STANDARD
                                                                : CrossPointSettings::SYNTHETIC_BOLD_OFF);
    screen.list(props);
    return;
  }

  {
    GfxRenderer::SyntheticBoldScope syntheticBold(renderer, boldChineseCategories
                                                                ? CrossPointSettings::SYNTHETIC_BOLD_STANDARD
                                                                : CrossPointSettings::SYNTHETIC_BOLD_OFF);
    buildTabBar(screen, boldChineseCategories);
  }

  // rowItems_ (label/actionValue) was built by rebuildRowItems() when the
  // category was last selected/rebuilt; only the live value text needs
  // refreshing here, by assigning into the existing rowValues_ strings (no
  // vector growth) rather than building a new items/values vector on every
  // render.
  const auto& settings = *currentSettings;
  for (size_t i = 0; i < settings.size(); i++) {
    rowValues_[i] = settingValueText(settings[i]);
    rowItems_[i].value = rowValues_[i].empty() ? nullptr : rowValues_[i].c_str();
    rowItems_[i].toggle = false;
    applyCheckbox(settings[i], rowItems_[i]);
  }

  fui::ListProps props;
  props.items = rowItems_.data();
  props.count = static_cast<uint16_t>(rowItems_.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;               // air between the value and the row edge
  // Titles match the value's font size (smallText) so both sides of a row
  // read as one unit; labels that still don't fit wrap onto a second line.
  // maxLines=2 also marks the style explicitly set (an all-default smallText
  // fails textStyleUnset and the list would substitute bodyText back); the
  // common fits-on-one-line case takes the renderer's fast path anyway.
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;
  syncTabListViewport(screen, props);
  screen.list(props);
}

void SettingsActivity::drawChrome() {
  const auto pageWidth = renderer.getScreenWidth();
  const auto& metrics = UITheme::getInstance().getMetrics();

  // Header via GUI.drawHeader (already FreeInkUI-themed) for the battery
  // indicator; the rest of the screen renders through the app.
  // Version rides in the header's trailing label slot: the footer position
  // conflicts with button hints on non-touch devices.
  // With the main tab bar this draws the status bar + bottom tabs and the
  // title is not shown (the v3.11 page has no 「設定」 heading); the title
  // only surfaces in the non-tab header fallback.
  drawPageHeader(Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SETTINGS_TITLE),
                 CROSSPOINT_VERSION);
}

void SettingsActivity::drawFooter() {
#ifdef SAMOS_LEGACY_PRODUCT
  const auto productLabels = mainTabButtonLabels(tr(STR_BACK), tr(STR_SELECT), listCount() > 1);
  GUI.drawButtonHints(renderer, productLabels.btn1, productLabels.btn2, productLabels.btn3, productLabels.btn4);
  return;
#endif
  if (usesAccordion()) {
    const auto labels = mainTabButtonLabels(tr(STR_BACK), tr(STR_TOGGLE), listCount() > 1);
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    return;
  }
  const int ring = ringPos();
  const auto confirmLabel =
      (ring == 0) ? I18N.get(categoryNames[(selectedCategoryIndex + 1) % categoryCount])
                  : (ring > 0 && (*currentSettings)[ring - 1].nameId == StrId::STR_TIME_TO_SLEEP ? tr(STR_SELECT)
                                                                                                 : tr(STR_TOGGLE));

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), confirmLabel, tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}

void SettingsActivity::render(RenderLock&& lock) {
  if (optionPopup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}
