#include "HalPowerManager.h"

#include <BoardConfig.h>
#if FREEINK_DEVICE_METALIO_EINK4
#include <MetalioEink4Board.h>
#endif
#if FREEINK_DEVICE_READPICO
#include <BoardReadPico.h>
#endif
#include <Logging.h>
#include "StandbyDiag.h"
#include <PowerManager.h>
#include <WiFi.h>

#include <atomic>
#include <driver/gpio.h>
#include <esp_pm.h>
#include <esp_sleep.h>
#include <esp_wifi.h>
#include <soc/soc_caps.h>

#include <cassert>

#if CONFIG_IDF_TARGET_ESP32C3 && FREEINK_CAP_BLE_HID_HOST
#include <BleKeyboardHost.h>
#endif

#include "HalGPIO.h"
#include "Waveshare397Power.h"

#if FREEINK_DEVICE_PAPERMONO
#include <M5Pm1.h>
#endif

HalPowerManager powerManager;  // Singleton instance

// GPIO13 is the existing Xteink C3 deep-sleep shutdown signal; the X3 profile
// also identifies it as the SD power rail. Its X4 hardware role is unverified.
// Other boards use it for unrelated signals, including X4 Pro display CS.
static constexpr gpio_num_t XTEINK_C3_GPIO13 = GPIO_NUM_13;

namespace {
#if !FREEINK_DEVICE_READPICO
struct StandbyRetention {
  int8_t pin;
  int activeLevel;
};

StandbyRetention standbyRetention() {
  const auto& board = BoardConfig::ACTIVE;
  switch (board.board) {
    case BoardConfig::Board::XteinkX4:
      return {board.power.latch0, HIGH};
    case BoardConfig::Board::XteinkX3:
    case BoardConfig::Board::XteinkX3Uc8279:
      return {board.sd.powerEnable, board.sd.powerActiveHigh ? HIGH : LOW};
    default:
      // All other profiles remain unvalidated.
      return {BoardConfig::PIN_UNASSIGNED, LOW};
  }
}
#endif  // !FREEINK_DEVICE_READPICO

#if FREEINK_DEVICE_READPICO
// Read Pico turns "off" through the CW32L010 PMU, not through the ESP: there is
// no ESP-side deep-sleep wake source on this board (the FCA9555 INT# on GPIO41
// and the CST836U INT# on GPIO43 are not RTC-capable pads, and the real wake
// events — PMU key, AC-in, RTC alarm — belong to the PMU; read-pico.md B9/B10).
// Installing this hook is what keeps freeink::PowerManager::deepSleep() from
// calling esp_deep_sleep_start() and stranding the chip with nothing able to
// wake it. Signature is void() while the board calls return bool, so the failure
// is logged here; a returned hook means the PMU never cut the rail, and the SDK
// then idles instead of sleeping.
void readPicoHostShutdown() {
#ifdef SAMOS_LEGACY_PRODUCT
  // SamOS power-off is the real off (the reference firmware's APP_SLEEP_OFF): the
  // side key has to be held about a second to turn it back on. Soft sleep woke on a
  // short press, which SamOS uses for Standby.
  if (BoardReadPico::pmuPowerOff()) return;
  LOG_ERR("PWR", "PMU power-off handoff failed; trying soft sleep");
  if (BoardReadPico::pmuSoftSleep()) return;
#else
  // The sleep-screen path: HOST_SOFT_SLEEP asks the PMU to drop the host EN rail
  // (same endpoint as the reference firmware's APP_SLEEP_DEEP). It only accepts
  // the request from RUNNING, which it re-establishes internally.
  if (BoardReadPico::pmuSoftSleep()) return;

  LOG_ERR("PWR", "PMU soft-sleep handoff failed; requesting a full power-off");
  if (BoardReadPico::pmuPowerOff()) return;
#endif

  // Nothing else can turn this board off, and there is no wake source to arm, so
  // report it and let the SDK idle rather than entering a wake-less deep sleep.
  LOG_ERR("PWR", "PMU power-off handoff failed; no ESP wake source, idling");
}

// Read Pico light sleep: one LEVEL wake on the FCA9555 INT# (GPIO41, active-low)
// plus the timer, armed through the board-agnostic freeink::PowerManager
// primitives. GPIO41 is a plain digital pad with no RTC capability, which is
// exactly why this is a light-sleep source and can never be a deep-sleep one
// (read-pico.md B9; PowerManager.h isDeepSleepWakePin()).
//
// The accelerometer INT1 (GPIO1, wake-high) is deliberately NOT armed. The
// SC7A20H only asserts INT1 after AOI1/HPIS1 pickup-wake configuration, and
// nothing programs those registers: the SDK IMU exposes begin/read/sleep/wake
// only (Imu.h), CrossMux has no pickup-to-wake feature, and CTRL3 (INT1_CFG)
// stays 0, so INT1 can never assert. Arming a level trigger on a line nothing
// drives would be dead configuration pretending to be a wake source; the
// primitive takes the high mask whenever a pickup-wake feature lands.
// Newest PMU event id handled by the previous wake of this Standby; 0 until the first
// one (a Standby that is just opening). Events after it that are still queued when the
// next sleep starts are presses nobody saw: the clock redraw holds the main loop for
// about 3 s each minute, and a tap in that window used to be dropped by the drain.
uint16_t g_standbyKeyBoundary = 0;
std::atomic<bool> g_sideKeyBusy{false};

HalPowerManager::LightSleepWakeReason lightSleepReadPico(const uint32_t seconds) {
  using LightSleepWakeReason = HalPowerManager::LightSleepWakeReason;
  constexpr uint64_t kIoeIntMask = 1ULL << READPICO_IOE_INT;

  if (seconds == 0) {
    LOG_ERR("PWR", "Invalid light-sleep request: seconds=0");
    return LightSleepWakeReason::Failed;
  }
  if (!BoardReadPico::ready()) {
    // Without the expander the INT# net has no driver and no reader, so there is
    // no wake source to arm and no way to attribute a wake.
    LOG_ERR("PWR", "FCA9555 is not up; no light-sleep wake source available");
    return LightSleepWakeReason::Failed;
  }

  // Release a pending assertion first: the expander's INT# is open-drain and NOT
  // latched, and reading its Input register is what releases it (fca9555.h).
  // Leaving a stale low on the line would end the sleep immediately.
#ifdef SAMOS_LEGACY_PRODUCT
  // Presses so far were already read as key levels; drop their PMU events so its
  // interrupt line releases and the next press changes INT# again. Left queued,
  // the full FIFO holds that line and no press can end the sleep. The newest event
  // id seen now marks the boundary: after the sleep only a later press counts, so
  // an old event the PMU reports late cannot close Standby by itself.
  bool keyDown = false;
  const uint16_t boundary = g_standbyKeyBoundary;
  const bool queuedPress = BoardReadPico::takePmuKeyPress(keyDown, boundary);
  const uint16_t lastIdBeforeSleep = BoardReadPico::pmuLastEventId();
  STANDBY_DIAG("pre-sleep %us: drained press=%d keyDown=%d int=%d lastId=%u boundary=%u",
               static_cast<unsigned>(seconds), queuedPress, keyDown, BoardReadPico::ioeIntAsserted(),
               lastIdBeforeSleep, boundary);
  g_standbyKeyBoundary = lastIdBeforeSleep;
  if (boundary != 0 && (queuedPress || keyDown)) {
    // A press since the last wake that the main loop never judged: answer it now.
    return keyDown ? LightSleepWakeReason::PowerButtonHeld : LightSleepWakeReason::PowerButton;
  }
#endif
  BoardReadPico::clearIoeInt();

  if (!freeink::PowerManager::armLightSleepWakeupLevels(kIoeIntMask, 0)) {
    LOG_ERR("PWR", "Failed to arm the GPIO%d light-sleep wake", READPICO_IOE_INT);
    return LightSleepWakeReason::Failed;
  }
  const esp_err_t timerError = esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(seconds) * 1000000ULL);
  if (timerError != ESP_OK) {
    freeink::PowerManager::clearLightSleepWakeup(kIoeIntMask);
    LOG_ERR("PWR", "Failed to arm the light-sleep timer: %d", static_cast<int>(timerError));
    return LightSleepWakeReason::Failed;
  }

