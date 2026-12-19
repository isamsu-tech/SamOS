#include "HeaderDateUtils.h"

#include <GfxRenderer.h>
#include <HalPowerManager.h>
#include <I18n.h>

#include <ctime>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "ReadingStatsStore.h"
#include "components/StatusBarSpec.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/TimeUtils.h"

namespace {
#ifdef SAMOS_PRODUCT
constexpr int kStatusFontId = StatusBarSpec::kFontId;
constexpr int kReminderFontId = StatusBarSpec::kFontId;
constexpr int kStatusTextY = StatusBarSpec::kTextTopOffset;
#else
constexpr int kStatusFontId = BaseTheme::STATUS_NUMERIC_FONT_ID;
constexpr int kReminderFontId = SMALL_FONT_ID;  // keeps its CJK fallback
constexpr int kStatusTextY = 5;
#endif
void drawHeaderTopLine(const GfxRenderer& renderer, const ThemeMetrics& metrics, const int pageWidth,
                       const std::string& dateText, const std::string& reminderText) {
  const bool showBatteryPercentage =
      SETTINGS.hideBatteryPercentage != CrossPointSettings::HIDE_BATTERY_PERCENTAGE::HIDE_ALWAYS;
#ifdef SAMOS_PRODUCT
  const int batteryX = pageWidth - StatusBarSpec::kEdgeInset - metrics.batteryWidth;
#else
  const int batteryX = pageWidth - 12 - metrics.batteryWidth;
#endif
  int rightEdge = batteryX - 8;

  if (showBatteryPercentage) {
#ifdef SAMOS_PRODUCT
    // Fixed reserve (v3.1): "100%" field in the smaller percent
    // font, tight against the glyph (kPercentGap, no bolt slot --
    // the charging bolt is inside the glyph), so the date does not
    // shift with digit count or plugging in and never covers the
    // percentage. rightEdge starts 8 px left of the glyph, so
    // subtracting the field + gap leaves the date ending 8 px clear
    // of the percentage's left edge at "100%".
    rightEdge -= renderer.getTextWidth(StatusBarSpec::kPercentFontId, "100") + StatusBarSpec::kPercentGap;
#else
    const std::string batteryText = std::to_string(powerManager.getBatteryPercentage()) + "%";
    rightEdge -= renderer.getTextWidth(kStatusFontId, batteryText.c_str()) + 4;
#endif
  }

  int dateX = rightEdge;
  if (!dateText.empty()) {
    const int dateWidth = renderer.getTextWidth(kStatusFontId, dateText.c_str());
    dateX = std::max(metrics.contentSidePadding, rightEdge - dateWidth);
#ifdef SAMOS_PRODUCT
    // Date ink on the battery cluster's centre line (StatusBarSpec.h
    // v3.0), same line as the FUI header clock/percentage beside it.
    const int dateY =
        GUI.statusTextY(renderer, kStatusFontId, dateText.c_str(), metrics.topPadding + StatusBarSpec::kCentreOffset);
    renderer.drawText(kStatusFontId, dateX, dateY, dateText.c_str());
#else
    renderer.drawText(kStatusFontId, dateX, metrics.topPadding + kStatusTextY, dateText.c_str());
#endif
  }

  if (!reminderText.empty()) {
    const int reminderX = metrics.contentSidePadding;
    const int maxReminderWidth = std::max(0, dateX - reminderX - 12);
    if (maxReminderWidth > 0) {
      const std::string truncated = renderer.truncatedText(kReminderFontId, reminderText.c_str(), maxReminderWidth);
#ifdef SAMOS_PRODUCT
      const int reminderY = GUI.statusTextY(renderer, kReminderFontId, truncated.c_str(),
                                            metrics.topPadding + StatusBarSpec::kCentreOffset);
      renderer.drawText(kReminderFontId, reminderX, reminderY, truncated.c_str());
#else
      renderer.drawText(kReminderFontId, reminderX, metrics.topPadding + kStatusTextY, truncated.c_str());
#endif
    }
  }
}

std::string formatHeaderDateText(const uint32_t timestamp, const bool usedFallback) {
  (void)usedFallback;
  return TimeUtils::formatDate(timestamp, false);
}
}  // namespace

HeaderDateUtils::DisplayDateInfo HeaderDateUtils::getDisplayDateInfo() {
  const uint32_t authoritativeTimestamp = TimeUtils::getAuthoritativeTimestamp();
  if (TimeUtils::isClockValid(authoritativeTimestamp)) {
    return {authoritativeTimestamp, false};
  }

  if (TimeUtils::isClockValid(APP_STATE.lastKnownValidTimestamp)) {
    return {APP_STATE.lastKnownValidTimestamp, true};
  }

  bool usedFallback = false;
  const uint32_t timestamp = READING_STATS.getDisplayTimestamp(&usedFallback);
  return {timestamp, usedFallback};
}

std::string HeaderDateUtils::getDisplayDateText() {
  const auto info = getDisplayDateInfo();
  return formatHeaderDateText(info.timestamp, info.usedFallback);
}

std::string HeaderDateUtils::getSyncDayReminderText() {
  // The upstream "SyncDay" reminder easter egg has no equivalent in this fork.
  return "";
}

void HeaderDateUtils::drawTopLine(const GfxRenderer& renderer, const std::string& dateText) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  drawHeaderTopLine(renderer, metrics, pageWidth, dateText, getSyncDayReminderText());
}

void HeaderDateUtils::drawHeaderWithDate(const GfxRenderer& renderer, const char* title, const char* subtitle) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, title, subtitle);
  drawHeaderTopLine(renderer, metrics, pageWidth, getDisplayDateText(), getSyncDayReminderText());
}
