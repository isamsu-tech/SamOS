#ifdef SAMOS_PRODUCT
#include "SamAlarm.h"

#include <HalClock.h>
#include <Logging.h>

#include <ctime>

#include "CrossPointSettings.h"

namespace sam {
namespace {
// Day key (yyyymmdd) of the last firing; 0 = never this boot. A reboot
// inside the alarm minute can therefore fire again after boot, which is
// the safer failure for an alarm.
int lastFiredDay = 0;
bool ringing = false;
}  // namespace

bool alarmDue() {
  if (ringing || SETTINGS.samAlarmEnabled == 0) return false;
  std::tm local{};
  if (!halClock.localTime(local)) return false;
  if (local.tm_hour != SETTINGS.samAlarmHour || local.tm_min != SETTINGS.samAlarmMinute) return false;
  const int dayKey = (local.tm_year + 1900) * 10000 + (local.tm_mon + 1) * 100 + local.tm_mday;
  if (dayKey == lastFiredDay) return false;
  lastFiredDay = dayKey;
  LOG_INF("SAMOS", "alarm due %02u:%02u", static_cast<unsigned>(SETTINGS.samAlarmHour),
          static_cast<unsigned>(SETTINGS.samAlarmMinute));
  return true;
}

void alarmRingStarted() { ringing = true; }
void alarmRingStopped() { ringing = false; }
bool alarmRinging() { return ringing; }

uint32_t alarmSecondsUntil() {
  if (SETTINGS.samAlarmEnabled == 0) return 0;
  std::tm local{};
  if (!halClock.localTime(local)) return 0;
  const int32_t nowSec = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec;
  const int32_t alarmSec = SETTINGS.samAlarmHour * 3600 + SETTINGS.samAlarmMinute * 60;
  int32_t delta = alarmSec - nowSec;
  if (delta <= 0) {
    // Inside the alarm minute (not yet fired or ringing): wake now.
    // Past it: tomorrow's alarm.
    if (delta > -60) return 1;
    delta += 24 * 3600;
  }
  return static_cast<uint32_t>(delta);
}

}  // namespace sam
#endif  // SAMOS_PRODUCT