  const esp_err_t sleepError = esp_light_sleep_start();
  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  freeink::PowerManager::clearLightSleepWakeup(kIoeIntMask);
  const esp_err_t timerCleanupError = esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);

  if (sleepError != ESP_OK) {
    LOG_ERR("PWR", "Light sleep failed: %d", static_cast<int>(sleepError));
    return LightSleepWakeReason::Failed;
  }
  if (timerCleanupError != ESP_OK) {
    LOG_ERR("PWR", "Failed to clean up the light-sleep timer: %d", static_cast<int>(timerCleanupError));
    return LightSleepWakeReason::Failed;
  }

#ifdef SAMOS_LEGACY_PRODUCT
  // The PMU's key event is authoritative, whatever ended the sleep: a press can
  // also land just before a timer wake (read_pico main/sleep.c does the same).
  const bool wakePress = BoardReadPico::takePmuKeyPress(keyDown, lastIdBeforeSleep);
  STANDBY_DIAG("woke cause=%d press=%d keyDown=%d lastId=%u type=%u", static_cast<int>(cause), wakePress, keyDown,
               BoardReadPico::pmuLastEventId(), BoardReadPico::pmuLastEventType());
  if (wakePress && keyDown) {
    // Still down as the sleep ends: main.cpp's 50 ms key poll tells a tap from a
    // hold, but a quick tap can be over before it looks, and then nothing ended
    // Standby (device: a second press was needed). Watch the key here briefly: let go
    // within kTapWindowMs is a tap; still down hands the hold to main.cpp.
    constexpr unsigned long kTapWindowMs = 500;
    const unsigned long watchStart = millis();
    while (keyDown && millis() - watchStart < kTapWindowMs) {
      delay(20);
      (void)BoardReadPico::takePmuKeyPress(keyDown, BoardReadPico::pmuLastEventId());
    }
    STANDBY_DIAG("wake key %s after %lums", keyDown ? "held" : "released", millis() - watchStart);
  }
  g_standbyKeyBoundary = BoardReadPico::pmuLastEventId();
  if (g_standbyKeyBoundary == 0) g_standbyKeyBoundary = 1;  // 0 means "no wake yet"
  if (wakePress) {
    return keyDown ? LightSleepWakeReason::PowerButtonHeld : LightSleepWakeReason::PowerButton;
  }
  if (cause == ESP_SLEEP_WAKEUP_GPIO) {
    // Another expander input (card detect, charger): stay awake a while, as before.
    LOG_INF("PWR", "Light sleep ended by an expander input, not the key");
    return LightSleepWakeReason::Failed;
  }
#endif
  switch (cause) {
    case ESP_SLEEP_WAKEUP_TIMER:
      return LightSleepWakeReason::Timer;
    case ESP_SLEEP_WAKEUP_GPIO:
      // The armed line is the expander INT#, i.e. the PMU's own interrupt (power
      // key, AC-in, RTC alarm) or any other expander input change (card detect,
      // PGOOD). Reported as PowerButton because that is the only "an external
      // event ended the sleep" value the enum has; StandbyActivity leaves
      // immersive standby on it, which is the correct response to any of them.
      // No waitForPowerButtonRelease(): the key is PMU-owned and there is no GPIO
      // to poll.
      return LightSleepWakeReason::PowerButton;
    default:
      LOG_ERR("PWR", "Unexpected light-sleep wake cause: %d", static_cast<int>(cause));
      return LightSleepWakeReason::Failed;
  }
}
#endif  // FREEINK_DEVICE_READPICO

