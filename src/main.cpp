#include <Arduino.h>
#include <BoardConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalOtaSlot.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SPI.h>
#include <TrustedTime.h>
#include <VectorFontSupport.h>
#include <WiFi.h>
#include <XteinkDetect.h>
#if FREEINK_CAP_TOUCH
#include <esp_sntp.h>
#endif
#include <builtinFonts/all.h>

#include <cstring>

#include "AchievementsStore.h"
#include "BleInput.h"
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#ifndef SAMOS_PRODUCT
#include "KOReaderCredentialStore.h"
#endif
#include "MappedInputManager.h"
#include "NetworkStartup.h"
#include "OpdsServerStore.h"
#include "ReadingStatsStore.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "WifiCredentialStore.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#ifdef ENABLE_CHINESE_VERSION
#include "activities/settings/FontDownloadActivity.h"
#include "activities/settings/TextSettingsActivity.h"
#include "activities/util/ConfirmationActivity.h"
#endif
#include "activities/settings/LanguageSelectActivity.h"
#ifndef SAMOS_PRODUCT
#include "activities/settings/SdFirmwareUpdateActivity.h"
#endif
#include "components/UITheme.h"
#include "fontIds.h"
#include "platform/UsbSerialJtagHandoff.h"
#include "util/ButtonNavigator.h"
#include "util/PluginEvents.h"
#include "util/ScreenshotUtil.h"
#include "util/Timezones.h"
#include "util/UserGuide.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "util/SamStorageLayout.h"
#endif
#ifdef SAMOS_PRODUCT
#include "sam/SamAudio.h"
#include "sam/SamBtAudio.h"
#include "sam/SamUiFont.h"
#endif

#if CROSSPOINT_VECTOR_FONTS
// Rendering (incl. FreeType TTF rasterization) runs on the Arduino loop task.
// The default 8 KB stack overflows inside FreeType's FT_Open_Face / variable-font
// parsing. This runtime override applies even with the prebuilt (dio_opi) core,
// where CONFIG_ARDUINO_LOOP_STACK_SIZE from sdkconfig is baked in and ignored.
// Vector-font boards only: without TTF the stock loop stack has always sufficed,
// and non-PSRAM boards need the 16KB back in DRAM.
SET_LOOP_TASK_STACK_SIZE(24 * 1024)
#endif

#if CROSSPOINT_CAP_SOUND_FEEDBACK
#include <SoundFeedback.h>
#endif

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts(), renderer.getTtfFonts());
static unsigned long allowSleepAt = 0;
constexpr unsigned long READING_STATS_CHECKPOINT_IDLE_MS = 15UL * 1000UL;
static unsigned long lastX4ProPowerClickAt = 0;

namespace {
constexpr unsigned long X4PRO_POWER_DOUBLE_CLICK_MS = 500;
#ifdef SAMOS_LEGACY_PRODUCT
// Side key held this long powers off; anything shorter toggles Standby.
constexpr unsigned long SAM_POWER_OFF_HOLD_MS = 2000;
constexpr bool kSamPowerModel = true;
#else
constexpr bool kSamPowerModel = false;
#endif
constexpr unsigned long X4PRO_POWER_CLICK_MAX_HOLD_MS = 300;
#if CROSSPOINT_CAP_SOUND_FEEDBACK
static_assert(CrossPointSettings::SOUND_FEEDBACK_OFF == static_cast<uint8_t>(SoundFeedback::Level::Off));
static_assert(CrossPointSettings::SOUND_FEEDBACK_LOW == static_cast<uint8_t>(SoundFeedback::Level::Low));
static_assert(CrossPointSettings::SOUND_FEEDBACK_MEDIUM == static_cast<uint8_t>(SoundFeedback::Level::Medium));
static_assert(CrossPointSettings::SOUND_FEEDBACK_HIGH == static_cast<uint8_t>(SoundFeedback::Level::High));
static_assert(HalGPIO::BTN_BACK == SoundFeedback::BUTTON_BACK &&
              HalGPIO::BTN_CONFIRM == SoundFeedback::BUTTON_CONFIRM &&
              HalGPIO::BTN_LEFT == SoundFeedback::BUTTON_LEFT && HalGPIO::BTN_RIGHT == SoundFeedback::BUTTON_RIGHT &&
              HalGPIO::BTN_UP == SoundFeedback::BUTTON_UP && HalGPIO::BTN_DOWN == SoundFeedback::BUTTON_DOWN &&
              HalGPIO::BTN_POWER == SoundFeedback::BUTTON_POWER);
#endif

void updateBluetoothLifecycle() {
#if FREEINK_CAP_BLE_HID_HOST
  static unsigned long nextStartAttemptAt = 0;
  const auto wanted = [] {
    return SETTINGS.bluetoothEnabled && activityManager.keepsBluetoothAlive() &&
           !activityManager.requiresExclusiveStorageLoop() && WiFi.getMode() == WIFI_MODE_NULL;
  };
  if (!wanted()) {
    bleinput::stop();
    return;
  }
  // Preparation blocks new starts; C3 and PSRAM readers keep existing links
  // through chapter construction and book indexing.
  if (bleinput::isRunning() || activityManager.deferBluetoothStart() || millis() < nextStartAttemptAt) return;
  // Non-reader pages that keep an existing link alive own their explicit start
  // attempts; only readers use the automatic reader-memory gate and retry loop.
  if (!activityManager.isReaderActivity()) return;
  RenderLock lock(RenderLock::Mode::Try);
  if (!lock.ownsLock()) return;
  // Rendering may have started a chapter build while we were acquiring the lock.
  if (!wanted() || activityManager.deferBluetoothStart() || !activityManager.isReaderActivity() ||
      bleinput::isRunning())
    return;
  const auto result = bleinput::ensureStarted(renderer, bleinput::StartContext::Reader);
  if (result == bleinput::StartResult::LowMemory || result == bleinput::StartResult::Failed) {
    nextStartAttemptAt = millis() + 2000;
  }
#endif
}
}  // namespace

// A wake hold must never become an in-app power-button action.  Boot may continue
// while the button is held; swallow the one release that ends that wake gesture.
static bool wakePowerReleasePending = false;

// Fonts
// All legacy built-in reader IDs share one 12pt offline fallback. Complete
// families, other sizes, and style variants come from SD .cpfont files.
#include <StandbyDiag.h>
#ifdef CROSSMUX_UI_PROFILE_HIGH_DPI
#include <builtinFonts/notosans_12_regular.h>
#include <builtinFonts/notosans_cjk_14.h>
#include <builtinFonts/notosans_cjk_16.h>
#endif
#ifdef SAMOS_PRODUCT
// SamOS CJK subsets: Simplified common + GB2312 L1 + Big5 L1 common + ZH_TW
// UI chars + Bopomofo, Noto Sans TC shapes with SC fallback for
// Simplified-only codepoints (lib/EpdFont/scripts/samos_chars.txt).
#include <builtinFonts/iansui_10_samosui.h>
#include <builtinFonts/iansui_12_samosui.h>
#include <builtinFonts/iansui_8_samosui.h>
#include <builtinFonts/notosans_cjk_10_samos.h>
#include <builtinFonts/notosans_cjk_12_samos.h>
#include <builtinFonts/notosans_cjk_16_samos.h>
#include <builtinFonts/notosans_cjk_8_samos.h>
#include <builtinFonts/huninn_10_samosui.h>
#include <builtinFonts/huninn_12_samosui.h>
#include <builtinFonts/huninn_14_samosui.h>
#include <builtinFonts/huninn_8_samosui.h>
#include <builtinFonts/iansui_14_samosui.h>
#include <builtinFonts/notosans_cjk_14_samosui.h>
#include <ZhConvert.h>
static const EpdFontData& cjk12Data = notosans_cjk_12_samos;
#elif defined(SAMOS_LEGACY_PRODUCT) && defined(CROSSMUX_UI_PROFILE_HIGH_DPI)
// The product's only built-in CJK reading/UI size adds GB2312 level 1 (titles,
// author names); the shared 8/10/12pt set stays as is for other targets.
#include <builtinFonts/notosans_cjk_12_samos_legacy.h>
static const EpdFontData& cjk12Data = notosans_cjk_12_samos_legacy;
#else
static const EpdFontData& cjk12Data = notosans_cjk_12;
#endif
EpdFont offlineReaderFont(&cjk12Data);
EpdFontFamily offlineReaderFontFamily(&offlineReaderFont);

// Large UI text keeps the upstream face; INX restores its historical fallback
// through the theme reload hook; Ubuntu UI families are shared by all themes.
extern EpdFont ui18RegularFont;
extern EpdFont ui18BoldFont;
EpdFontFamily ui18FontFamily(&ui18RegularFont, &ui18BoldFont);

extern EpdFontFamily control18FontFamily;

// International UI fonts remain primary; CJK subsets are selected only when
// the primary is missing a Han glyph.
#ifdef CROSSMUX_UI_PROFILE_HIGH_DPI
EpdFont smallFont(&notosans_12_regular);
#else
EpdFont smallFont(&notosans_8_regular);
#endif
EpdFontFamily smallFontFamily(&smallFont);

extern EpdFont ui10RegularFont;
extern EpdFont ui10BoldFont;
EpdFontFamily ui10FontFamily(&ui10RegularFont, &ui10BoldFont);

extern EpdFont ui12RegularFont;
extern EpdFont ui12BoldFont;
EpdFontFamily ui12FontFamily(&ui12RegularFont, &ui12BoldFont);

