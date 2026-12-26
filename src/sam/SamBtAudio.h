#pragma once
#include <cctype>
#include <cstdint>

// SamOS Bluetooth-headphone service (v3.12, scan flow fixed v3.13):
// drives the external Bluetooth-audio module on UART2 (TX=GPIO48,
// RX=GPIO47, 115200) with the vendor AT protocol (stock
// CloudZao/Metalio-E-INK4 bluetooth_screen/bluetooth_uart behaviour):
//   mode 2 (headphone transmit): AT+TX=1, 700 ms, AT+MODE=2, then wait
//            for the module's "SET MODE 2" echo -- stock only enables
//            its scan button on that echo, so AT+INQUIRING must not be
//            sent in the same instant as AT+MODE=2
//   scan:    AT+INQUIRING -> INQUIRING START, "AT+BT:<12-hex
//            address><name>" lines, terminated by INQ COMPLETE
//   connect: AT+CONNECT=<address> -> CONNECTING / CONNECT SUCCESS /
//            CONNECT TIMEOUT; on success AT+BTSCO=0, 200 ms, AT+PP=1
//   mode 1 (speaker/mic, restore): AT+RX=2, 700 ms, AT+MODE=1, wait
//            for the "SET MODE 1" echo before releasing ownership
// Every AT sequence first re-asserts UART2 begin(): freeink-sdk's own
// HardwareSerial(2) is begun/ended on audio acquire/release, unlike
// stock's boot-once SimpleUart, so the driver may be gone (or at the
// SDK's 256-byte RX buffer) when a scan starts. All commands and raw
// reply lines are logged as [BT] tx/rx for on-device diagnosis.
// The module sits on the I2S path, so once a headphone is connected the
// existing SamAudio I2S output is routed to it by the module itself; no
// audio-path change is needed here.
//
// This is completely separate from the BLE page turner (BleInput, ESP32
// internal NimBLE) and from the pull-down Bluetooth switch: different
// radio, different pins, no shared state.
//
// Integration: freeink-sdk checks the weak hook samBtAudioOwnsMode();
// while headphone mode is active it skips the AT+MODE=1 setup, UART2
// re-begin/end, and keeps the speaker PA off.
//
// Threading: startPairing()/connectAt()/disconnect() are meant to be
// called from the UI/main task; they only queue work for the internal
// worker task and never block on the 700 ms vendor delays. Getters may
// be called from any task. Returned const char* pointers reference
// internal buffers (or string literals): copy/render them promptly, a
// later scan/connect may rewrite them. They are never nullptr.
namespace SamBtAudio {

// Headphone media-button (AVRCP) event reported by the module over
// UART while connected. Stock firmware parses no such event (its
// handle_response_line only knows mode/scan/connect lines and posts
// anything else as status text). On-device evidence (v3.19 pairing
// page RX: line, 2026-12-21): the user's single-button headphone
// reports "AT+AVRCP=2" on one press and "AT+AVRCP=3" on the next --
// the module alternates the play/pause codes itself, so BOTH codes
// mean "toggle play/pause" here (main.cpp toggles by current
// SamAudio state: playing -> pause, paused/stopped -> resume/play).
// A quick double-tap reports "AT+AVRCP=5" = next track (main.cpp
// nextTrack(userInitiated): playing -> next keeps playing, paused
// -> cue next without auto-playing).
// Any other numeric AVRCP code is not a key we act on: it stays in
// the [BT] rx log / pairing-page RX: line only, never a misfire.
// The v3.19 common token spellings stay accepted as a fallback for
// other headphones. Every raw line is logged as [BT] rx.
enum class MediaKey : uint8_t { None, PlayPause, Play, Pause, Next, Previous, VolumeUp, VolumeDown };
// Returns and clears the pending media key (None when no press).
MediaKey pollMediaKey();

namespace detail {
// Case-insensitive substring search (ASCII); nullptr when absent.
inline const char* findTokenCI(const char* haystack, const char* needle) {
  if (!haystack || !needle || !*needle) return nullptr;
  for (const char* h = haystack; *h; ++h) {
    const char* a = h;
    const char* b = needle;
    while (*a && *b &&
           std::toupper(static_cast<unsigned char>(*a)) == std::toupper(static_cast<unsigned char>(*b))) {
      ++a;
      ++b;
    }
    if (!*b) return h;
  }
  return nullptr;
}
inline bool hasTokenCI(const char* line, const char* token) { return findTokenCI(line, token) != nullptr; }
}  // namespace detail

// Pure line -> media-key parser (host-tested in
// test/sam_bt_media_key). No heap, no state. CONNECT lines never
// parse as a button. A numeric "AVRCP=<code>" (case-insensitive,
// spaces tolerated around '=') decides by the exact whole code:
// 2 and 3 toggle play/pause, 5 is next track, every other code
// (incl. 20/23/32/50 -- no prefix matching) and trailing junk is
// None, and token spellings on such a line are not consulted.
inline MediaKey parseMediaKeyLine(const char* line) {
  if (!line || !*line) return MediaKey::None;
  if (detail::hasTokenCI(line, "CONNECT")) return MediaKey::None;
  if (const char* avrcp = detail::findTokenCI(line, "AVRCP")) {
    const char* p = avrcp + 5;  // strlen("AVRCP")
    while (*p == ' ' || *p == '\t') ++p;
    if (*p == '=' || *p == ':') {
      ++p;
      while (*p == ' ' || *p == '\t') ++p;
      if (*p >= '0' && *p <= '9') {
        int code = 0;
        while (*p >= '0' && *p <= '9') {
          if (code < 1000) code = code * 10 + (*p - '0');
          ++p;
        }
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p != '\0') return MediaKey::None;  // trailing junk: do not guess
        if (code == 2 || code == 3) return MediaKey::PlayPause;
        if (code == 5) return MediaKey::Next;
        return MediaKey::None;
      }
    }
    // "AVRCP" without a numeric code: fall through to token spellings.
  }
  auto has = [line](const char* token) { return detail::hasTokenCI(line, token); };
  if (has("PLAY PAUSE") || has("PLAYPAUSE") || has("PLAY/PAUSE") || has("PLAY_PAUSE") || has("PLAY-PAUSE") ||
      has("PAUSE/PLAY") || has("TOGGLE")) {
    return MediaKey::PlayPause;
  }
  if (has("NEXT") || has("FORWARD") || has("SKIP") || has("FWD")) return MediaKey::Next;
  if (has("PREV") || has("BACKWARD") || has("REWIND") || has("BWD")) return MediaKey::Previous;
  if (has("VOLUME UP") || has("VOL UP") || has("VOL+") || has("VOLUME+") || has("VOL_UP")) {
    return MediaKey::VolumeUp;
  }
  if (has("VOLUME DOWN") || has("VOL DOWN") || has("VOL-") || has("VOLUME-") || has("VOL_DOWN")) {
    return MediaKey::VolumeDown;
  }
  if (has("PAUSE") || has("STOP")) return MediaKey::Pause;
  if (has("PLAY") && !has("DISPLAY")) return MediaKey::Play;
  return MediaKey::None;
}