#if FREEINK_DEVICE_METALIO_EINK4
// Metalio standby light sleep (v3.45 test build, one mechanism only),
// following the stock firmware (stock-ref power_hw.cc
// power_hw_light_sleep_once): the ONLY GPIO wake source is the power
// key on GPIO3, active-low, armed as a level wake
// (gpio_wakeup_enable + esp_sleep_enable_gpio_wakeup), plus the timer.
// BOOT (GPIO0) is deliberately not armed. Deliberately NOT in this
// build, unlike v3.43: no deep-sleep shutdown fallback, no pad hold
// anywhere (not even the stock EPD RST hold), no WiFi modem-sleep
// (canStandbyLightSleep only allows sleep with WiFi fully off; modem
// sleep is the next step after this one is device-verified), no touch
// sleep. Shutdown stays the v3.44 infinite POWER_PULSE. MAIN/SCREEN
// rails stay up: dropping MAIN cold-resets the external BT module and
// its AT mode would need re-init on every wake, which is exactly the
// headphone path that must not regress; the rail cost is measured by
// the standby drain test instead of guessed here.
HalPowerManager::LightSleepWakeReason lightSleepMetalio(const uint32_t seconds) {
  using LightSleepWakeReason = HalPowerManager::LightSleepWakeReason;
  constexpr gpio_num_t kPowerPin = GPIO_NUM_3;
  if (seconds == 0 || BoardConfig::ACTIVE.input.power != 3 || BoardConfig::ACTIVE.input.powerActiveHigh) {
    LOG_ERR("PWR", "Invalid Metalio light-sleep request: seconds=%u", static_cast<unsigned>(seconds));
    return LightSleepWakeReason::Failed;
  }
  pinMode(kPowerPin, INPUT_PULLUP);
  if (digitalRead(kPowerPin) == LOW) {
    // Already down: hand the press to main.cpp's side-key judge (short =
    // leave Standby, hold = power off) instead of sleeping through it.
    return LightSleepWakeReason::PowerButtonHeld;
  }

  // Stock order (power_hw_light_sleep_once): drop every wake source
  // first, explicitly disarm BOOT, then arm only POWER + timer. A stale
  // source from an earlier path must not end or corrupt this slice.
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  gpio_wakeup_disable(GPIO_NUM_0);
  gpio_intr_disable(GPIO_NUM_0);
  gpio_set_intr_type(GPIO_NUM_0, GPIO_INTR_DISABLE);
  esp_err_t error = gpio_wakeup_enable(kPowerPin, GPIO_INTR_LOW_LEVEL);
  if (error == ESP_OK) error = esp_sleep_enable_gpio_wakeup();
  if (error == ESP_OK) error = esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(seconds) * 1000000ULL);
  esp_sleep_wakeup_cause_t cause = ESP_SLEEP_WAKEUP_UNDEFINED;
  bool powerLowAtWake = false;
  const unsigned long sleepStartMs = millis();
  if (error == ESP_OK) {
    error = esp_light_sleep_start();
    // Latch the key level before anything slow: a short press can be
    // over by the time logging runs (stock does the same).
    powerLowAtWake = digitalRead(kPowerPin) == LOW;
    cause = esp_sleep_get_wakeup_cause();
  }
  standby_diag::g_lsLastError = static_cast<int32_t>(error);
  standby_diag::g_lsLastCause = static_cast<int32_t>(cause);
  standby_diag::g_lsLastDurMs = static_cast<uint32_t>(millis() - sleepStartMs);

  // Cleanup every armed source whatever happened, so a later slice (or
  // deep sleep) never inherits a stale wake configuration.
  // v3.46: gpio_wakeup_disable() only clears the wakeup-enable bit; the
  // LOW_LEVEL interrupt type gpio_wakeup_enable() wrote stays behind
  // (the generic Xteink path below already clears it, this path did
  // not). With the GPIO ISR service installed (touch IRQ / EPD BUSY
  // attachInterrupt) and the sleep code leaving the pin's interrupt
  // enabled, a later press re-triggers the level interrupt endlessly:
  // the main loop starves (standby key dead) and holding/repeating the
  // press trips the idle task watchdog (reboot) -- the v3.43/v3.45
  // device symptom. Stock never sees it because iot_button is suspended
  // for standby and reconfigures the pin on resume; SamOS polls the pin
  // and never reconfigures it, so clear type + enable here explicitly.
  gpio_wakeup_disable(kPowerPin);
  gpio_intr_disable(kPowerPin);
  gpio_set_intr_type(kPowerPin, GPIO_INTR_DISABLE);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);

  if (error != ESP_OK) {
    LOG_ERR("PWR", "Metalio light sleep failed: %d", static_cast<int>(error));
    return LightSleepWakeReason::Failed;
  }
  switch (cause) {
    case ESP_SLEEP_WAKEUP_TIMER:
      return LightSleepWakeReason::Timer;
    case ESP_SLEEP_WAKEUP_GPIO:
      // Still down: main.cpp measures the rest of the press. Already
      // released: a completed short press, leave Standby.
      return powerLowAtWake ? LightSleepWakeReason::PowerButtonHeld : LightSleepWakeReason::PowerButton;
    default:
      LOG_ERR("PWR", "Unexpected Metalio light-sleep wake cause: %d", static_cast<int>(cause));
      return LightSleepWakeReason::Failed;
  }
}
#endif  // FREEINK_DEVICE_METALIO_EINK4
}  // namespace

void HalPowerManager::begin() {
#if FREEINK_DEVICE_READPICO
  // Board-owned shutdown path, installed once the board is up (HalGPIO::begin()
  // ran before this). Every other target leaves the hook unset and keeps the
  // existing esp_deep_sleep_start() behaviour byte-for-byte.
  freeink::PowerManager::setHostShutdownHook(&readPicoHostShutdown);
#endif
#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  if (!Waveshare397Power::begin()) LOG_ERR("PWR", "AXP2101 initialization failed");
#endif
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
  normalFreq = getCpuFrequencyMhz();
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::setPowerSaving(bool enabled) {
#if FREEINK_DEVICE_MURPHY_M4
  // Hardware validation found FT6336U touch unreliable after runtime CPU clock
  // changes. The main loop still uses its 50 ms idle delay on this target.
  (void)enabled;
  return;
#else
  if (normalFreq <= 0) {
    return;  // invalid state
  }
  // v3.48: while PM automatic light sleep owns the clock (WiFi
  // standby), manual frequency transitions would fight DFS. The
  // restore path in setWifiAutoLightSleep(false) clears the flag
  // before calling back here.
  if (autoLightSleep_) return;

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // WiFi active at full radio power (PS_NONE, the SamOS station
    // default): keep the CPU at normal frequency. In modem sleep
    // (v3.47 standby, WIFI_PS_MIN_MODEM) the radio only wakes for
    // DTIM beacons and the association is driver-maintained, so the
    // idle downclock is allowed -- that pairing is the WiFi standby.
    wifi_ps_type_t ps = WIFI_PS_NONE;
    if (esp_wifi_get_ps(&ps) != ESP_OK || ps == WIFI_PS_NONE) enabled = false;
  }
#if CONFIG_IDF_TARGET_ESP32C3 && FREEINK_CAP_BLE_HID_HOST
  // Manual 10 MHz downclocking bypasses the controller's IDF power locks.
  // Protect the entire host lifetime, including scans and reconnect attempts.
  if (BleHid.isRunning()) enabled = false;
#endif

  // Serialize the entire clock transition: Arduino's APB callbacks retain SPI
  // locks between BEFORE/AFTER, so concurrent frequency changes can deadlock.
  xSemaphoreTake(modeMutex, portMAX_DELAY);
  const bool targetLowPower = enabled && currentLockMode == None;
  if (isLowPower != targetLowPower) {
    const int targetFrequency = targetLowPower ? LOW_POWER_FREQ : normalFreq;
    if (setCpuFrequencyMhz(targetFrequency)) {
      isLowPower = targetLowPower;
      LOG_DBG("PWR", "CPU frequency now %u MHz", getCpuFrequencyMhz());
    } else {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", targetFrequency);
    }
  }

  xSemaphoreGive(modeMutex);
#endif
}