#ifdef CROSSMUX_UI_PROFILE_HIGH_DPI
EpdFontFamily cjk8FontFamily(&offlineReaderFont);
EpdFont cjk14Font(&notosans_cjk_14);
EpdFont cjk16Font(&notosans_cjk_16);
EpdFontFamily cjk10FontFamily(&cjk14Font);
EpdFontFamily ui14FallbackFamily(&cjk14Font);
EpdFontFamily ui16FallbackFamily(&cjk16Font);
static EpdFont rtlRegularFont(&ubuntu_12_regular);
static EpdFont rtlBoldFont(&ubuntu_12_bold);
static EpdFontFamily rtlFontFamily(&rtlRegularFont, &rtlBoldFont);
static constexpr int kRtlFontId = 0x52544C0C;
#elif defined(SAMOS_PRODUCT)
EpdFont cjk8Font(&notosans_cjk_8_samos);
EpdFont cjk10Font(&notosans_cjk_10_samos);
EpdFontFamily cjk8FontFamily(&cjk8Font);
EpdFontFamily cjk10FontFamily(&cjk10Font);
// Alternate system UI faces (Settings -> Display -> 系統字型): UI subsets,
// default face above is their missing-glyph backup (sam::applyUiFont).
EpdFont samHuninn8Font(&huninn_8_samosui);
EpdFont samHuninn10Font(&huninn_10_samosui);
EpdFont samHuninn12Font(&huninn_12_samosui);
EpdFontFamily samHuninn8FontFamily(&samHuninn8Font);
EpdFontFamily samHuninn10FontFamily(&samHuninn10Font);
EpdFontFamily samHuninn12FontFamily(&samHuninn12Font);
EpdFont samIansui8Font(&iansui_8_samosui);
EpdFont samIansui10Font(&iansui_10_samosui);
EpdFont samIansui12Font(&iansui_12_samosui);
EpdFont samXzFont(&notosans_cjk_16_samos);
EpdFontFamily samXzFontFamily(&samXzFont);
EpdFontFamily samIansui8FontFamily(&samIansui8Font);
EpdFontFamily samIansui10FontFamily(&samIansui10Font);
EpdFontFamily samIansui12FontFamily(&samIansui12Font);
// 14pt menu-charset faces (v3.51): reader menu / text-settings list,
// bound through sam::SAM_MENU_FONT_ID by applyUiFont().
EpdFont samHuninn14Font(&huninn_14_samosui);
EpdFont samIansui14Font(&iansui_14_samosui);
EpdFont samNoto14Font(&notosans_cjk_14_samosui);
EpdFontFamily samHuninn14FontFamily(&samHuninn14Font);
EpdFontFamily samIansui14FontFamily(&samIansui14Font);
EpdFontFamily samNoto14FontFamily(&samNoto14Font);
#else
EpdFont cjk8Font(&notosans_cjk_8);
EpdFont cjk10Font(&notosans_cjk_10);
EpdFontFamily cjk8FontFamily(&cjk8Font);
EpdFontFamily cjk10FontFamily(&cjk10Font);
#endif
EpdFont cjk12Font(&cjk12Data);
EpdFontFamily cjk12FontFamily(&cjk12Font);

#ifndef SAMOS_PRODUCT
// Chinese chess piece glyphs (subset CJK font, 14 characters at 16pt).
EpdFont chineseChessPieceFont(&chinese_chess_16);
EpdFontFamily chineseChessPieceFontFamily(&chineseChessPieceFont);
#endif

// measurement of power button press duration calibration value
unsigned long t1 = 0;
unsigned long t2 = 0;

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
RTC_NOINIT_ATTR uint32_t silentRebootFontPointSize;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
enum class SilentRebootTarget : uint32_t {
  Home,
  Reader,
  ReaderSuppressFontPrompt,
  ReaderPreloadChineseFont,
  Settings,
  JoinNetwork,
  Count,
};
RTC_NOINIT_ATTR uint32_t silentRebootPayload;
constexpr uint32_t SILENT_REBOOT_LIGHT_ON = 1U << 0;
// v3.19: a silent reboot that interrupts a live WiFi session (reader
// sync return, transfer exit, ...) re-joins the saved AP in the
// background at boot, so the next need-network entry finds WiFi up
// instead of paying a full reconnect wait every time.
constexpr uint32_t SILENT_REBOOT_WIFI_RESTORE = 1U << 1;
uint32_t silentRebootPayloadNow() {
  uint32_t payload = Frontlight.isOn() ? SILENT_REBOOT_LIGHT_ON : 0;
  if (WiFi.status() == WL_CONNECTED) payload |= SILENT_REBOOT_WIFI_RESTORE;
  return payload;
}

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,          // cold boot, flash, panic, or plain reboot
  Silent,          // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  SplashlessWake,  // wake from deep sleep with the splash suppressed by the SD flag
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;

#if FREEINK_CAP_TOUCH
#if FREEINK_DEVICE_READPICO
// Defer font I/O until after activity teardown releases its render lock.
static bool sdFontReloadPending = false;
#endif

static bool finishWifiSessionWithoutRestart() {
  if (!BoardConfig::hasTouch()) return false;
  if (esp_sntp_enabled()) esp_sntp_stop();
  // v3.19: keep a live station link up across the session end so the
  // next need-network entry uses it instead of reconnecting. The heap
  // reclaim this path exists for is the reboot it avoids; the WiFi
  // driver staying associated is the user's explicit trade-off.
  if (WiFi.status() == WL_CONNECTED) {
    LOG_DBG("MAIN", "WiFi session ended, link kept up (already connected)");
    return true;
  }
  WiFi.mode(WIFI_OFF);
  delay(100);
  LOG_DBG("MAIN", "WiFi stopped without restart on touch device");
#if FREEINK_DEVICE_READPICO
  sdFontReloadPending = true;
#endif
  return true;
}
#endif

void silentRestart() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
#if FREEINK_CAP_TOUCH
  if (finishWifiSessionWithoutRestart()) return;
#endif
  silentRebootTarget = static_cast<uint32_t>(SilentRebootTarget::Home);
  silentRebootFontPointSize = 0;
  silentRebootPayload = silentRebootPayloadNow();
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

// Returns instead of rebooting when sleep supersedes the reboot; callers keep
// running in that case.

void silentRestartToReader(const bool suppressChineseFontPrompt) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  silentRebootTarget = static_cast<uint32_t>(suppressChineseFontPrompt ? SilentRebootTarget::ReaderSuppressFontPrompt
                                                                       : SilentRebootTarget::Reader);
  silentRebootFontPointSize = 0;
  silentRebootPayload = silentRebootPayloadNow();
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=reader%s)", suppressChineseFontPrompt ? ", suppress-font-prompt" : "");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToReaderAndPreloadChineseFont(const uint8_t pointSize) {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  silentRebootTarget = static_cast<uint32_t>(SilentRebootTarget::ReaderPreloadChineseFont);
  silentRebootFontPointSize = pointSize;
  silentRebootPayload = silentRebootPayloadNow();
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=reader-preload-font, size=%u)", static_cast<unsigned>(pointSize));
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToSettings() {
  if (deepSleepInProgress) return;
  silentRebootTarget = static_cast<uint32_t>(SilentRebootTarget::Settings);
  silentRebootFontPointSize = 0;
  silentRebootPayload = silentRebootPayloadNow();
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void silentRestartToJoinNetwork() {
  if (deepSleepInProgress) return;
#if FREEINK_CAP_TOUCH
  // A software reset would cycle touch/frontlight rails; those boards proceed
  // into Join Network without the fresh-heap reboot (return, don't stop WiFi —
  // this runs on the way *in*, unlike the exit-time silentRestart()).
  if (BoardConfig::hasTouch()) return;
#endif
  silentRebootTarget = static_cast<uint32_t>(SilentRebootTarget::JoinNetwork);
  silentRebootFontPointSize = 0;
  silentRebootPayload = silentRebootPayloadNow();
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=join-network)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  ESP.restart();
}

void restartToHomeAfterStorageHandoff() {
  if (deepSleepInProgress) return;  // sleeping supersedes the storage handoff reboot
  silentRebootTarget = static_cast<uint32_t>(SilentRebootTarget::Home);
  silentRebootFontPointSize = 0;
  silentRebootPayload = silentRebootPayloadNow();
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Restart after storage handoff (target=home)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
  handoffUsbOtgToSerialJtag();
  ESP.restart();
}

void toggleFrontlight() {
  if (!Frontlight.present()) return;
  const bool lightOn = !Frontlight.isOn();
  Frontlight.setOn(lightOn);
  SETTINGS.frontlightOn = lightOn ? 1 : 0;
  SETTINGS.saveToFile();
  LOG_INF("LIGHT", "Frontlight toggled %s", lightOn ? "on" : "off");
}

bool handleX4ProFrontlightDoubleClick() {
  if (!BoardConfig::isX4Pro() || !SETTINGS.doubleClickPwrLight || !gpio.wasReleased(HalGPIO::BTN_POWER)) {
    return false;
  }

  const unsigned long now = millis();
  if (gpio.getPowerButtonHeldTime() > X4PRO_POWER_CLICK_MAX_HOLD_MS) {
    lastX4ProPowerClickAt = 0;
    return false;
  }
  if (lastX4ProPowerClickAt == 0 || now - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = now;
    return false;
  }

  lastX4ProPowerClickAt = 0;
  toggleFrontlight();
  return true;
}

void waitForPowerRelease() {
  gpio.update();
  while (gpio.isPressed(HalGPIO::BTN_POWER)) {
    delay(50);
    gpio.update();
  }
}

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