// Link-drop line detection (v3.20, host-tested): v3.19 only matched
// the exact uppercase "DISCONNECTED", so any other vendor spelling
// left state stuck at Connected forever -- ensureSpeakerRoute then
// trusted the stale link and playback kept dying into the dead
// headphone path. Any case-insensitive "DISCONNECT" counts
// (DISCONNECTED / DISCONNECT / AT+DISCONNECT ...). Device-list lines
// (AT+BT:...) are handled before this is consulted, so a headphone
// named "...Disconnect..." in a scan cannot trip it.
inline bool isDisconnectLine(const char* line) { return detail::hasTokenCI(line, "DISCONNECT"); }

// Late link-event grace (v3.24, host-tested): stock firmware does
// not parse DISCONNECT at all (bluetooth_uart.cc handle_response_line
// posts it as status text) and has no auto-reconnect, so a stale or
// per-profile DISCONNECT/TIMEOUT line queued from the previous
// attempt can never disturb a live link there. SamOS added finite
// auto-recovery, and on device a headphone that was already
// connected kept "reconnecting" until the reconnect sequence's cold
// reset / mode switch killed the live link for real. A disconnect
// or timeout line arriving within this window after CONNECT SUCCESS
// is treated as such a late line and ignored; a drop after the
// window is genuine and runs the finite recovery episode. CONNECT
// SUCCESS also cancels every recovery schedule/budget immediately
// (no unstable-window carry-over), so nothing is left to fire
// while connected.
inline constexpr uint32_t kLateLinkEventGraceMs = 0;
inline constexpr bool ignoreLateLinkEvent(bool, uint32_t) { return false; }  // v3.26: never ignore