bool HalPowerManager::setWifiAutoLightSleep(const bool enabled) {
#if FREEINK_DEVICE_METALIO_EINK4 && CONFIG_PM_ENABLE
  constexpr gpio_num_t kPowerPin = GPIO_NUM_3;
  if (enabled == autoLightSleep_) return true;
  if (enabled) {
    if (BoardConfig::ACTIVE.input.power != 3 || BoardConfig::ACTIVE.input.powerActiveHigh) {
      LOG_ERR("PWR", "auto light sleep: unexpected power pin config");
      return false;
    }
    // Enter from the normal clock, like the manual light-sleep path:
    // PM DFS then owns 80-240 MHz and tickless idle gates the CPU
    // between task wakeups (main loop 50 ms, input/BT polls 10-20 ms)
    // and WiFi DTIM beacons. The station must already be in
    // WIFI_PS_MIN_MODEM (caller) or the WiFi driver holds a
    // NO_LIGHT_SLEEP lock and nothing sleeps.
    setPowerSaving(false);
    pinMode(kPowerPin, INPUT_PULLUP);
    esp_err_t error = gpio_wakeup_enable(kPowerPin, GPIO_INTR_LOW_LEVEL);
    if (error == ESP_OK) error = esp_sleep_enable_gpio_wakeup();
    if (error == ESP_OK) {
      const esp_pm_config_t cfg = {
          .max_freq_mhz = normalFreq,
          .min_freq_mhz = LOW_POWER_FREQ,
          .light_sleep_enable = true,
      };
      error = esp_pm_configure(&cfg);
    }
    if (error != ESP_OK) {
      LOG_ERR("PWR", "auto light sleep enable failed: %d", static_cast<int>(error));
      gpio_wakeup_disable(kPowerPin);
      gpio_intr_disable(kPowerPin);
      gpio_set_intr_type(kPowerPin, GPIO_INTR_DISABLE);
      esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
      return false;
    }
    autoLightSleep_ = true;
    LOG_INF("PWR", "auto light sleep on (PM DFS %d-%d MHz)", LOW_POWER_FREQ, normalFreq);
    return true;
  }
  // Restore: light sleep off first, then clear the GPIO wake state
  // exactly like the manual path (v3.46: a leftover LOW_LEVEL
  // interrupt type starves the main loop on the next press), then
  // hand the clock back to the manual policy at normal frequency.
  const esp_pm_config_t cfg = {
      .max_freq_mhz = normalFreq,
      .min_freq_mhz = normalFreq,
      .light_sleep_enable = false,
  };
  const esp_err_t error = esp_pm_configure(&cfg);
  gpio_wakeup_disable(kPowerPin);
  gpio_intr_disable(kPowerPin);
  gpio_set_intr_type(kPowerPin, GPIO_INTR_DISABLE);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  autoLightSleep_ = false;
  if (error != ESP_OK) {
    LOG_ERR("PWR", "auto light sleep disable failed: %d", static_cast<int>(error));
  }
  setPowerSaving(false);
  LOG_INF("PWR", "auto light sleep off");
  return error == ESP_OK;
#else
  (void)enabled;
  return false;
#endif
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio) const {
#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  Waveshare397Power::waitForPowerButtonRelease();
#endif
#if defined(ENABLE_SERIAL_LOG) && !FREEINK_DEVICE_METALIO_EINK4 && !FREEINK_DEVICE_READPICO
  // Tear down HWCDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw HWCDC reference; Serial is the MySerialImpl proxy
  // (which doesn't expose end()).
  //
  // Metalio and Read Pico are excluded because neither has a USB-powered GPIO
  // wake to protect: their "off" is a board-owned shutdown (M5PM1 / the CW32L010
  // PMU) that drops the rail, and tearing HWCDC down first would swallow the very
  // handoff diagnostics those boards need when the shutdown fails.
  logSerial.end();
#endif

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  if (gpio.isXteinkDevice()) {
    // Keep the existing GPIO13 deep-sleep shutdown behavior unchanged while
    // its exact X4 hardware role remains unverified (the SDK still handles wake).
    // Release any surviving pad hold first: hold_en survives deep sleep via
    // the SDK's deepSleep() (esp_sleep_config_gpio_isolate +
    // gpio_deep_sleep_hold_en), and a held pad silently ignores the drive.
    gpio_hold_dis(XTEINK_C3_GPIO13);
    gpio_set_direction(XTEINK_C3_GPIO13, GPIO_MODE_OUTPUT);
    gpio_set_level(XTEINK_C3_GPIO13, 0);
    gpio_hold_en(XTEINK_C3_GPIO13);
  }
#endif

  // Hold every configured power-latch pin HIGH through deep sleep. These are
  // keep-alive enables (the X4 Pro's master peripheral rail on GPIO1, the
  // Sticky's PWR_HOLD/PWR_LOCK): deepSleep() isolates all pads
  // (esp_sleep_config_gpio_isolate), so a latch without an armed hold loses its
  // output driver and floats — on the X4 Pro the latch drops as soon as
  // external power leaves (serial/pogo adapter unplugged), and the next power-
  // button press cold-boots instead of fast-waking. holdPowerRails() asserted
  // the latches at boot but arms no sleep hold; arm it here instead. Skips
  // XTEINK_C3_GPIO13: it IS power.latch0 on the C3 Xteink boards, where the
  // block above drives it LOW on purpose (battery power-off).
  for (const int8_t pin : {BoardConfig::ACTIVE.power.latch0, BoardConfig::ACTIVE.power.latch1}) {
    if (pin < 0 || static_cast<gpio_num_t>(pin) == XTEINK_C3_GPIO13) continue;
    const auto g = static_cast<gpio_num_t>(pin);
    // Release any surviving pad hold first: a held pad silently ignores the
    // drive below (same trap as the GPIO13 block above).
    gpio_hold_dis(g);
    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);
    gpio_hold_en(g);
  }

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  gpio.prepareForDeepSleep();
#if FREEINK_DEVICE_METALIO_EINK4
  // Keep USB diagnostics available if external power prevents the hardware cut.
  freeink::metalio::shutdown();
