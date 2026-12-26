#pragma once
// SamOS daily alarm: one alarm, persisted in CrossPointSettings
// (samAlarmEnabled/Hour/Minute/Alert). ActivityManager::loop() polls
// alarmDue() every iteration while the device is awake; when it fires the
// manager pushes SamAlarmRingActivity over the current screen.
//
// Deep sleep is NOT woken for the alarm: the sleep path
// (HalPowerManager::startDeepSleep) arms only the power-button GPIO wake,
// and re-arming a timer wake there belongs to the wake/sleep work, not this
// module. If the device sleeps through the alarm minute, the alarm does not
// fire late; it fires at the next day's set time once awake.
#include <cstdint>

namespace sam {

// Alert modes, same encoding as the Pomodoro end alert.
enum class AlarmAlert : uint8_t { Vibrate = 0, Sound = 1, Both = 2 };

// True exactly once per day: enabled, local time has reached HH:MM:00 and
// is still within that minute, and this day's firing has not happened yet.
// Marks the day as fired when it returns true.
bool alarmDue();

// The ring screen reports back so a second poll cannot stack another ring
// screen, and so stopping the ring does not re-fire within the same minute.
void alarmRingStarted();
void alarmRingStopped();
bool alarmRinging();

// Seconds until the next alarm minute starts (today if still ahead,
// else tomorrow); 0 when disabled or the clock is not set. Standby
// light sleep caps its slice at this so the ring check in
// ActivityManager::loop() runs inside the alarm minute.
uint32_t alarmSecondsUntil();

}  // namespace sam