// Manual-only policy (v3.24, user decision): no boot auto-connect,
// no music-page auto-connect, no auto-reconnect, no auto-rescan.
// The user taps a saved headphone or 重新掃描; failure shows
// 連線失敗 and stops. Since v3.37 a saved tap is scan-first: it
// runs INQUIRING and waits out the scan period for the headphone
// to reconnect by itself (stable on device, unlike the old direct
// AT+CONNECT from the tap), then falls back to exactly one bare
// AT+CONNECT; that attempt's failure also just stops. The
// reconnect loop kept breaking a working link on device, so
// stability wins over automatic recovery -- stock likewise has
// no auto-reconnect.
// kMaxReconnectAttempts stays as the host-tested policy constant.
inline constexpr int kMaxReconnectAttempts = 0;
inline constexpr uint32_t reconnectDelayMs(int attempt) {  // unused: no auto-reconnect
  return attempt <= 1 ? 1500 : attempt == 2 ? 3000 : attempt == 3 ? 6000 : attempt == 4 ? 12000 : 24000;
}
inline constexpr uint32_t kRecoveryRescanDelayMs = 15000;

// UI status wording (v3.22, host-tested). A dropped link waiting out
// its reconnect backoff is 已斷線・重連中, never 連線中: on device the
// pairing/music pages showed 連線中/掃描中 while the step line said
// 斷線:等待自動重連, so a dead link looked alive. An actively running
// recovery attempt is 重連中; an exhausted episode is 重連失敗 (manual
// tap/scan still available), not a stale 連線逾時/選擇耳機.
inline const char* linkStatusText(bool connected, bool scanning, bool recoveryWaiting,
                                  bool recoveryActive, bool recoveryFailed, bool connecting,
                                  bool scanned, bool hasDevices, bool moduleNoResponse,
                                  bool timedOut) {
  if (connected) return "已連線";
  if (scanning) return "掃描中";
  if (recoveryWaiting) return "已斷線・重連中";
  if (recoveryActive) return "重連中";
  if (recoveryFailed) return "連線失敗";
  if (connecting) return "連線中";
  if (scanned) {
    if (moduleNoResponse) return "模組無回應";
    return hasDevices ? "選擇耳機" : "找不到裝置";
  }
  return timedOut ? "連線逾時" : "未連線";
}

// True after CONNECT SUCCESS (and the music-mode commands were sent),
// until disconnect() or a module-reported link drop.
bool connected();
// True while an auto-recovery episode (reconnect backoff / auto
// rescan) or a connection attempt is in progress, including a
// saved tap waiting out its INQUIRING period (v3.37). Playback
// must not cancel this by restoring speaker mode on its own; only
// an explicit user play press (ensureSpeakerRoute) or manual
// disconnect does.
bool recovering();
// True while headphone mode 2 ownership is held (speaker PA off),
// connected or not.
bool headphoneRouteActive();
// CONNECT SUCCESS counter (same value as Diagnostics).
uint32_t connectGeneration();
// Playback ran healthily (>5 s): clears the repeated-force-restore
// escalation counter in ensureSpeakerRoute.
void notePlaybackOk();
// True while a scan or a connection attempt is in progress.
bool pairing();
// True only while actually scanning (INQUIRING), not while connecting
// or waiting to reconnect -- the pairing page must not label a
// dropped link 掃描中 (v3.22).
bool scanning();
// Name of the connected (or connecting) headphone, "" when none.
const char* deviceName();
// Short Traditional-Chinese status for the UI: 未連線 / 掃描中 /
// 選擇耳機 / 找不到裝置 / 連線中 / 已連線 / 已斷線・重連中 / 重連中 /
// 連線失敗 / 連線逾時.
const char* statusText();