#else
  freeink::PowerManager::powerDownRailsForSleep();

#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  if (Waveshare397Power::shutdown()) {
    delay(500);  // Battery power normally disappears before this returns.
  } else {
    LOG_ERR("PWR", "AXP2101 shutdown failed; falling back to ESP deep sleep");
  }
  // A failed PMIC shutdown still needs a usable wake source. GPIO5 is the
  // confirm key at runtime; it is also the fallback when USB keeps the MCU on.
  constexpr int8_t FALLBACK_WAKE_PIN = 5;
  pinMode(FALLBACK_WAKE_PIN, INPUT_PULLUP);
  while (digitalRead(FALLBACK_WAKE_PIN) == LOW) delay(50);
  freeink::PowerManager::armWakeOnPins(1ULL << FALLBACK_WAKE_PIN, true);
  freeink::PowerManager::deepSleep();
#elif FREEINK_DEVICE_PAPERMONO
  // Its power button is behind the M5PM1 PMIC rather than an ESP GPIO, so
  // normal GPIO deep sleep would have no wake source. Ask the PMIC to shut the
  // device down; a button click then restarts it through a cold boot.
  if (freeink::m5pm1::requestShutdown()) {
    delay(1000);  // allow the PMIC firmware time to drop power
  }
#endif

#if !FREEINK_DEVICE_WAVESHARE_EPAPER_397
  // Waits for the power button to be physically released (so holding it doesn't
  // immediately wake the device again), then arms the wake source and sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
#endif
#endif
}

void HalPowerManager::beginStandbyKeyWatch() {
#if FREEINK_DEVICE_READPICO
  g_standbyKeyBoundary = 0;
#endif
}

void HalPowerManager::setSideKeyBusy(const bool busy) {
#if FREEINK_DEVICE_READPICO
  g_sideKeyBusy.store(busy, std::memory_order_relaxed);
#else
  (void)busy;
#endif
}

bool HalPowerManager::sideKeyBusy() {
#if FREEINK_DEVICE_READPICO
  return g_sideKeyBusy.load(std::memory_order_relaxed);
#else
  return false;
#endif
}

bool HalPowerManager::canStandbyLightSleep(const HalGPIO& gpio) const {
#if FREEINK_DEVICE_READPICO
  // The power key is PMU-owned and has no GPIO, so the generic
  // powerPin/retention test below can never pass here. What this board has is a
  // LEVEL wake on the FCA9555 INT# (GPIO41) plus the sleep timer, and the
  // expander must have come up for that line to mean anything: without it the
  // INT# net is just a floating input and a wake could never be attributed.
  (void)gpio;
  // Not while main.cpp is still judging a side-key press: sleeping then left the
  // answer (leave Standby) waiting for the next wake.
  return BoardReadPico::ready() && !g_sideKeyBusy.load(std::memory_order_relaxed);
#elif FREEINK_DEVICE_METALIO_EINK4
  // v3.45: light sleep alone, reintroduced after v3.44 keys were
  // device-verified (2026-12-25: standby/power on, long-press off,
  // repeated presses no reboot). v3.43 broke those keys with two
  // unverified mechanisms at once (light sleep + deep-sleep shutdown
  // fallback with pad holds); which one did it is still undecided, so
  // this build adds back ONLY light sleep: shutdown stays the v3.44
  // POWER_PULSE, no pad hold is armed anywhere, and manual light
  // sleep is allowed only with WiFi fully off: IDF does not maintain
  // a WiFi association across manual esp_light_sleep_start() (that
  // needs modem sleep + automatic light sleep, and CONFIG_PM_ENABLE
  // is not compiled into the Arduino libs). v3.47 therefore keeps a
  // connected station in WIFI_PS_MIN_MODEM with the CPU idle-
  // downclocked instead of light-sleeping under it (StandbyActivity).
  // Wake count/reason are drawn on the standby screen for photos.
  (void)gpio;
  return WiFi.getMode() == WIFI_MODE_NULL;
#else
  return gpio.isXteinkDevice() && BoardConfig::ACTIVE.input.power >= 0 && standbyRetention().pin >= 0;
#endif
}