// Plugin-event delivery on the way into deep sleep. sleep.enter is delivered
// now — over the live connection, or by bringing WiFi up when a plugin
// subscribes (e.g. fetching a fresh /sleep.bmp so THIS sleep shows it — the
// drain runs before goToSleep() renders the sleep screen). The connect path
// is bounded (join deadline + drain event budget), skipped on low battery,
// and sleep is never blocked on the network: a failed join or delivery just
// sleeps with the previous image and the queued events retry on the next
// drain (at-least-once). The caller's WiFi shutdown tears the radio down
// either way. Deferrable events already queued (reader.exit) ride along in
// the same drain.
static void deliverSleepPluginEvents(const bool preserveFrame = false) {
  // Activity-owned state must be queued before sleep.enter and before this
  // same-sleep drain. The hook is idempotent with ordinary activity teardown.
  activityManager.prepareForSleep();

  // Sleeping straight out of a book is the common flow, but the reader's own
  // reader.exit only fires later, inside goToSleep() — after this drain. Carry
  // the book and progress on sleep.enter itself so a sync handler bound to it
  // pushes current progress on THIS connection, not the next one.
  pluginevents::Var vars[2];
  size_t varCount = 0;
  char percent[8];
  const ScreenshotInfo info = activityManager.getScreenshotInfo();
  if (info.readerType != ScreenshotInfo::ReaderType::None && !APP_STATE.openEpubPath.empty()) {
    snprintf(percent, sizeof(percent), "%d", info.progressPercent);
    vars[varCount++] = {"book", APP_STATE.openEpubPath.c_str()};
    vars[varCount++] = {"percent", percent};
  }
  pluginevents::emit(pluginevents::Event::SleepEnter, vars, varCount);
  if (WiFi.status() == WL_CONNECTED) {
    pluginevents::drain(preserveFrame ? nullptr : &renderer);
    return;
  }
  // Any connect-flagged queued event justifies the join, not only
  // sleep.enter: reader.session is queued while reading and delivered on this
  // same sleep, and a progress-sync plugin usually subscribes to it alone.
  if (!pluginevents::wantsConnectAny()) return;
  if (powerManager.getBatteryPercentage() < 20) return;
  const auto cred = WIFI_STORE.findCredential(WIFI_STORE.getLastConnectedSsid());
  if (!cred) return;

  if (!preserveFrame) GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  WiFi.mode(WIFI_STA);
  WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  const unsigned long joinDeadline = millis() + 10000;
  while (WiFi.status() != WL_CONNECTED && millis() < joinDeadline) {
    delay(100);
  }
  if (WiFi.status() == WL_CONNECTED) {
    trustedtime::startSync();  // snap the clock floor while the network is up
    pluginevents::drain(preserveFrame ? nullptr : &renderer);
  } else {
    LOG_DBG("MAIN", "Sleep-event WiFi join timed out; deferring delivery");
  }
}

// Enter deep sleep mode
void enterDeepSleep(bool fromTimeout = false) {
#ifdef SAMOS_PRODUCT
  // Finalize any recording and release the audio module (PA off) before
  // storage and display shut down.
  sam::SamAudio::instance().shutdownForSleep();
#endif
  bleinput::stop();
  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();

  // Sleep may end in a power-off (battery death, latch); persist the clock
  // floor now so a later cold boot resumes from it.
  trustedtime::note();

#ifdef SAMOS_LEGACY_PRODUCT
  // One source of truth: the Standby & power-off page. The separate "keep the page on
  // automatic sleep" switch could stay on after the mode changed and override it.
  const bool isQuickResumeSleep =
      SETTINGS.samSleepScreenMode() == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME;
#else
  const bool isQuickResumeSleep =
      SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
      (fromTimeout &&
       SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT);
#endif
#ifdef SAMOS_LEGACY_PRODUCT
  // Network progress/toasts must not replace any part of a retained reading page.
  deliverSleepPluginEvents(isQuickResumeSleep);
#else
  deliverSleepPluginEvents();
#endif
  // Every sleep mode leaves a complete retained frame on the e-ink panel. Keep
  // it visible until the first useful reader or home paint replaces it.
  APP_STATE.showBootScreen = false;

  APP_STATE.saveToFile();

  // Commit to sleeping before goToSleep() runs the outgoing activity's onExit():
  // a WiFi activity would otherwise silentRestart() here and reboot instead.
  deepSleepInProgress = true;
  activityManager.goToSleep(fromTimeout);

  if (!READING_STATS.saveToFile()) {
    LOG_ERR("RST", "Failed to save reading stats before deep sleep");
  }
  if (!ACHIEVEMENTS.saveToFile()) {
    LOG_ERR("ACH", "Failed to save achievements before deep sleep");
  }

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  } else if (Storage.exists(SLEEP_FRAME_FILE)) {
    // A stale Quick Resume frame must not replace the selected sleep screen during wake.
    Storage.remove(SLEEP_FRAME_FILE);
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#if FREEINK_CAP_HAPTIC
  gpio.stopHapticFeedback();
#endif
  halTiltSensor.deepSleep();
  Frontlight.setOn(false);
#if CROSSPOINT_CAP_SOUND_FEEDBACK
  SoundFeedback::shutdown();
#endif
  display.deepSleep();
#if !FREEINK_DEVICE_EEGO_A4
  Storage.prepareForDeepSleep();
#endif
  LOG_DBG("MAIN", "Entering deep sleep");

  powerManager.startDeepSleep(gpio);
}

bool setupDisplayAndFonts(bool seamless = false, bool logSdFontLoadHeap = false) {
#if FREEINK_DEVICE_X4PRO
  // X4 Pro batches use SSD1677 or UC81xx. Resolve the controller before
  // display.begin(); C3 X3/X4 already do this once in HalGPIO::begin().
  static bool controllerResolved = false;
  if (!controllerResolved) {
    controllerResolved = true;
    freeink::applyXteinkDisplayController();
  }
#endif

  display.begin(seamless);
#if FREEINK_DEVICE_READPICO
  // Read Pico step 4 of 5 (see the boot-order note in setup()): the panel has
  // stepped through its own rails by now — BoardReadPico::epdPrepare/On/Off are
  // the board's LgfxEpdPowerHooks, so the SY7636A enable (FCA9555 P0.3), VCOM and
  // the PGOOD wait all ran inside display.begin(). Only now does the CST836U
  // probe go out on the shared 400 kHz bus, which is what HalGPIO::begin()
  // deferred. Idempotent, so any other path that initialises the panel is safe.
  gpio.beginInput();
#endif
#if FREEINK_DEVICE_MURPHY_M4
  if (!gpio.restoreTouchAfterDisplayReset()) {
    LOG_ERR("MAIN", "Failed to restore Murphy M4 touch after display reset");
  }
#endif
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  const bool fontDecompressorReady = fontDecompressor.init();
  if (!fontDecompressorReady) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(NOTOSERIF_14_FONT_ID, offlineReaderFontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSERIF_12_FONT_ID, offlineReaderFontFamily);
  renderer.insertFont(NOTOSERIF_16_FONT_ID, offlineReaderFontFamily);
  renderer.insertFont(NOTOSERIF_18_FONT_ID, offlineReaderFontFamily);

  renderer.insertFont(NOTOSANS_12_FONT_ID, offlineReaderFontFamily);
  renderer.insertFont(NOTOSANS_14_FONT_ID, offlineReaderFontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, offlineReaderFontFamily);
  renderer.insertFont(NOTOSANS_18_FONT_ID, ui18FontFamily);
#endif  // OMIT_FONTS
  // The fixed slider title font keeps its face while INX uses its historical large-text fallback.
  renderer.insertFont(CONTROL_18_FONT_ID, control18FontFamily);
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);
  renderer.insertFont(CJK_UI_8_FONT_ID, cjk8FontFamily);
  renderer.insertFont(CJK_UI_10_FONT_ID, cjk10FontFamily);
  renderer.insertFont(CJK_UI_12_FONT_ID, cjk12FontFamily);
#ifdef SAMOS_PRODUCT
  renderer.insertFont(sam::SAM_HUNINN_UI_8_FONT_ID, samHuninn8FontFamily);
  renderer.insertFont(sam::SAM_HUNINN_UI_10_FONT_ID, samHuninn10FontFamily);
  renderer.insertFont(sam::SAM_HUNINN_UI_12_FONT_ID, samHuninn12FontFamily);
  renderer.insertFont(sam::SAM_IANSUI_UI_8_FONT_ID, samIansui8FontFamily);
  renderer.insertFont(sam::SAM_IANSUI_UI_10_FONT_ID, samIansui10FontFamily);
  renderer.insertFont(sam::SAM_IANSUI_UI_12_FONT_ID, samIansui12FontFamily);
  renderer.insertFont(sam::SAM_XZ_FONT_ID, samXzFontFamily);
  renderer.setFallbackFont(sam::SAM_XZ_FONT_ID, CJK_UI_12_FONT_ID);
  // 14pt menu faces + menu id (v3.51). The menu id's registered face is
  // deliberately the Latin small face: resolveTextFontId() also scores
  // the registered face as a fallback candidate, and a CJK face there
  // would win whole runs at the wrong size (e.g. 14pt at 系統字號 小,
  // where the menu binds the family's 12pt subset). ASCII runs never
  // reach the candidates (every bound face covers ASCII), and CJK runs
  // resolve through applyUiFont()'s preferred/fallback binding; the
  // fallback below only covers the window before the first apply.
  renderer.insertFont(sam::SAM_HUNINN_UI_14_FONT_ID, samHuninn14FontFamily);
  renderer.insertFont(sam::SAM_IANSUI_UI_14_FONT_ID, samIansui14FontFamily);
  renderer.insertFont(sam::SAM_NOTO_UI_14_FONT_ID, samNoto14FontFamily);
  renderer.insertFont(sam::SAM_MENU_FONT_ID, smallFontFamily);
  renderer.setFallbackFont(sam::SAM_MENU_FONT_ID, sam::SAM_NOTO_UI_14_FONT_ID, CJK_UI_12_FONT_ID);
  // Built-in reader face (the "Noto Sans" reader option, a 12pt subset):
  // give it the alternate 12pt subsets as fallback so a run whose glyphs
  // the reader subset lacks resolves to a face that has them instead of
  // missing-glyph boxes. NOTOSANS_12 is the reader id and applyUiFont
  // never rewrites it; the other ids here are fixed-size UI ids sharing
  // this 12pt registration, and applyUiFont() below rebinds them to the
  // selected system family's 12pt subset (v3.49) -- these initial
  // fallbacks only cover the window before that first apply. The SD
  // reader path never rewrites the UI ids (SamOS).
  renderer.setFallbackFont(NOTOSANS_12_FONT_ID, sam::SAM_HUNINN_UI_12_FONT_ID, sam::SAM_IANSUI_UI_12_FONT_ID);
  renderer.setFallbackFont(NOTOSANS_14_FONT_ID, sam::SAM_HUNINN_UI_12_FONT_ID, sam::SAM_IANSUI_UI_12_FONT_ID);
  renderer.setFallbackFont(NOTOSANS_16_FONT_ID, sam::SAM_HUNINN_UI_12_FONT_ID, sam::SAM_IANSUI_UI_12_FONT_ID);
  renderer.setFallbackFont(NOTOSERIF_12_FONT_ID, sam::SAM_HUNINN_UI_12_FONT_ID, sam::SAM_IANSUI_UI_12_FONT_ID);
  renderer.setFallbackFont(NOTOSERIF_14_FONT_ID, sam::SAM_HUNINN_UI_12_FONT_ID, sam::SAM_IANSUI_UI_12_FONT_ID);
  renderer.setFallbackFont(NOTOSERIF_16_FONT_ID, sam::SAM_HUNINN_UI_12_FONT_ID, sam::SAM_IANSUI_UI_12_FONT_ID);
  renderer.setFallbackFont(NOTOSERIF_18_FONT_ID, sam::SAM_HUNINN_UI_12_FONT_ID, sam::SAM_IANSUI_UI_12_FONT_ID);