// Switch the module to headphone mode 2 and scan. Clears the previous
// device list. Ignored while a scan or a connection attempt is in
// progress (a rescan tap mid-scan must not overwrite the queued
// command or restart the mode sequence under the running scan).
// If the module never echoes SET MODE 2 (one full retry of the mode
// sequence), AT+INQUIRING is NOT sent blind: statusText() reports
// 模組無回應, distinct from 找不到裝置, and mode 1 is restored.
void startPairing();
// Leave the pairing page: unless a headphone is connected, an
// auto-recovery episode is running (v3.20: leaving the page must not
// cancel reconnect/rescan), or a saved tap is waiting out its
// INQUIRING period (v3.37), restore mode 1 (speaker/mic, PA back on)
// and clear headphone-mode ownership. A scan that ends with zero
// devices, times out, or gets no module response restores mode 1 by
// itself as well; v3.13 left enteredMode2 set forever after a failed
// scan, so the speaker PA stayed off and every rescan re-ran the
// mode switch.
void leavePairing();
// Manual disconnect: switch back to mode 1 (speaker/mic restored)
// and clear all state, including the scanned list, the recovery
// episode and the remembered target (no auto-reconnect after an
// explicit disconnect). No-op if headphone mode was never entered
// this boot and no recovery is pending.
void disconnect();

// Headphone call/music SCO routing (stock call_mode_task /
// music_mode_task): music mode (AT+BTSCO=0, AT+PP=1) is A2DP-only --
// the module does not feed a microphone path in that state, so
// Xiaozhi heard only a stale first word then silence. Call mode
// (AT+PP=1, AT+BTSCO=1) opens the SCO channel carrying headphone
// mic + speaker. Blocks until the AT sequence is sent (bounded);
// no-op returning false when no headphone is connected.
bool setCallMode(bool call);
bool callMode();

// Playback-route guard (v3.19, reworked v3.20): true when audio
// output is usable -- headphone connected (module routes I2S to
// it), or headphone mode was never entered / mode 1 was confirmed
// restored. Otherwise (dropped/reconnecting/scanning, or a previous
// restore whose SET MODE 1 echo never arrived) this cancels any
// recovery episode, restores mode 1 and blocks (bounded ~6 s) until
// the restore sequence has run, so pressing play after a disconnect
// plays on speaker instead of into the dead headphone path.
// force=true (playback just instant-ended, so the route is suspect
// even if state still says Connected) restores speaker mode even
// over a supposedly live link, and re-runs the restore even if a
// previous one already cleared ownership without an echo -- v3.19
// returned true immediately in both cases, so a missed echo or a
// stale Connected wedged playback paused forever. A second forced
// restore without healthy playback in between escalates to the
// stock MAIN_PWR cold reset before re-applying mode 1.
// overConnected=true (v3.36) is only for the proven fake link: the
// user pressed play after an abnormal end, the I2S bus was rebuilt
// under the same connect generation, and prime/write failed again,
// so Connected is stale and speaker mode is restored over it. Never
// pass it on a first attempt -- that killed live links in v3.26.
bool ensureSpeakerRoute(bool force = false, bool overConnected = false);
// millis() of the latest module DISCONNECT line that dropped a
// Connected/Connecting link, 0 = none this boot (v3.36 pause-reason
// diagnostics: a playback end right after this is a disconnect, not
// an I2S clock timeout).
uint32_t lastDisconnectMs();

// Saved (paired) headphones (v3.20): persisted on SD at
// /samos/bt_headphones.tsv (addr TAB name per line, most recently
// connected first, max 8), so reflashing keeps them. A headphone is
// saved only after a successful CONNECT, moved to the front on each
// success. autoConnectSaved() starts the same scan-first attempt
// as connectSavedAt(0) for the most recent one. Returns false when
// there is nothing saved or a link/episode is already in progress.
// On CONNECT SUCCESS an empty/placeholder target name is filled by
// reverse-looking the address up in this SD list, including a
// headphone that reconnected by itself during a scan (v3.37).
int savedCount();
const char* savedNameAt(int i);
const char* savedAddrAt(int i);
// Address of the current connecting/connected target, "" when none.
const char* deviceAddr();
bool autoConnectSaved();
// Re-read the saved list from SD and merge it into memory (v3.21):
// the first load may run before the SD card is ready, which used to
// latch an empty list for the whole boot and the pairing page then
// showed no paired headphone. Safe to call on pairing-page entry.
void refreshSaved();
// Connect saved headphone i, scan-first (v3.37): mode 2 +
// INQUIRING with the saved target remembered, waiting out the
// scan period for the headphone to reconnect by itself; only if
// the scan ends (INQ COMPLETE / scan watchdog) without a CONNECT
// SUCCESS does it send one bare AT+CONNECT (mode 2 is already
// echo-confirmed, so no mode sequence is re-sent), and that
// attempt's failure shows 連線失敗 and stops -- no retry, no
// rescan, no auto-reconnect. A tap overrides an in-progress
// scan/recovery/connect attempt (v3.21: tapping a saved headphone
// used to be rejected while scanning). False only when i is out
// of range; already connected to that headphone returns true.
bool connectSavedAt(int i);
// Forget saved headphone i (persisted immediately). Forgetting the
// currently connected/recovering headphone disconnects it first.
bool forgetSavedAt(int i);