HalPowerManager::LightSleepWakeReason HalPowerManager::lightSleepFor(const uint32_t seconds) const {
#if FREEINK_DEVICE_READPICO
  // Read Pico: no GPIO power key, no standby retention rail. The wake set is the
  // FCA9555 INT# (GPIO41) on the LOW level plus the timer, wired through the new
  // freeink::PowerManager light-sleep primitives. GPIO41 is NOT RTC-capable on
  // the S3, so it can only ever be a light-sleep source — never an ext1/deep-sleep
  // one (read-pico.md B9) — and the CST836U INT# (GPIO43) is deliberately NOT
  // armed: the reference firmware wakes on GPIO41 only, so a touch cannot wake
  // this board from light sleep. GPIO43 could technically be a light-sleep source
  // but nothing verifies that the CST836U holds INT# quiet while unread; leaving
  // it unarmed matches the verified behaviour instead of guessing.
  return lightSleepReadPico(seconds);
#elif FREEINK_DEVICE_METALIO_EINK4
  return lightSleepMetalio(seconds);
#else
  const int8_t powerPin = BoardConfig::ACTIVE.input.power;
  const StandbyRetention retention = standbyRetention();
  if (seconds == 0 || powerPin < 0 || retention.pin < 0) {
    LOG_ERR("PWR", "Invalid light-sleep request: seconds=%u powerPin=%d retentionPin=%d",
            static_cast<unsigned>(seconds), powerPin, retention.pin);
    return LightSleepWakeReason::Failed;
  }

  const bool activeHigh = BoardConfig::ACTIVE.input.powerActiveHigh;
  pinMode(powerPin, activeHigh ? INPUT_PULLDOWN : INPUT_PULLUP);
  if (digitalRead(powerPin) == (activeHigh ? HIGH : LOW)) {
    freeink::PowerManager::waitForPowerButtonRelease();
    return LightSleepWakeReason::PowerButton;
  }

  const gpio_num_t retentionPin = static_cast<gpio_num_t>(retention.pin);
  const auto cleanupLightSleep = [&] {
    esp_err_t cleanupError = gpio_wakeup_disable(static_cast<gpio_num_t>(powerPin));
    const auto keepFirstError = [&](const esp_err_t current) {
      if (cleanupError == ESP_OK && current != ESP_OK) cleanupError = current;
    };
    keepFirstError(gpio_set_intr_type(static_cast<gpio_num_t>(powerPin), GPIO_INTR_DISABLE));
    keepFirstError(esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO));
    keepFirstError(esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER));
    keepFirstError(gpio_sleep_sel_en(retentionPin));
    return cleanupError;
  };

  // ESP32-C3 isolates ordinary GPIOs in light sleep. Keep the X3 SD rail or
  // X4 battery latch actively driven instead of allowing GPIO13 to float.
  esp_err_t error = gpio_set_level(retentionPin, retention.activeLevel);
  if (error == ESP_OK) error = gpio_set_direction(retentionPin, GPIO_MODE_OUTPUT);
  if (error == ESP_OK) error = gpio_sleep_sel_dis(retentionPin);
  if (error == ESP_OK)
    error =
        gpio_wakeup_enable(static_cast<gpio_num_t>(powerPin), activeHigh ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
  if (error == ESP_OK) error = esp_sleep_enable_gpio_wakeup();
  if (error == ESP_OK) error = esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(seconds) * 1000000ULL);
  if (error != ESP_OK) {
    const esp_err_t cleanupError = cleanupLightSleep();
    LOG_ERR("PWR", "Failed to configure light sleep: %d", static_cast<int>(error));
    if (cleanupError != ESP_OK) LOG_ERR("PWR", "Failed to clean up light sleep: %d", static_cast<int>(cleanupError));
    return LightSleepWakeReason::Failed;
  }

  error = esp_light_sleep_start();
  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  const esp_err_t cleanupError = cleanupLightSleep();
  if (cause == ESP_SLEEP_WAKEUP_GPIO) freeink::PowerManager::waitForPowerButtonRelease();
  if (error != ESP_OK) {
    LOG_ERR("PWR", "Light sleep failed: %d", static_cast<int>(error));
    return LightSleepWakeReason::Failed;
  }
  if (cleanupError != ESP_OK) {
    LOG_ERR("PWR", "Failed to clean up light sleep: %d", static_cast<int>(cleanupError));
    return LightSleepWakeReason::Failed;
  }

  switch (cause) {
    case ESP_SLEEP_WAKEUP_TIMER:
      return LightSleepWakeReason::Timer;
    case ESP_SLEEP_WAKEUP_GPIO:
      return LightSleepWakeReason::PowerButton;
    default:
      LOG_ERR("PWR", "Unexpected light-sleep wake cause: %d", static_cast<int>(cause));
      return LightSleepWakeReason::Failed;
  }
#endif  // FREEINK_DEVICE_READPICO
}

uint16_t HalPowerManager::getBatteryPercentage() const {
#if FREEINK_DEVICE_WAVESHARE_EPAPER_397
  const unsigned long now = millis();
  if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) return _batteryCachedPercent;
  _batteryLastPollMs = now;
  uint16_t percent = 0;
  if (Waveshare397Power::readBatteryPercentage(percent)) _batteryCachedPercent = percent;
  return _batteryCachedPercent;
#endif

  static const BatteryMonitor battery;
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