#endif
  renderer.setFallbackFont(SMALL_FONT_ID, CJK_UI_8_FONT_ID);
  renderer.setFallbackFont(CONTROL_18_FONT_ID, CJK_UI_12_FONT_ID);
  renderer.setFallbackFont(UI_10_FONT_ID, CJK_UI_10_FONT_ID);
  renderer.setFallbackFont(UI_12_FONT_ID, CJK_UI_12_FONT_ID);
  renderer.setFallbackFont(NOTOSANS_18_FONT_ID, CJK_UI_12_FONT_ID);
  renderer.insertFont(BaseTheme::STATUS_NUMERIC_FONT_ID, smallFontFamily);
#if FREEINK_DEVICE_READPICO
  renderer.insertFont(READER_STATUS_FONT_ID, smallFontFamily);
  renderer.insertFont(READER_ESTIMATE_FONT_ID, ui10FontFamily);
  renderer.setFallbackFont(READER_STATUS_FONT_ID, CJK_UI_8_FONT_ID);
  renderer.setFallbackFont(READER_ESTIMATE_FONT_ID, CJK_UI_10_FONT_ID);
#endif
#ifdef CROSSMUX_UI_PROFILE_HIGH_DPI
  renderer.insertFont(UiHighDpiProfile::reader12FontId, offlineReaderFontFamily);
  // Same-size Chinese UI first, then common Chinese and Ubuntu script coverage.
  renderer.insertFont(CJK_UI_14_FONT_ID, ui14FallbackFamily);
  renderer.insertFont(CJK_UI_16_FONT_ID, ui16FallbackFamily);
  renderer.setFallbackFont(READER_STATUS_FONT_ID, CJK_UI_12_FONT_ID);
  renderer.setFallbackFont(READER_ESTIMATE_FONT_ID, CJK_UI_14_FONT_ID);
  renderer.setFallbackFont(SMALL_FONT_ID, CJK_UI_12_FONT_ID);
  renderer.setFallbackFont(UI_10_FONT_ID, CJK_UI_14_FONT_ID);
  renderer.setFallbackFont(UI_12_FONT_ID, CJK_UI_16_FONT_ID);
  renderer.setFallbackFont(NOTOSANS_18_FONT_ID, CJK_UI_16_FONT_ID);
  renderer.setFallbackFont(CONTROL_18_FONT_ID, CJK_UI_16_FONT_ID);
  renderer.insertFont(kRtlFontId, rtlFontFamily);
  renderer.setFallbackFont(CJK_UI_14_FONT_ID, CJK_UI_12_FONT_ID);
  renderer.setFallbackFont(CJK_UI_16_FONT_ID, CJK_UI_12_FONT_ID);
  renderer.setFallbackFont(CJK_UI_12_FONT_ID, kRtlFontId);
#endif
#ifndef SAMOS_PRODUCT
  renderer.insertFont(CHINESE_CHESS_FONT_ID, chineseChessPieceFontFamily);
#endif

  // Discover and load SD card fonts
  if (logSdFontLoadHeap) {
    LOG_INF("FONT", "Clean restart before font load: free=%u, maxAlloc=%u", static_cast<unsigned>(ESP.getFreeHeap()),
            static_cast<unsigned>(ESP.getMaxAllocHeap()));
  }
  sdFontSystem.begin(renderer);
#ifdef SAMOS_PRODUCT
  // Chosen system UI family/size win over any SD UI fallback the load just
  // installed. Settings are loaded before this on the normal boot path;
  // on the SD-error path this applies the defaults, which is all that
  // screen needs. Home entry re-applies after later SD font loads.
  sam::applyUiFont(renderer);
#endif

  LOG_DBG("MAIN", "Fonts setup");
  return fontDecompressorReady;
}

#ifdef ENABLE_CHINESE_VERSION
void continueChineseFontInstall(const uint8_t expectedPointSize) {
  if (APP_STATE.openEpubPath.empty() || !Storage.exists(APP_STATE.openEpubPath.c_str())) {
    LOG_ERR("FONT", "Cannot resume automatic font install: original EPUB is unavailable");
    activityManager.goHome();
    return;
  }

  const bool fontReady =
      strcmp(SETTINGS.sdFontFamilyName, SdCardFontSystem::COMPLETE_CHINESE_NOTO_SANS_FAMILY) == 0 &&
      SETTINGS.fontPointSize == expectedPointSize &&
      sdFontSystem.resolveFontId(SdCardFontSystem::COMPLETE_CHINESE_NOTO_SANS_FAMILY, expectedPointSize) != 0;
  if (!fontReady) {
    LOG_ERR("FONT", "Failed to load selected family %s at point size %u after clean restart",
            SdCardFontSystem::COMPLETE_CHINESE_NOTO_SANS_FAMILY, static_cast<unsigned>(expectedPointSize));
    SETTINGS.clearSdFontFamily();
    SETTINGS.fontPointSize = expectedPointSize;
    if (!SETTINGS.saveToFile()) LOG_ERR("FONT", "Failed to restore reader point size after font load failure");
  }

  activityManager.goToReader(APP_STATE.openEpubPath);
  activityManager.loop();
  if (!activityManager.isReaderActivity()) {
    LOG_ERR("FONT", "Cannot resume automatic font install: reader allocation failed");
    activityManager.goHome();
    return;
  }

  if (!fontReady) {
    auto error = makeUniqueNoThrow<FontDownloadActivity>(renderer, mappedInputManager,
                                                         FontDownloadActivity::Purpose::ReaderAutoInstall,
                                                         FontDownloadActivity::StartMode::ResumeFontLoadError);
    if (!error) {
      LOG_ERR("FONT", "OOM allocating resumed FontDownloadActivity (%zu bytes)", sizeof(FontDownloadActivity));
      return;
    }
    activityManager.pushActivity(std::move(error));
    activityManager.loop();
    return;
  }

  auto textSettings = makeUniqueNoThrow<TextSettingsActivity>(
      renderer, mappedInputManager, &sdFontSystem.registry(), TextSettingsActivity::Tab::Family,
      TextSettingsActivity::InitialFontState::Changed, TextSettingsActivity::StartMode::AskThenExit);
  if (textSettings) {
    activityManager.pushActivity(std::move(textSettings));
    activityManager.loop();
    return;
  }

  LOG_ERR("FONT", "OOM allocating automatic TextSettingsActivity (%zu bytes)", sizeof(TextSettingsActivity));
  SETTINGS.sdFontFlashPreload = 0;
  if (!SETTINGS.saveToFile()) LOG_ERR("FONT", "Failed to persist disabled font preload after OOM");

  auto notice = makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInputManager, "", tr(STR_FONT_PRELOAD_FAILED),
                                                        ConfirmationActivity::BodyPlacement::PopupTitle);
  if (!notice) {
    LOG_ERR("FONT", "OOM allocating font preload failure notice (%zu bytes)", sizeof(ConfirmationActivity));
    return;
  }
  activityManager.pushActivity(std::move(notice));
  activityManager.loop();
}
#endif

