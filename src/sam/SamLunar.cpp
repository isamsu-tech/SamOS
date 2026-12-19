#ifdef SAMOS_PRODUCT
#include "SamLunar.h"

#include <cstdio>

#include "activities/apps/standby/ChineseAlmanac.h"

namespace sam {
namespace {
// Traditional names; every glyph is in the SamOS CJK subset
// (lib/EpdFont/scripts/samos_chars.txt, verified 2026-12-15).
constexpr const char* kMonthNames[12] = {"正月", "二月", "三月", "四月", "五月", "六月",
                                         "七月", "八月", "九月", "十月", "冬月", "臘月"};
constexpr const char* kDayNames[30] = {"初一", "初二", "初三", "初四", "初五", "初六", "初七", "初八", "初九",
                                       "初十", "十一", "十二", "十三", "十四", "十五", "十六", "十七", "十八",
                                       "十九", "二十", "廿一", "廿二", "廿三", "廿四", "廿五", "廿六", "廿七",
                                       "廿八", "廿九", "三十"};
}  // namespace

bool formatLunarDate(const std::tm& local, char* out, const size_t outSize) {
  if (out == nullptr || outSize == 0) return false;
  out[0] = '\0';
  AlmanacDay day{};
  if (!computeAlmanac(local, day)) return false;
  if (day.lunarMonth < 1 || day.lunarMonth > 12 || day.lunarDay < 1 || day.lunarDay > 30) return false;
  snprintf(out, outSize, "%s%s%s", day.lunarLeap ? "閏" : "", kMonthNames[day.lunarMonth - 1],
           kDayNames[day.lunarDay - 1]);
  return true;
}

}  // namespace sam
#endif  // SAMOS_PRODUCT