#if FREEINK_DEVICE_METALIO_EINK4
    // v3.4: stock Metalio display policy, ported from
    // CloudZao/Metalio-E-INK4 main/boards/common/power/bq27220_gauge.cc
    // (docs/battery-soc-and-charge.md). The user found the stock reading
    // the steadiest/most accurate; SamOS's gauge-SOC + voltage-clamp +
    // EMA stack (v2.3-v3.3) kept sticking or swinging. Stock policy:
    //  - Ignore the BQ27220 SOC register (uncalibrated); SOC is purely
    //    voltage-linear: 3.30 V -> 0%, 4.33 V -> 100% (charger VREG is
    //    higher; 4.33 is the rested full voltage).
    //  - 60-point moving average of raw SOC -> target. Stock polls ~1 Hz
    //    (60 s window); SamOS polls are render-driven at 1.5 s, so the
    //    window spans ~90 s of active use -- slightly smoother, same idea.
    //  - Displayed value steps at most 1% per 30 s, monotonic by charge
    //    direction: charging (current > +5 mA) only up, otherwise only
    //    down. Direction change (plug/unplug) restarts the step timer.
    //  - 100% needs mv >= 4330 sustained 30 s (target capped at 99 until
    //    then); once displayed, 100% holds until mv < 4280 (hysteresis).
    //  - Charging flag for the bolt: current > +5 mA and level < 100.
    // Deviation for render-driven polls: after >= 2 min without a poll
    // (standby/idle) the filter re-primes and the display re-anchors to
    // the current target, like stock's first sample -- otherwise a long
    // sleep would leave the display stepping 1%/30 s from a stale value
    // for many minutes (the old "stuck percentage" complaint).
    {
      const unsigned long elapsedMs = _batteryLastPollMs == 0 ? BATTERY_POLL_MS : now - _batteryLastPollMs;
      _batteryLastPollMs = now;
      const uint16_t mv = battery.readMillivolts();
      uint16_t gaugePct = 0;
      const bool gaugeKnown = battery.readPercentageChecked(gaugePct);
      if (mv < 3000 || mv > 4450) {
        _batteryLastPollMs = now - BATTERY_POLL_MS / 2;  // retry soon
        if (_batteryDisplayedSoc < 0 && gaugeKnown) _batteryCachedPercent = gaugePct > 100 ? 100 : gaugePct;
        return _batteryCachedPercent;
      }
      int16_t currentMa = 0;
      battery.readCurrentMa(currentMa);  // failure reads as 0 mA, like stock
      const float rawPct = mv >= 4330 ? 100.0f : mv <= 3300 ? 0.0f : (mv - 3300) * 100.0f / (4330 - 3300);
      if (!_batteryFilterPrimed || elapsedMs >= 120000) {
        for (float& slot : _batteryFilterBuf) slot = rawPct;
        _batteryFilterSum = rawPct * 60.0f;
        _batteryFilterIdx = 0;
        _batteryFilterPrimed = true;
        if (elapsedMs >= 120000) {
          _batteryDisplayedSoc = -1;  // re-anchor below
          _batteryFullAboveSinceMs = 0;
        }
      } else {
        _batteryFilterSum -= _batteryFilterBuf[_batteryFilterIdx];
        _batteryFilterBuf[_batteryFilterIdx] = rawPct;
        _batteryFilterSum += rawPct;
        _batteryFilterIdx = static_cast<uint8_t>((_batteryFilterIdx + 1) % 60);
      }
      int target = static_cast<int>(_batteryFilterSum / 60.0f + 0.5f);
      if (target < 0) target = 0;
      if (target > 100) target = 100;
      bool fullOk = false;
      if (mv >= 4330) {
        if (_batteryFullAboveSinceMs == 0) _batteryFullAboveSinceMs = now;
        fullOk = now - _batteryFullAboveSinceMs >= 30000;
      } else {
        _batteryFullAboveSinceMs = 0;
      }
      if (target >= 100 && !fullOk) target = 99;
      if (_batteryDisplayedSoc >= 100 && mv >= 4280) target = 100;
      const bool rawCharging = currentMa > 5;
      const int chargeDir = rawCharging ? 1 : (currentMa < -5 ? -1 : 0);
      if (_batteryDisplayedSoc >= 0 && chargeDir != _batteryLastChargeDir) {
        _batteryLastStepMs = now;  // plug/unplug: restart step timer
      }
      _batteryLastChargeDir = chargeDir;
      if (_batteryDisplayedSoc < 0) {
        _batteryDisplayedSoc = target;
        _batteryLastStepMs = now;
      } else if (now - _batteryLastStepMs >= 30000) {
        if (rawCharging && target > _batteryDisplayedSoc) {
          ++_batteryDisplayedSoc;
          _batteryLastStepMs = now;
        } else if (!rawCharging && target < _batteryDisplayedSoc) {
          --_batteryDisplayedSoc;
          _batteryLastStepMs = now;
        }
      }
      if (fullOk && target >= 100 && _batteryDisplayedSoc >= 99) _batteryDisplayedSoc = 100;
      _batteryCachedPercent = _batteryDisplayedSoc;
      _batteryHasReading = true;
      _batteryChargingForDisplay = rawCharging && _batteryDisplayedSoc < 100;
      if (_batteryLastLogMs == 0 || now - _batteryLastLogMs >= 60000) {
        _batteryLastLogMs = now;
        LOG_INF("BAT", "stock mv=%u ma=%d gaugeSoc=%u target=%d display=%d charging=%d", mv,
                static_cast<int>(currentMa), gaugeKnown ? gaugePct : 0, target, _batteryDisplayedSoc,
                _batteryChargingForDisplay ? 1 : 0);
      }
      return _batteryCachedPercent;
    }