void setup() {
  BoardConfig::holdPowerRails();

  // --- Read Pico boot order (read-pico.md 1.4) ------------------------------
  // This board's bring-up is ordered by its power tree, and the reference
  // firmware uses the same order (read_pico_init.c: board I2C + expander and the
  // touch reset first, then the EPD, then the accelerometer/touch drivers):
  //
  //   1. shared I2C, SDA39/SCL40 at 400 kHz
  //   2. FCA9555 expander + PMU handshake + CST836U reset pulse
  //   3. SY7636A EPD rails, then the panel itself
  //   4. touch backend (and the IMU, which this board does not use)
  //   5. SD card
  //
  // 1-2 is gpio.begin() below (BoardReadPico::begin()): nothing downstream can
  // be sequenced before the expander answers, because it enables the SY7636A
  // (P0.3), drives XOE (P0.1), gates the touch reset (P0.7), senses PGOOD (P0.5)
  // and carries the card detect (P0.6). 3-4 is setupDisplayAndFonts(): the
  // SY7636A sequence is the board's LgfxEpdPowerHooks inside display.begin(),
  // and gpio.beginInput() brings the CST836U up immediately after it.
  //
  // 5 (SD) deliberately stays where it is, ahead of the panel: storage is a
  // boot-time dependency in CrossMux — SETTINGS/APP_STATE/reading state are read
  // from it before any activity exists, and the SD-failure path itself paints a
  // screen — and this board's SDMMC pins (CLK38/CMD42/D0=44) share nothing with
  // the shared I2C bus (39/40) or the EPD bus (3..21, 45..48), so mounting late
  // would reorder shared setup code for every target with no hardware reason.
  // The board only needs the expander to be up first, which gpio.begin() does.
  //
  // Every step degrades instead of aborting: a dead expander leaves the panel
  // dark and the keys dead (logged), a missing card shows the SD error screen,
  // and a failed PMU handoff leaves battery/RTC/power-off reporting unknown.
#ifdef ENABLE_SERIAL_LOG
#ifdef CROSSPOINT_WAIT_FOR_USB_SERIAL
  // Development builds preserve reliable early CDC logs; release builds let
  // enumeration proceed asynchronously so users do not pay this startup cost.
  delay(250);
#endif
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
#endif
#endif

  HalSystem::begin();
#ifdef SAMOS_PRODUCT
  // Single factory slot: no OTA image is ever pending verification.
  const bool otaPendingAtBoot = false;
#else
  const bool otaPendingAtBoot = HalOtaSlot::runningImageState() == HalOtaSlot::RunningImageState::PendingVerify;
#endif

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const bool targetIsValid = isSilentReboot && silentRebootTarget < static_cast<uint32_t>(SilentRebootTarget::Count);
  SilentRebootTarget snapshotTarget =
      targetIsValid ? static_cast<SilentRebootTarget>(silentRebootTarget) : SilentRebootTarget::Home;
  const bool fontPointSizeIsValid = snapshotTarget == SilentRebootTarget::ReaderPreloadChineseFont &&
                                    silentRebootFontPointSize > 0 && silentRebootFontPointSize <= UINT8_MAX;
  const uint8_t snapshotFontPointSize =
      snapshotTarget == SilentRebootTarget::ReaderPreloadChineseFont && fontPointSizeIsValid
          ? static_cast<uint8_t>(silentRebootFontPointSize)
          : 0;
  if (snapshotTarget == SilentRebootTarget::ReaderPreloadChineseFont && snapshotFontPointSize == 0) {
    snapshotTarget = SilentRebootTarget::Home;
  }
  silentRebootMagic = 0;
  silentRebootTarget = 0;
  silentRebootFontPointSize = 0;
#ifdef ENABLE_CHINESE_VERSION
  if (snapshotTarget == SilentRebootTarget::ReaderSuppressFontPrompt ||
      snapshotTarget == SilentRebootTarget::ReaderPreloadChineseFont) {
    FontDownloadActivity::suppressChineseFontPromptThisBoot();
  }
#endif
  const bool silentRebootLightOn = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_LIGHT_ON) != 0;
  const bool silentRebootWifiRestore = isSilentReboot && (silentRebootPayload & SILENT_REBOOT_WIFI_RESTORE) != 0;
  silentRebootPayload = 0;

  // On Read Pico this pair is steps 1-2 of the boot order above: gpio.begin()
  // runs BoardReadPico::begin() (shared I2C, FCA9555 self-test + Port-0 config,
  // CST836U reset pulse, PMU handshake, accelerometer identity probe) before
  // anything else on that board is touched, and it deliberately leaves that
  // board's input backends unstarted. powerManager.begin() installs the same
  // board's PMU host-shutdown hook, so it has to follow. Every other target is
  // unchanged.
  gpio.begin();
  powerManager.begin();

  const auto wakeupReason = gpio.getWakeupReason();
  // Sample the wake hold now — a click wake is released within milliseconds of
  // boot — but defer the sleep-or-boot decision until SETTINGS is loaded below:
  // click-to-wake is a setting, and an X4 battery power-off cuts all power, so
  // only SD state survives to the next boot.
#if !FREEINK_DEVICE_EEGO_A4
  const bool wakeHoldVerified = wakeupReason != HalGPIO::WakeupReason::PowerButton || gpio.verifyPowerButtonWakeup();
#endif

  // IMU bring-up on every target. Read Pico's SC7A20H is an accelerometer with no
  // gyroscope, so HalTiltSensor differentiates the gravity component for the tilt
  // page-turn gesture instead of reading an angular rate; the thresholds are converted
  // from the same 270 dps. halClock.begin() restores the system clock from the board RTC
  // when the system clock is invalid; Read Pico's RTC is the PMU, whose hooks
  // BoardReadPico::begin() already installed.
  halTiltSensor.begin();
  halClock.begin();

  LOG_INF("MAIN", "Hardware detect: %s", BoardConfig::ACTIVE.name);

  bool recoveryFirmwareMode = false;
#if !FREEINK_DEVICE_PAPERMONO && !defined(SAMOS_PRODUCT)
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    const unsigned long settleStart = millis();
    while (millis() - settleStart < 500) {
      gpio.update();
      delay(10);
    }
    const uint8_t recoveryButton =
        (BoardConfig::isX4Pro() || FREEINK_DEVICE_X4CLASSIC) ? HalGPIO::BTN_DOWN : HalGPIO::BTN_UP;
    recoveryFirmwareMode = gpio.isPressed(recoveryButton);
    if (recoveryFirmwareMode) {
      LOG_INF("MAIN", "Recovery firmware mode (%s + POWER held at boot)",
              (BoardConfig::isX4Pro() || FREEINK_DEVICE_X4CLASSIC) ? "DOWN" : "UP");
    }
  }
#endif

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  // Read Pico step 5: 1-bit SDMMC, mounted by attempt. The FCA9555 card-detect
  // line (P0.6) is a hint for the failure log only and never a mount gate
  // (read-pico.md B11), so a card that the expander misreads still mounts, and an
  // unreadable card lands here — the error screen below is the controlled path,
  // nothing aborts.
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    const bool fontsReady = setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    activityManager.requestUpdateAndWait();
    if (otaPendingAtBoot && fontsReady) {
      if (HalOtaSlot::confirmRunningImage()) {
        LOG_INF("OTA", "Running image confirmed after SD error display");
      } else {
        LOG_ERR("OTA", "Running image confirmation failed after SD error display");
      }
    }
    return;
  }

  HalSystem::checkPanic();

  const bool settingsLoaded = SETTINGS.loadFromFile();
#ifdef SAMOS_PRODUCT
  // Restore the reader Simplified/Traditional display mode; SD tables
  // load lazily on first use (menu toggle or reader entry).
  zh_convert_set_mode(static_cast<zh_convert_mode_t>(SETTINGS.samZhConvertMode));
#endif
#if FREEINK_DEVICE_READPICO
  if (!settingsLoaded) SETTINGS.readerMenuStyle = CrossPointSettings::READER_MENU_TOOLBAR;
#endif
  const auto onboardingMode =
      settingsLoaded ? LanguageSelectActivity::Mode::Upgrade : LanguageSelectActivity::Mode::Initial;
#ifdef SAMOS_PRODUCT
  // SamOS ships Traditional Chinese only (custom_i18n_builtin_langs=zh_tw):
  // there is no language to choose, so first boot goes straight home in
  // zh-TW instead of showing the language-select onboarding screen.
  SETTINGS.applyLanguageSelection(static_cast<uint8_t>(Language::ZH_TW));
  SETTINGS.onboardingVersion = CrossPointSettings::CURRENT_ONBOARDING_VERSION;
#endif
  const bool requiresOnboarding = CrossPointSettings::requiresOnboarding(SETTINGS.onboardingVersion);
#ifndef SIMULATOR
  halClock.setUseChinaServers(SETTINGS.contentProfile == CrossPointSettings::ContentProfile::China);
#endif
  halClock.setAutoSyncEnabled(SETTINGS.clockAutoSync != 0);
  APP_STATE.loadFromFile();
  const bool isSleepWake = wakeupReason == HalGPIO::WakeupReason::PowerButton;
  const bool isPersistedSleepWake = isSleepWake && !APP_STATE.showBootScreen;

  timezones::applyToClock();
  const bool recentsLoaded = RECENT_BOOKS.loadFromFile();
  if (!recoveryFirmwareMode && !HalSystem::isRebootFromPanic()) UserGuide::prepare(recentsLoaded);
  READING_STATS.loadFromFile();
#ifdef SAMOS_LEGACY_PRODUCT
  // Fixed folders, and the one-time move of legacy books into /books. Runs after
  // recents and statistics load so their paths follow the moved books.
  if (!recoveryFirmwareMode) {
    SamStorageLayout::ensureFolders();
    SamStorageLayout::migrateLegacyBooks();
  }
#endif
  ACHIEVEMENTS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
#ifndef SAMOS_PRODUCT
  KOREADER_STORE.loadFromFile();
