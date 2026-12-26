#pragma once

#include <Arduino.h>
#include <BatteryMonitor.h>
#include <InputManager.h>
#include <Logging.h>
#include <freertos/semphr.h>

#include <cassert>

#include "HalGPIO.h"

class HalPowerManager;
extern HalPowerManager powerManager;  // Singleton

class HalPowerManager {
  int normalFreq = 0;  // MHz
  bool isLowPower = false;

  mutable int _batteryCachedPercent = 0;         // Last read battery percentage (0-100)
  mutable unsigned long _batteryLastPollMs = 0;  // Timestamp of last battery read in milliseconds
  mutable bool _batteryHasReading = false;       // gauge path: first reading accepted as-is
  mutable int _batteryEmaX10 = -1;               // gauge path: EMA of estimate x10 (-1 = unseeded)
  mutable unsigned long _batteryFullSinceMs = 0;  // plugged+terminated-full condition first seen (0 = not seen)
  mutable unsigned long _batteryLastLogMs = 0;   // last throttled [BAT] diagnostic log
  // v3.3 display smoothing: last display change time (rate limit) and a
  // 3-sample pack-voltage ring for median filtering load sag spikes.
  mutable unsigned long _batteryLastDisplayChangeMs = 0;
  mutable uint16_t _batteryMvRing[3] = {0, 0, 0};
  mutable uint8_t _batteryMvRingCount = 0;
  mutable uint8_t _batteryMvRingNext = 0;
  // v3.4 stock Metalio display policy (CloudZao/Metalio-E-INK4
  // bq27220_gauge.cc + docs/battery-soc-and-charge.md): voltage-linear
  // SOC, 60-point moving average, 30 s monotonic 1% step.
  mutable float _batteryFilterBuf[60] = {};
  mutable uint8_t _batteryFilterIdx = 0;
  mutable bool _batteryFilterPrimed = false;
  mutable float _batteryFilterSum = 0.0f;
  mutable int _batteryDisplayedSoc = -1;
  mutable unsigned long _batteryLastStepMs = 0;
  mutable unsigned long _batteryFullAboveSinceMs = 0;
  mutable int _batteryLastChargeDir = 0;
  mutable bool _batteryChargingForDisplay = false;

  enum LockMode { None, NormalSpeed };
  LockMode currentLockMode = None;
  // v3.48: true while esp_pm automatic light sleep owns the CPU clock
  // (WiFi-connected standby). setPowerSaving() must not fight PM DFS
  // with manual setCpuFrequencyMhz() transitions in that window.
  bool autoLightSleep_ = false;
  SemaphoreHandle_t modeMutex = nullptr;  // Protect lock mode, clock transitions, and isLowPower

 public:
  // PowerButtonHeld: woken by the key, which is still down; the caller's own key
  // handling sees the rest of that press (Read Pico SamOS).
  enum class LightSleepWakeReason : uint8_t { Timer, PowerButton, PowerButtonHeld, Failed };

#if BOARD_HAS_PSRAM
  static constexpr int LOW_POWER_FREQ = 80;  // MHz
#else
  static constexpr int LOW_POWER_FREQ = 10;  // MHz
#endif
  static constexpr unsigned long IDLE_POWER_SAVING_MS = 3000;  // ms
  static constexpr unsigned long BATTERY_POLL_MS = 1500;       // ms

  void begin();

  // Control CPU frequency for power saving
  void setPowerSaving(bool enabled);

  // v3.48 WiFi standby automatic light sleep (Metalio): esp_pm DFS
  // 80-240 MHz with light_sleep_enable, power key (GPIO3, low level)
  // armed as a wake source. The caller keeps the station in
  // WIFI_PS_MIN_MODEM so the association survives; PM locks held by
  // the WiFi driver gate the actual sleep between DTIM beacons.
  // setWifiAutoLightSleep(false) restores min=max=normalFreq with
  // light sleep off and clears the GPIO wake/interrupt state.
  // Returns false when PM is not compiled in or configure failed;
  // the caller then stays on the v3.47 modem-sleep-only standby.
  bool setWifiAutoLightSleep(bool enabled);
  bool wifiAutoLightSleep() const { return autoLightSleep_; }

  // Setup wake up GPIO and enter deep sleep
  // Should be called inside main loop() to handle the currentLockMode
  void startDeepSleep(HalGPIO& gpio) const;

  // True when this board can run a light-sleep cycle at all. Only the
  // runtime-selected X3 profiles and Read Pico have validated standby wake
  // wiring; every other target reports false. Read Pico's is valid whenever the
  // FCA9555 came up, and its wake set is armed in HalPowerManager.cpp (IOE INT#
  // GPIO41, low level) rather than from a GPIO power pin.
  bool canStandbyLightSleep(const HalGPIO& gpio) const;

  // Enter one light-sleep cycle. GPIO and timer wake sources are removed before returning.
  LightSleepWakeReason lightSleepFor(uint32_t seconds) const;

  // Standby's side-key bookkeeping (Read Pico). A Standby that is just opening forgets
  // the key events seen so far; main.cpp reports while it is judging a press, and
  // Standby does not light-sleep in the middle of one.
  static void beginStandbyKeyWatch();
  static void setSideKeyBusy(bool busy);
  static bool sideKeyBusy();

  // Get battery percentage (range 0-100)
  uint16_t getBatteryPercentage() const;
  // Stock charging flag for the bolt icon: gauge current > +5 mA and
  // displayed level < 100 (full pack on the cable shows no bolt).
  // Updated by getBatteryPercentage() polls; before the first poll it
  // falls back to USB presence via the caller.
  bool isChargingForDisplay() const { return _batteryChargingForDisplay; }
  bool batteryDisplaySeeded() const { return _batteryDisplayedSoc >= 0; }

  // RAII helper class to manage power saving locks
  // Usage: create an instance of Lock in a scope to disable power saving, for example when running a task that needs
  // full performance. When the Lock instance is destroyed (goes out of scope), power saving will be re-enabled.
  class Lock {
    friend class HalPowerManager;
    bool valid = false;

   public:
    explicit Lock();
    ~Lock();

    // Non-copyable and non-movable
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    Lock(Lock&&) = delete;
    Lock& operator=(Lock&&) = delete;
  };
};