#endif
    const unsigned long elapsedMs = _batteryLastPollMs == 0 ? BATTERY_POLL_MS : now - _batteryLastPollMs;
    _batteryLastPollMs = now;
    uint16_t percent = 0;
    if (!battery.readPercentageChecked(percent)) {
      _batteryLastPollMs = now - BATTERY_POLL_MS / 2;  // retry soon, don't freeze silently
      return _batteryCachedPercent;
    }
    // Battery estimate (v3.1). History: raw BQ27220 CEDV SoC cliffed to
    // single digits on device (v2.1, uncalibrated profile), the v2.3
    // (gauge+voltage)/2 blend then capped/floored the display halfway
    // between two disagreeing estimates, and v3.0's "mv >= 4180 => 100%"
    // pinned the display at 100% long after unplugging: this board
    // charges to VREG=4350 mV (HalGPIO charger policy), so a full pack
    // sits above 4.18 V for roughly the top sixth of its discharge.
    // Voltage alone must therefore never assert 100% while discharging.
    //
    // Estimator: gauge SoC is primary; pack voltage is a sanity bound.
    //  - Clamp gauge to voltPct +-12: a stuck/cliffed gauge is dragged
    //    along as voltage moves, so no value can freeze, while normal
    //    load sag / charge rise stays inside the band.
    //  - Top end (mv >= 4100): take max(gauge, voltPct) so a gauge that
    //    tops out below 100 cannot cap a full pack; the curve top sits
    //    at the charge voltage, so after unplugging voltPct -- and the
    //    display -- decays with the pack instead of pinning at 100.
    //  - 100% is asserted only on external power: at/near VREG, or
    //    plugged with charging terminated (gauge current <= 0) at high
    //    voltage sustained 2 min (covers a charger that terminates
    //    below VREG, e.g. hardware defaults when CX25601N is absent).
    const uint16_t gaugePct = percent;
    uint16_t mv = battery.readMillivolts();
    // v3.3: median of the last 3 pack-voltage samples. Polls are
    // render-driven, so they land exactly when the panel/Wi-Fi/audio
    // load sags the pack by tens of mV; at ~7 mV per percent mid-curve
    // a single sagging sample swung voltPct (and, at the clamp band
    // edge, the estimate) by several points -- the display went up
    // and down instead of slowly down. The median rejects one-sample
    // sag/recovery spikes while following real movement within ~5 s.
    if (mv >= 3000 && mv <= 4450) {
      _batteryMvRing[_batteryMvRingNext] = mv;
      _batteryMvRingNext = static_cast<uint8_t>((_batteryMvRingNext + 1) % 3);
      if (_batteryMvRingCount < 3) ++_batteryMvRingCount;
      if (_batteryMvRingCount == 3) {
        const uint16_t a = _batteryMvRing[0];
        const uint16_t b = _batteryMvRing[1];
        const uint16_t c = _batteryMvRing[2];
        mv = a < b ? (b < c ? b : (a < c ? c : a)) : (a < c ? a : (b < c ? c : b));
      }
    }
    int voltPctLog = -1;
    int pluggedLog = -1;
    int chargingLog = -1;
    if (mv >= 3000 && mv <= 4450) {
#if FREEINK_DEVICE_METALIO_EINK4
      // 4.35 V charge-voltage cell (matches the VREG policy above; the
      // old 4.20 V curve read 90% at 4.10 V and 100% at 4.20 V, far too
      // high for this pack and a direct cause of the stuck-at-100).
      static constexpr struct {
        uint16_t mv;
        uint8_t pct;
      } kCurve[] = {{3400, 0},  {3550, 5},  {3620, 10}, {3680, 20}, {3740, 30}, {3790, 40}, {3850, 50},
                    {3920, 60}, {3990, 70}, {4070, 80}, {4150, 88}, {4220, 94}, {4290, 98}, {4340, 100}};
      constexpr uint16_t kFullMv = 4330;        // plugged, at VREG: full
      constexpr uint16_t kTerminatedMv = 4150;  // plugged + terminated: full
#else
      static constexpr struct {
        uint16_t mv;
        uint8_t pct;
      } kCurve[] = {{3300, 0}, {3500, 5},  {3600, 10}, {3660, 20}, {3700, 30}, {3740, 40},
                    {3790, 50}, {3850, 60}, {3920, 70}, {4000, 80}, {4100, 90}, {4200, 100}};
      constexpr uint16_t kFullMv = 4180;
      constexpr uint16_t kTerminatedMv = 4100;
#endif
      int voltPct = 100;
      if (mv <= kCurve[0].mv) {
        voltPct = 0;
      } else {
        for (size_t i = 1; i < sizeof(kCurve) / sizeof(kCurve[0]); ++i) {
          if (mv <= kCurve[i].mv) {
            const int span = kCurve[i].mv - kCurve[i - 1].mv;
            voltPct = kCurve[i - 1].pct + (kCurve[i].pct - kCurve[i - 1].pct) * (mv - kCurve[i - 1].mv) / span;
            break;
          }
        }
      }
      voltPctLog = voltPct;
      const int gauge = gaugePct;
      // v3.3: always the clamped gauge, never a source switch. The old
      // gross-disagreement branch (diff > 30 -> estimate = voltPct)
      // jumped the estimate by ~18 points the moment load sag pushed
      // the difference across 30, then back on recovery. The +-12
      // clamp already drags a cliffed/stuck gauge to within 12 of
      // voltage, continuously.
      int estimate = gauge;
      if (estimate > voltPct + 12) estimate = voltPct + 12;
      if (estimate < voltPct - 12) estimate = voltPct - 12;
      if (mv >= 4100 && voltPct > estimate) estimate = voltPct;
      // External-power checks cost I2C reads; only the full-charge rule
      // needs them, and only near the top of charge.
      bool full = false;
      if (mv >= kTerminatedMv) {
        const bool plugged = gpio.isUsbConnected();
        const bool charging = battery.isCharging();
        pluggedLog = plugged ? 1 : 0;
        chargingLog = charging ? 1 : 0;
        if (plugged && mv >= kFullMv) {
          full = true;
        } else if (plugged && !charging) {
          if (_batteryFullSinceMs == 0) _batteryFullSinceMs = now;
          full = now - _batteryFullSinceMs >= 120000;
        } else {
          _batteryFullSinceMs = 0;
        }
      } else {
        _batteryFullSinceMs = 0;
      }
      if (full) estimate = 100;
      if (estimate < 0) estimate = 0;
      if (estimate > 100) estimate = 100;
      percent = static_cast<uint16_t>(estimate);
    } else {
      // No usable voltage (gauge mV read failed): gauge SoC alone, and
      // the full-charge latch must not survive on stale evidence.
      _batteryFullSinceMs = 0;
    }
    if (percent > 100) percent = 100;
    // EMA + display rate limit. No charge-direction clamp: net gauge
    // current can be <=0 while plugged in, which permanently blocked
    // any rise (stuck at 56%).
    if (!_batteryHasReading || _batteryEmaX10 < 0 || elapsedMs >= 600000) {
      // First reading, or first poll after >=10 min without one (standby /
      // sleep / long reader idle: polls are render-driven). Snap to the
      // current estimate instead of slewing from a stale value for many
      // redraws -- that stale slew read as a frozen percentage.
      _batteryHasReading = true;
      _batteryEmaX10 = percent * 10;
      _batteryCachedPercent = percent;
      _batteryLastDisplayChangeMs = now;
    } else {
      // v3.3 stronger smoothing (display went up and down with load):
      // EMA alpha 1/12 per 1.5 s poll (was 1/8), elapsed-time scaling
      // capped at 2 steps (was 5: one poll after a minute idle moved
      // the EMA halfway to a sagging estimate and the display up to
      // 5 points at once), and the displayed value moves at most
      // 1 point per 15 s, and only once the EMA target is at least
      // 2 points away (deadband; 0/100 exempt so full/empty still
      // show). Host simulation: a +-6-point estimate oscillation
      // with a 12 s period (load sag/recovery) no longer moves the
      // settled display, while a steady decline stays monotonic and
      // a persistent step is followed at 1 point per 15 s. Real
      // drain/charge is far slower than 4 points/min, so the display
      // still falls (or rises) steadily and cannot freeze.
      int steps = static_cast<int>(elapsedMs / BATTERY_POLL_MS);
      if (steps < 1) steps = 1;
      if (steps > 2) steps = 2;
      for (int i = 0; i < steps; ++i) {
        const int diff = percent * 10 - _batteryEmaX10;
        _batteryEmaX10 += (diff >= 0 ? diff + 6 : diff - 6) / 12;
      }
      const int target = (_batteryEmaX10 + 5) / 10;
      const int gap = target - _batteryCachedPercent;
      if ((gap >= 2 || gap <= -2 || target == 0 || target == 100) && gap != 0 &&
          now - _batteryLastDisplayChangeMs >= 15000) {
        _batteryCachedPercent += gap > 0 ? 1 : -1;
        _batteryLastDisplayChangeMs = now;
      }
    }
    if (_batteryCachedPercent > 100) _batteryCachedPercent = 100;
    // Throttled diagnostic: every past battery bug was argued without
    // the raw inputs. plugged/charging are -1 when not sampled (only
    // read near full, see above).
    if (_batteryLastLogMs == 0 || now - _batteryLastLogMs >= 60000) {
      _batteryLastLogMs = now;
      LOG_INF("BAT", "gauge=%u%% mv=%u voltPct=%d est=%u display=%d plugged=%d charging=%d", gaugePct, mv,
              voltPctLog, percent, _batteryCachedPercent, pluggedLog, chargingLog);
    }
    return _batteryCachedPercent;
  }

  // smooth the battery %.
  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = 10 * battery.readPercentage();
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + battery.readPercentage() * 10) / 10;
  }
  return _batteryCachedPercent / 10;
}

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}