#endif
  OPDS_STORE.loadFromFile();
  // WiFi credentials live on SD (/.crosspoint/wifi.json), but nothing loaded
  // them at boot: after a restart/deep-sleep wake the store was empty in RAM
  // and Home's Wi-Fi toggle reported "no saved Wi-Fi network" even though
  // the file existed (SamOS report #8). Load once here so Home auto-reconnect
  // and the sleep-event join see the saved network.
  WIFI_STORE.ensureLoaded();
  if (silentRebootWifiRestore) {
    // The reboot interrupted a live WiFi session: re-join the saved AP
    // in the background (non-blocking) so sync/Xiaozhi/transfer entries
    // use the existing link instead of reconnecting from scratch.
    NetworkStartup::reconnectSavedInBackground(renderer);
  }
  // Headphones are manual-only (v3.24, user decision): no boot /
  // wake auto-connect. The user taps a saved headphone in the
  // music pairing page to connect, once.
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);
  pluginevents::refreshSubscriptions();
  // Restore the monotonic clock floor before anything reads time() (event
  // timestamps, loan-expiry checks).
  trustedtime::init();

  // Brightness and warmth are always restored. A normal wake starts with the
  // light off unless Restore Light on Wake is enabled; silent maintenance
  // reboots replay the live state captured at restart, so they neither go dark
  // nor light up against the user's wake preference.
  const bool restoreLightOn =
      isSilentReboot ? silentRebootLightOn : (SETTINGS.frontlightOn != 0 && SETTINGS.frontlightRestoreOnWake != 0);
  Frontlight.begin(SETTINGS.frontlightBrightness, SETTINGS.frontlightWarmth, restoreLightOn);

  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
#if FREEINK_DEVICE_EEGO_A4
      LOG_DBG("MAIN", "Verifying power button press duration");
      if (!gpio.verifyPowerButtonWakeup(SETTINGS.getPowerButtonDuration(),
                                        SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP)) {
        powerManager.startDeepSleep(gpio);
      }
#else
      // With Short Power Button Press = Sleep, a single click wakes on any
      // device; otherwise the button must still be held (ghost-wake debounce).
      if (!wakeHoldVerified && SETTINGS.shortPwrBtn != CrossPointSettings::SHORT_PWRBTN::SLEEP) {
        LOG_DBG("MAIN", "Power-button wake not held through verification, sleeping");
        Storage.prepareForDeepSleep();
        powerManager.startDeepSleep(gpio);
      }
#endif
      wakePowerReleasePending = true;
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // Most devices return to sleep after a USB-powered cold boot.
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
#if FREEINK_DEVICE_X4PRO || FREEINK_DEVICE_X4CLASSIC || FREEINK_DEVICE_PAPERMONO || FREEINK_DEVICE_EEGO_A4 || \
    FREEINK_DEVICE_WAVESHARE_EPAPER_397 || FREEINK_DEVICE_METALIO_EINK4 || FREEINK_DEVICE_READPICO
      // X4 Pro must stay awake so USB Serial/JTAG remains available after leaving
      // USB Drive and reconnecting the cable. Paper Mono has no armable GPIO wake
      // (its button is behind the PMIC). EEGO A4's post-flash reset reads as
      // POWERON (native-USB), so a flash would otherwise be misclassified as a
      // USB-power cold boot and sleep. Waveshare 3.97 hits both: its side key is
      // behind the AXP2101 (input.power == PIN_UNASSIGNED) and it is a native-USB
      // S3, so startDeepSleep() there is a PMIC shutdown on every cabled boot.
      // Read Pico is the same class of device and would be worse: its power key is
      // PMU-owned (input.power == PIN_UNASSIGNED), it is a native-USB S3 whose
      // console is USB Serial/JTAG, and its "off" is a PMU host shutdown whose only
      // wake sources are the PMU key / AC-in / RTC alarm — so a cabled boot with a
      // charging battery (isUsbConnected() reads the PMU charge state) would drop
      // the EN rail immediately and look like a boot loop to the user.
      break;
#else
      Storage.prepareForDeepSleep();
      powerManager.startDeepSleep(gpio);
      break;
#endif
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // First serial output only here to avoid timing inconsistencies for power button press duration verification
#ifdef SAMOS_PRODUCT
  LOG_DBG("MAIN", "Starting SamOS version " CROSSPOINT_VERSION " (based on RickyOS)");
#else
  LOG_DBG("MAIN", "Starting CrossPoint version " CROSSPOINT_VERSION);
#endif

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  // Only a verified deep-sleep wake may use the one-shot persisted flag.
  // Otherwise a stale flag could suppress the splash on a cold boot.
  const BootResume resume = isSilentReboot         ? BootResume::Silent
                            : isPersistedSleepWake ? BootResume::SplashlessWake
                                                   : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;
  bool needsWakeRefresh = false;

  const bool fontsReady = setupDisplayAndFonts(resume != BootResume::Splash,
                                               snapshotTarget == SilentRebootTarget::ReaderPreloadChineseFont);
  const bool postOtaBoot = otaPendingAtBoot && fontsReady && activityManager.goToPostOtaBoot(!recoveryFirmwareMode);

  if (!postOtaBoot) {
    switch (resume) {
      case BootResume::Silent:
        // Splash skipped: the routing block below picks the target activity; the
        // panel keeps showing the pre-reboot popup until that first paint lands.
        break;
      case BootResume::SplashlessWake:
        // One-shot flag: re-arm the splash for the next ordinary boot. Save
        // before any painting so a hang in the blocking paint path can't strand
        // us in a splashless-with-no-frame loop on the next boot.
        APP_STATE.showBootScreen = true;
        APP_STATE.saveToFile();
        if (Storage.exists(SLEEP_FRAME_FILE) && loadSleepFrameBuffer()) {
          if (gpio.deviceIsX3()) {
            // begin() clears the X3 controller RAM, so restore the saved frame as
            // the baseline for the first reader paint without refreshing the panel.
            renderer.cleanupGrayscaleWithFrameBuffer();
            allowFastInitialReaderRefresh = true;
          }
        } else {
          // Clean the retained sleep image as part of the first Home paint.
          needsWakeRefresh = true;
        }
        break;
      case BootResume::Splash:
        activityManager.goToBoot();
        break;
    }
  }

#ifndef SAMOS_PRODUCT
  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivityWith<SdFirmwareUpdateActivity>(/*recoveryMode=*/true);
  } else
#endif
      if (HalSystem::isRebootFromPanic()) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (postOtaBoot) {
    if (requiresOnboarding) {
      activityManager.replaceActivityWith<LanguageSelectActivity>(onboardingMode);
    } else {
      activityManager.goHome();
    }
  } else if (requiresOnboarding) {
    activityManager.replaceActivityWith<LanguageSelectActivity>(onboardingMode);
  } else if (resume == BootResume::Silent && snapshotTarget == SilentRebootTarget::ReaderPreloadChineseFont) {
#ifdef ENABLE_CHINESE_VERSION
    continueChineseFontInstall(snapshotFontPointSize);
#else
    activityManager.goHome();
#endif
  } else if (resume == BootResume::Silent &&
             (snapshotTarget == SilentRebootTarget::Reader ||
              snapshotTarget == SilentRebootTarget::ReaderSuppressFontPrompt) &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent && snapshotTarget == SilentRebootTarget::JoinNetwork) {
    activityManager.goToJoinNetwork();
  } else if (resume == BootResume::Silent && snapshotTarget == SilentRebootTarget::Settings) {
    // Back out of the WiFi rows and the user is where they left off, not on Home.
    activityManager.goToSettings();
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             mappedInputManager.isPressed(MappedInputManager::Button::Back) || APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
#ifdef SAMOS_PRODUCT
    // SamOS report #9: this one-shot override replaced Home's first-frame
    // FULL_REFRESH (v1.1) with HALF. On Metalio HALF resolves to the
    // BlackPulse/differential FAST sequence, which does not establish the
    // whole retained-sleep-frame replacement -- only the top clock band
    // appeared until the next key forced a redraw. Keep the wake first
    // frame a true FULL (stock fast LUT, 0xC4) so every Home block lands.
    if (needsWakeRefresh) renderer.requestNextRefresh(HalDisplay::FULL_REFRESH);
#else
    if (needsWakeRefresh) renderer.requestNextRefresh(HalDisplay::HALF_REFRESH);
#endif
    activityManager.goHome();
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    // Splashless wake leaves the retained sleep frame on the panel; without a
    // clean first paint the reader shows the previous screen's residue (A4
    // grayscale panels ghost worst). Mirror the Home branch's HALF refresh so
    // reader resume also clears the retained frame.
#ifdef SAMOS_PRODUCT
    if (needsWakeRefresh) renderer.requestNextRefresh(HalDisplay::FULL_REFRESH);
#else
    if (needsWakeRefresh) renderer.requestNextRefresh(HalDisplay::HALF_REFRESH);
#endif
    activityManager.goToReader(path, allowFastInitialReaderRefresh);
  }

  if (resume == BootResume::Silent) {
    if (postOtaBoot) {
      // Apply the queued Home replacement before waiting for its first physical paint.
      activityManager.loop();
    }
    // Block until the first paint physically completes. refreshDisplay()
    // waits on the panel BUSY pin so when this returns the user can see the
    // new activity. Without the wait, an edge captured by gpio.update()
    // during boot dispatches against an invisible Home and the default
    // selectorIndex=0 opens the most-recent book.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    gpio.update();
    delay(10);
    gpio.update();
  }

  // Ensure we're not still holding the power button before leaving setup
  waitForPowerRelease();
  allowSleepAt = millis() + 2000;
}