// Devices found by the latest scan (deduplicated by address, max 16).
int deviceCount();
const char* deviceAddrAt(int i);
// Name of scanned device i, "" when i is out of range.
const char* deviceNameAt(int i);
// Connect to scanned device i; ignored when i is out of range, while
// already connected, or while another attempt is in progress. When
// mode 1 was restored after the scan, the mode-2 switch runs first.
void connectAt(int i);

// One-photo scan diagnostics for the pairing page (v3.14): everything
// needed to tell "module never answered" from "module scanned and
// found nothing" from "device lines arrived but did not parse",
// without a serial log. Counters describe the latest scan attempt.
struct Diagnostics {
  const char* endReason = "尚未掃描";  // 掃描中 / INQ COMPLETE / watchdog逾時 / 模組無回應 / 已取消
  uint32_t scanElapsedMs = 0;          // latest scan, start to end (live while scanning)
  bool mode2Echo = false;              // SET MODE 2 echo received
  int32_t mode2EchoMs = -1;            // ms from AT+MODE=2 to the echo, -1 = none
  bool inquiringStart = false;         // INQUIRING START received
  bool uartDriverInstalled = false;    // operator bool after the last begin()
  uint32_t rxLines = 0;                // non-empty RX lines during the scan
  uint32_t deviceParsed = 0;           // AT+BT lines accepted as devices
  uint32_t deviceDropped = 0;          // AT+BT lines rejected / list full
  uint32_t scanCount = 0;              // scans started this boot
  bool moduleNoResponse = false;       // last scan: no SET MODE 2 echo after retry
  // Module power/enable state (v3.15): TCA9555 output readback sampled
  // at scan start / after a power cycle / after mode-1 restore, plus
  // live UART pad levels. MAIN_PWR (P0.6) is the external BT chip's
  // supply rail; PA (P0.4) the speaker amp; AMP_SELECT (P0.1) low
  // routes the ESP32 I2S path. RX pad idle-high = module TX alive (or
  // the stock RX pull-up); stuck low = module holding the line / dead.
  bool expanderReadOk = false;         // TCA9555 output readback succeeded
  bool mainPwrOn = false;              // MAIN_PWR level at last sample
  bool paOn = false;                   // PA level at last sample
  bool ampSelectEsp = false;           // AMP_SELECT low (ESP32 path)
  bool bootColdReset = false;          // begin() cold-reset MAIN_PWR this boot
  uint32_t powerCycleCount = 0;        // MAIN_PWR hardware cycles this boot
  int rxPinLevel = -1;                 // GPIO47 pad level, -1 = not started
  int txPinLevel = -1;                 // GPIO48 pad level, -1 = not started
  // v3.19: latest raw module RX line (sanitized), shown on the pairing
  // page so a headphone-button press can be photographed and the exact
  // AVRCP spelling read off the screen -- no serial log needed.
  const char* lastRxLine = "";
  // Increments on every CONNECT SUCCESS. The pairing page records it
  // on entry and auto-returns to the music face whenever it changes,
  // so a connection that only succeeds after several retries (or an
  // auto-reconnect after a drop) returns too, not just first-try.
  uint32_t connectGeneration = 0;
  uint32_t connectAttempts = 0;  // retries used for the current target
  // v3.21: current state-machine step in plain words (準備掃描 /
  // 模式2切換 / 模組冷重置 / 直連等待 / 重連等待 / 自動再掃 /
  // 恢復喇叭 ...), shown on the pairing page so one photo says
  // exactly where it is stuck.
  const char* step = "待機";
  uint32_t stepElapsedMs = 0;  // ms in the current step (v3.23)
};
Diagnostics diagnostics();

}  // namespace SamBtAudio