void loop() {
#ifdef SAMOS_STANDBY_DIAG
  standby_diag::dumpWhenAwake();
#endif
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;

#if FREEINK_CAP_TOUCH && FREEINK_DEVICE_READPICO
  if (sdFontReloadPending) {
    sdFontReloadPending = false;
    const unsigned long reloadStart = millis();
    LOG_DBG("MAIN", "Reloading SD font family after the network session");
    {
      // The independent render task shares the font maps and resident font objects.
      RenderLock lock;
      sdFontSystem.ensureLoaded(renderer);
    }
    LOG_DBG("MAIN", "SD font reload after network took %lu ms", millis() - reloadStart);
    activityManager.requestUpdate();
  }
#endif

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  mappedInputManager.update();
#if FREEINK_DEVICE_READPICO || defined(SAMOS_PRODUCT)
  // Cancel before any handler can wait for the framebuffer lock. SamOS needs
  // this too now that the Metalio reader pre-renders the next page at idle:
  // a touch-down must stop that build between elements instead of letting
  // the foreground turn wait on the render lock for it. These are
  // snapshot queries: they do not consume the gesture from its normal owner.
#if CROSSPOINT_EMULATED
  const bool physicalPress = gpio.wasAnyPressed();
#else
  const bool physicalPress = gpio.physicalPressedMask() != 0;
#endif
  if (mappedInputManager.wasAnyPressed() || mappedInputManager.wasAnyReleased()) {
    activityManager.cancelIdleRender("input", true);
  } else if (physicalPress) {
    activityManager.cancelIdleRender("key held", true);
  } else if (gpio.wasTouchActivity()) {
    activityManager.cancelIdleRender("touch", true);
  }
#endif
#if FREEINK_CAP_HAPTIC
  // At rest (Standby / power-off Sleep screen) a touch contact -- including
  // the bottom capacitive keys, which report as touch contacts -- must not
  // buzz: nothing on that screen answers the touch (SamOS v1.3 report).
  // Direct pulseHaptic() alerts (alarm / Pomodoro) are unaffected.
  if (!activityManager.atRestShowing()) {
    gpio.updateHapticFeedback(SETTINGS.hapticFeedbackLevel);
  }
#endif
  updateBluetoothLifecycle();

  static bool bluetoothWasConnected = false;
  const bool bluetoothConnected = bleinput::isConnected();
  if (bluetoothConnected != bluetoothWasConnected) {
    bluetoothWasConnected = bluetoothConnected;
    bleinput::logDiagnostics(bluetoothConnected ? "connected" : "disconnected");
    if (activityManager.isReaderActivity()) activityManager.requestUpdate();
  }

#if CROSSPOINT_CAP_SOUND_FEEDBACK
  SoundFeedback::update(SETTINGS.soundFeedbackLevel, gpio.physicalPressedMask());
#endif
#ifdef SAMOS_PRODUCT
  // Playlist advance / alert-tone resume while any page is in front.
  sam::SamAudio::instance().update();
  // Headphone media buttons (AVRCP via BT module UART): work on any
  // page, including while reading. Play/Pause respect current state
  // so a discrete PLAY report never pauses a playing track.
  switch (SamBtAudio::pollMediaKey()) {
    case SamBtAudio::MediaKey::PlayPause:
      sam::SamAudio::instance().togglePlayPause(sam::PauseReason::Avrcp);
      break;
    case SamBtAudio::MediaKey::Play:
      if (!sam::SamAudio::instance().isPlaying())
        sam::SamAudio::instance().togglePlayPause(sam::PauseReason::Avrcp);
      break;
    case SamBtAudio::MediaKey::Pause:
      if (sam::SamAudio::instance().isPlaying())
        sam::SamAudio::instance().togglePlayPause(sam::PauseReason::Avrcp);
      break;
    case SamBtAudio::MediaKey::Next:
      sam::SamAudio::instance().nextTrack(true);
      break;
    case SamBtAudio::MediaKey::Previous:
      sam::SamAudio::instance().previousTrack();
      break;
    case SamBtAudio::MediaKey::VolumeUp:
      sam::SamAudio::instance().volumeStep(1);
      break;
    case SamBtAudio::MediaKey::VolumeDown:
      sam::SamAudio::instance().volumeStep(-1);
      break;
    case SamBtAudio::MediaKey::None:
      break;
  }
#endif

  if (activityManager.requiresExclusiveStorageLoop()) {
    // USB Drive handed the raw SD card to the host. Do not run screenshots,
    // sleep, shortcuts, or normal navigation while its filesystem is detached.
    activityManager.loop();
    if (activityManager.preventAutoSleep()) {
      powerManager.setPowerSaving(false);
      delay(10);
    } else {
      // No host is active, so a slower loop is safe. The activity itself times
      // out the raw-storage handoff rather than entering deep sleep detached.
      powerManager.setPowerSaving(true);
      delay(50);
    }
    return;
  }

  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());
  halClock.update();

  renderer.setFadingFix(SETTINGS.fadingFix);

  // The ROM console does not depend on Arduino USB CDC's connection state.
  if ((Serial || FREEINK_LOG_TRANSPORT == FREEINK_LOG_TRANSPORT_ROM_PRINTF) && millis() - lastMemPrint >= 10000) {
    const auto heap = HalMemory::getInternalHeap();
    LOG_INF("MEM", "Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes", heap.freeBytes,
            heap.totalBytes, heap.minFreeBytes, heap.largestBlockBytes);
#ifdef BOARD_HAS_PSRAM
    const auto psram = HalMemory::getPsramHeap();
    LOG_INF("MEM", "PSRAM: Free: %zu bytes, Total: %zu bytes, Min Free: %zu bytes, MaxAlloc: %zu bytes",
            psram.freeBytes, psram.totalBytes, psram.minFreeBytes, psram.largestBlockBytes);
#endif
    if (bleinput::isRunning()) bleinput::logDiagnostics("running");
    lastMemPrint = millis();
  }

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  if (logSerial.available() > 0) {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        logSerial.write(buf, bufferSize);
        logSerial.printf("SCREENSHOT_END\n");
      }
    }
  }

  // Check for any real user activity (button, touch, or tilt).
  static unsigned long lastActivityTime = millis();
  if (mappedInputManager.wasAnyPressed() || mappedInputManager.wasAnyReleased() || gpio.wasTouchActivity() ||
      halTiltSensor.hadActivity()) {
    lastActivityTime = millis();         // Reset inactivity timer
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency on user activity
  }
#ifdef SAMOS_LEGACY_PRODUCT
  // Standby closes itself on a key press that woke its light sleep, which this loop
  // never saw as input: leaving Standby is activity, or idle would reopen it at once.
  static bool standbyWasShowing = false;
  const bool standbyShowingNow = activityManager.standbyShowing();
  if (standbyWasShowing && !standbyShowingNow) lastActivityTime = millis();
  standbyWasShowing = standbyShowingNow;
#endif
  // preventAutoSleep() is intentionally NOT folded into the activity check above:
  // it only short-circuits the deep-sleep timer below, not the inactivity clock
  // that drives auto-downclock. Standby (a clock face) wants deep sleep blocked
  // but still benefits from the framework dropping CPU to LOW_POWER_FREQ.

  if (wakePowerReleasePending && !gpio.isPressed(HalGPIO::BTN_POWER)) {
    wakePowerReleasePending = false;
    return;
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.isPressed(HalGPIO::BTN_DOWN)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  if (handleX4ProFrontlightDoubleClick()) return;

  const bool x4ProDoubleClickPwrLight = BoardConfig::isX4Pro() && SETTINGS.doubleClickPwrLight;

#if FREEINK_CAP_TOUCH
  mappedInputManager.setPowerConfirmClickFrame(false);
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::PWR_CONFIRM && x4ProDoubleClickPwrLight) {
    if (lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
      lastX4ProPowerClickAt = 0;
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
    // A release held too long to be a double-click candidate (but still within
    // the normal Confirm press duration) never reaches handleX4ProFrontlightDoubleClick's
    // click tracking above, so it needs its own Confirm check here.
    if (mappedInputManager.wasReleased(MappedInputManager::Button::Power) &&
        gpio.getPowerButtonHeldTime() > X4PRO_POWER_CLICK_MAX_HOLD_MS &&
        gpio.getPowerButtonHeldTime() <= SETTINGS.getPowerButtonDuration()) {
      mappedInputManager.setPowerConfirmClickFrame(true);
    }
  }
#endif

  // Same deferral for SLEEP: getPowerButtonDuration() drops to 10ms so a quick
  // tap sleeps the device, which otherwise fires on button-down and never lets
  // a second click land. Sleep only once the double-click window has passed.
  if (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP && x4ProDoubleClickPwrLight &&
      lastX4ProPowerClickAt != 0 && millis() - lastX4ProPowerClickAt > X4PRO_POWER_DOUBLE_CLICK_MS) {
    lastX4ProPowerClickAt = 0;
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

#ifdef SAMOS_LEGACY_PRODUCT
  // SamOS power model: Standby keeps the device on (the page under it stays in
  // memory, the clock light-sleeps between minutes); power-off is the PMU cut, whose
  // only way back is holding the side key. Standby asks for the power-off itself
  // once it has run for the auto power-off time.
  if (activityManager.consumePowerOffRequest()) {
    LOG_DBG("SLP", "Standby ran its auto power-off time");
    enterDeepSleep(true);
    return;
  }
  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
  if (sleepTimeoutMs > 0 && !activityManager.preventAutoSleep() && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-standby after %lu ms of inactivity", sleepTimeoutMs);
    STANDBY_DIAG("auto-standby after %lus idle", sleepTimeoutMs / 1000);
    activityManager.openStandby();
    lastActivityTime = millis();
    return;
  }
#else
  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
  if (sleepTimeoutMs > 0 && !activityManager.preventAutoSleep() && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }
#endif

  // A hold that woke the device must be released before it can count as a new
  // in-app long press. Otherwise a user who keeps holding after wake would put
  // the device straight back to sleep once allowSleepAt expires.
  static bool powerReleasedSinceWake = false;
  if (!gpio.isPressed(HalGPIO::BTN_POWER)) powerReleasedSinceWake = true;

  // On X4 Pro with SLEEP, a press still within the click window is a
  // double-click candidate — let it be released and evaluated above instead
  // of sleeping on button-down.
  const bool x4ProAwaitingClickWindow = x4ProDoubleClickPwrLight &&
                                        SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP &&
                                        gpio.getPowerButtonHeldTime() <= X4PRO_POWER_CLICK_MAX_HOLD_MS;

#ifdef SAMOS_LEGACY_PRODUCT
  // Side key: a short press toggles Standby, a hold powers off (the same hold turns
  // the device back on). The PMU reports the key over the I2C bus it shares with
  // touch, and a failed poll reads as released: a release only counts after the key
  // has read up for kSideKeyReleaseMs, so a hold is not split into short presses.
  // The press that powered the device on is ignored until it is really let go.
  {
    constexpr unsigned long kSideKeyReleaseMs = 200;
    static bool keyDown = false;
    static bool holdHandled = false;
    static bool wakePressPending = true;  // the key may still be held from power-on
    static unsigned long pressedAt = 0;
    static unsigned long lastDownAt = 0;
    const unsigned long now = millis();
    const bool rawDown = gpio.isPressed(HalGPIO::BTN_POWER) && !gpio.isPressed(HalGPIO::BTN_DOWN);
    if (rawDown) {
      if (!keyDown) {
        keyDown = true;
        pressedAt = now;
        holdHandled = false;
      }
      lastDownAt = now;
      if (!wakePressPending && !holdHandled && now >= allowSleepAt && now - pressedAt >= SAM_POWER_OFF_HOLD_MS) {
        holdHandled = true;
        LOG_DBG("MAIN", "Side key held %lums, powering off", now - pressedAt);
        enterDeepSleep();
        return;
      }
    } else if (keyDown && now - lastDownAt >= kSideKeyReleaseMs) {
      keyDown = false;
      const bool wakePress = wakePressPending;
      wakePressPending = false;
      if (!wakePress && !holdHandled && now >= allowSleepAt) {
        lastActivityTime = now;
        STANDBY_DIAG("side key short press (%lums), standby=%d", lastDownAt - pressedAt,
                     activityManager.standbyShowing());
#ifdef SAMOS_PRODUCT
        // Short press runs the assigned action (Settings -> System -> Keys);
        // only Standby toggles here. Every other action was already
        // dispatched on the release edge via MappedInputManager / the global
        // key-action checks below. The long hold above always powers off and
        // is not customisable. With a non-Standby assignment, Standby is
        // still reachable from Apps, the auto-standby timeout, or any other
        // key assigned Standby.
        // Waking is not customisable either: in Standby the power key always
        // wakes, whatever the short press is assigned to — back to the book
        // if Standby was opened over the reader, otherwise straight to Home
        // (closeStandby decides) — otherwise a reassigned key left the rest
        // picture flashing with no way in (v1.8 report). The return below
        // swallows this release, so the assigned action cannot also fire on
        // the wake press.
        if (activityManager.standbyShowing()) {
          activityManager.closeStandby();
        } else if (SETTINGS.samKeyPowerShort == CrossPointSettings::SAM_KEY_STANDBY) {
          activityManager.openStandby();
        }
#else
        if (activityManager.standbyShowing()) {
          activityManager.closeStandby();
        } else {
          activityManager.openStandby();
        }
#endif
        return;
      }
    } else if (!keyDown) {
      wakePressPending = false;  // booted without the key held
    }
#if CROSSPOINT_EMULATED == 0
    HalPowerManager::setSideKeyBusy(keyDown);
#endif
  }
#endif
#if defined(SAMOS_PRODUCT) && defined(SAMOS_LEGACY_PRODUCT)
  // Global physical-key actions with no logical button (Settings -> System
  // -> Keys). Logical-button actions dispatch inside MappedInputManager and
  // Home through wasHomeGesture(); refresh joins the forced-refresh check
  // below. Power + Standby is excluded here: the debounced side-key path
  // above owns it, so a wake press can never double-toggle.
  if (mappedInputManager.wasSamKeyActionReleased(CrossPointSettings::SAM_KEY_STANDBY)) {
    lastActivityTime = millis();
    if (activityManager.standbyShowing()) {
      activityManager.closeStandby();
    } else {
      activityManager.openStandby();
    }
    return;
  }
  // Standby blocks the Home gesture; a Home-assigned key wakes straight to
  // Home even over the reader (wakeToHome: closeStandby replaces with a
  // fresh Home, full redraw, instead of popping back to the book).
  if (activityManager.standbyShowing() &&
      mappedInputManager.wasSamKeyActionReleased(CrossPointSettings::SAM_KEY_HOME)) {
    lastActivityTime = millis();
    activityManager.closeStandby(/*wakeToHome=*/true);
    return;
  }
  if (mappedInputManager.wasSamKeyActionReleased(CrossPointSettings::SAM_KEY_VOLUME_UP)) {
    sam::SamAudio::instance().volumeStep(+1);
  }
  if (mappedInputManager.wasSamKeyActionReleased(CrossPointSettings::SAM_KEY_VOLUME_DOWN)) {
    sam::SamAudio::instance().volumeStep(-1);
  }
#endif
  if (!kSamPowerModel && !x4ProAwaitingClickWindow && powerReleasedSinceWake && millis() >= allowSleepAt &&
      gpio.isPressed(HalGPIO::BTN_POWER) && gpio.getPowerButtonHeldTime() > SETTINGS.getPowerButtonDuration()) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;
    }
    LOG_DBG("MAIN", "Power button held %lums, sleeping", gpio.getPowerButtonHeldTime());
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

#if FREEINK_DEVICE_PAPERMONO
  // Paper Mono reports the PMIC power button as a one-tick click, so the held
  // path above cannot fire. With the default Ignore action, retain the normal
  // power-button meaning and shut down; explicit alternate bindings still win.
  if ((SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP ||
       SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::IGNORE) &&
      millis() >= allowSleepAt && mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    enterDeepSleep();
    return;
  }
#endif

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  // At rest the bottom touch keys must not act either: a Home-key double-tap
  // (frontlight) or long-press (refresh) in Standby did nothing visible but
  // flip state behind the standby picture. The side key still leaves Standby
  // through the paths above.
  if (!activityManager.atRestShowing() &&
      mappedInputManager.homeButtonAction() == HomeButtonAction::ToggleFrontlight) {
    toggleFrontlight();
  }
  if (!activityManager.atRestShowing() &&
      (mappedInputManager.homeButtonAction() == HomeButtonAction::Refresh ||
#ifdef SAMOS_PRODUCT
       mappedInputManager.wasSamKeyActionReleased(CrossPointSettings::SAM_KEY_REFRESH) ||
#endif
       (SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
        mappedInputManager.wasReleased(MappedInputManager::Button::Power)))) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  // Not while reading: there a repaint is a full page re-render (visible
  // flash, the AA pass re-running, and a frontlight dip under the refresh
  // load); the reader's status bar picks the charging state up on the next
  // page turn instead.
  if (gpio.wasUsbStateChanged() && !activityManager.isReaderActivity()) {
    activityManager.requestUpdate();
  }
#ifndef CROSSPOINT_EMULATED
  if (gpio.wasInputModalityChanged() && gpio.hasTouch() && UITheme::getInstance().hasMainTabs() &&
      !activityManager.isReaderActivity()) {
    activityManager.requestUpdate();
  }
#endif

  const unsigned long activityStartTime = millis();
  const bool readerWasActive = activityManager.isReaderActivity();
  activityManager.loop();
  updateBluetoothLifecycle();
  const bool readerIsActive = activityManager.isReaderActivity();
  const unsigned long activityDuration = millis() - activityStartTime;

  if (readerWasActive && !readerIsActive) {
    if (!READING_STATS.saveToFile()) {
      LOG_ERR("RST", "Failed to save reading stats after reader exit");
    }
    if (!ACHIEVEMENTS.saveToFile()) {
      LOG_ERR("ACH", "Failed to save achievements after reader exit");
    }
  } else if (readerIsActive && (millis() - lastActivityTime) >= READING_STATS_CHECKPOINT_IDLE_MS &&
             !activityManager.skipLoopDelay() && !activityManager.preventAutoSleep() &&
             READING_STATS.shouldSaveCheckpoint()) {
    activityManager.cancelIdleRender("stats checkpoint", true);
    RenderLock lock;
    if (!READING_STATS.saveToFile()) {
      LOG_ERR("RST", "Failed to save idle reading checkpoint");
    }
  }

  const unsigned long loopDuration = millis() - loopStartTime;
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  bool skipLoopDelay = false;
  {
    RenderLock lock(RenderLock::Mode::Try);
    if (!lock.ownsLock()) {
      // Let rendering advance without treating lock contention as idle.
      delay(10);
      return;
    }
    skipLoopDelay = activityManager.skipLoopDelay();
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (skipLoopDelay) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    yield();                             // Give FreeRTOS a chance to run tasks, but return immediately
#ifdef SAMOS_PRODUCT
  } else if (sam::SamAudio::instance().busyForSleep()) {
    // Playing/recording (v3.36): never idle-downclock under the
    // audio task -- decode + SD + I2S DMA margin is ~64 ms, and the
    // 80 MHz drop amplified early-playback instability on device.
    powerManager.setPowerSaving(false);
    delay(10);
#endif
  } else {
    if (millis() - lastActivityTime >= HalPowerManager::IDLE_POWER_SAVING_MS) {
      powerManager.setPowerSaving(true);
      // Sleep in short slices and wake the poll as soon as a button contact closes.
      // InputManager commits a press only when two consecutive polls agree, so a
      // press shorter than one 50 ms sleep could land in a single sample and be lost.
      const unsigned long idleStart = millis();
      // Reading is the latency-sensitive idle: the next input is a page-turn
      // tap after seconds of stillness. Slice at 5 ms there (touch IRQ breaks
      // the slice via rawInputActive, so worst-case wake is one slice: 10 ->
      // 5 ms, avg 5 -> 2.5 ms); other screens keep the 10 ms power slice.
      const unsigned long idleSliceMs = activityManager.isReaderActivity() ? 5 : 10;
      while (millis() - idleStart < 50) {
        delay(idleSliceMs);
        if (gpio.rawInputActive()) break;
      }
    } else {
      // Short delay to prevent tight loop while still being responsive
      delay(10);
    }
  }
}
