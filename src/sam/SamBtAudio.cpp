#ifdef SAMOS_PRODUCT
#include "SamBtAudio.h"

#include <HalStorage.h>
#include <HardwareSerial.h>
#include <Logging.h>
#include <MetalioEink4Board.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>

// Vendor protocol evidence: stock CloudZao/Metalio-E-INK4
// (main/display/screen/bluetooth_screen/{bluetooth_screen,bluetooth_uart}.cc,
// main/boards/common/audio/SimpleUart.hpp,
// main/boards/metalio-e-ink-4/{config.h,periph/metalio_board_periph.cc}).
// UART2 TX=GPIO48 RX=GPIO47 at 115200 8N1, RX buffer 1024, begun once at
// boot in stock and never ended; mode 1 applied at boot. Mode 2 =
// AT+TX=1, 700 ms, AT+MODE=2, and stock only enables its scan button
// after the module echoes "SET MODE 2" (Bluetooth_active_mode is set by
// that echo; Bluetooth_on_scan_clicked refuses to scan before it), so
// AT+INQUIRING is never sent in the same instant as AT+MODE=2. Scan =
// AT+INQUIRING -> "INQUIRING START", device lines
// "AT+BT:<12-hex address><name>", "INQ COMPLETE" ends it; stock has no
// scan timeout and no disconnect/stop-scan AT command. Connect =
// AT+CONNECT=<address> answering CONNECTING / CONNECT SUCCESS /
// CONNECT TIMEOUT; music mode after success = AT+BTSCO=0, 200 ms,
// AT+PP=1; mode 1 (speaker/mic) = AT+RX=2, 700 ms, AT+MODE=1, echoed
// "SET MODE 1" (the same setup freeink-sdk's acquireAudio sends).
//
// Power evidence (v3.15): the module has no ESP32 GPIO enable/reset;
// its supply is the MAIN_PWR rail (TCA9555 P0.6, shared with the 4G
// module), PA is P0.4 and PA_SWITCH/AMP_SELECT P0.1 (low = ESP32).
// Boot sequence (stock HEAD d12f481, re-read 2026-12-21):
// MAIN_PWR on, UART2 TX48/RX47 115200 begun once and never ended,
// then ApplyDefaultMode AT+RX=2/700 ms/AT+MODE=1. The TCA9555
// latch keeps the chip powered across ESP32 soft resets, so a
// polluted AT state can survive a reboot; SamOS therefore
// cold-resets the rail at boot (freeink-sdk) and, since v3.21,
// before a scan/connect whenever the module state is suspect.
//
// SamOS difference that matters: freeink-sdk owns a second
// HardwareSerial(2) and begins/ends UART2 on audio acquire/release
// (default 256-byte RX buffer), so this file must re-assert begin()
// before every AT sequence and claim mode ownership before the first
// AT byte, or a release in between deletes the UART driver under us
// and AT writes silently go nowhere.
//
// One worker task owns the UART (all writes and reads), so AT sequences
// with their 700 ms vendor delay never block the UI and RX lines are
// parsed in exactly one place. Shared state is fixed-size (no heap
// after task/mutex creation, per the RAM budget) and mutex-guarded.
namespace {

constexpr int kUartTxPin = 48;
constexpr int kUartRxPin = 47;
constexpr int kMaxDevices = 16;
constexpr size_t kNameBytes = 49;   // incl. NUL; UTF-8 names truncated safely
constexpr size_t kAddrBytes = 13;   // 12 hex chars + NUL
constexpr size_t kLineBytes = 192;  // longest module line we accept
// Watchdogs only: the module reports CONNECT TIMEOUT itself and ends
// scans with INQ COMPLETE (stock waits indefinitely), but a wedged
// module must not leave the UI in 掃描中/連線中 forever. These are
// inactivity limits: INQUIRING START, every device line and CONNECTING
// re-stamp them, so a scan that is still reporting never trips one.
// Mode-echo wait: stock gates scanning on the "SET MODE 2" echo with no
// timeout; 3 s only bounds how long we hold AT+INQUIRING back before
// sending it anyway (logged), in case a module variant never echoes.
constexpr uint32_t kScanTimeoutMs = 30000;
// v3.21: 15 s, not 30. On device a direct connect sat in
// RX:CONNECTING with no SUCCESS/TIMEOUT; at 30 s per attempt plus
// backoff the recovery episode took minutes and looked wedged.
// Healthy connects answer in a few seconds (scan itself is ~20 s
// but that is INQUIRING, a different watchdog).
constexpr uint32_t kConnectTimeoutMs = 15000;
constexpr uint32_t kModeEchoTimeoutMs = 3000;
// Auto-recovery episode (v3.19 bounded retry, reworked v3.20): on
// device a headphone first connected at once, then after several
// connect/drop cycles search/reconnect failed until a manual rescan.
// v3.19 pollution: the retry budget accumulated across cycles (only
// reset after 15 s stable or a manual action), a stable drop got no
// reconnect at all, and final failure cleared the target so nothing
// could auto-recover. Now any drop/timeout runs one finite episode
// (policy in SamBtAudio.h): up to kMaxReconnectAttempts reconnects
// with growing delays, then one auto-rescan + reconnect if the
// remembered target is found, then speaker mode 1 is restored and
// the episode ends. A link stable past the unstable window, or any
// manual scan/connect/disconnect/play-press, resets the episode so
// no budget/target/phase leaks into the next cycle.
constexpr uint32_t kUnstableWindowMs = 15000;

enum class State : uint8_t { Idle, Scanning, Scanned, Connecting, Connected };
enum class RecoveryPhase : uint8_t { None, Reconnect, RescanPending, RescanScanning, RescanConnect };
enum class Command : uint8_t { None, Pair, Connect, Disconnect, CallMode, MusicMode };

struct Device {
  char addr[kAddrBytes] = {};
  char name[kNameBytes] = {};
};

HardwareSerial btUart(2);
SemaphoreHandle_t stateMutex = nullptr;
std::atomic<bool> started{false};
std::atomic<Command> pendingCommand{Command::None};
std::atomic<SamBtAudio::MediaKey> pendingMediaKey{SamBtAudio::MediaKey::None};
std::atomic<bool> scoCallMode{false};
std::atomic<uint32_t> scoCommandDone{0};
std::atomic<uint32_t> lastDisconnectAtMs{0};  // latest DISCONNECT line drop (v3.36)

// Everything below is guarded by stateMutex (worker + API getters).
State state = State::Idle;
bool connectTimedOut = false;  // statusText() shows 連線逾時 until next action
bool enteredMode2 = false;     // headphone mode claimed (samBtAudioOwnsMode)
bool mode1EchoSeen = false;    // "SET MODE 1" received since last MODE=1
bool mode2EchoSeen = false;    // "SET MODE 2" received since last MODE=2
Device devices[kMaxDevices];
int deviceTotal = 0;
char targetAddr[kAddrBytes] = {};  // connecting/connected device
char targetName[kNameBytes] = {};
uint32_t stateSinceMs = 0;  // when Scanning/Connecting began (watchdog)
uint32_t connectGenerationCount = 0;   // +1 per CONNECT SUCCESS (v3.19)
RecoveryPhase recoveryPhase = RecoveryPhase::None;
int recoveryAttempts = 0;         // reconnect attempts used this episode
bool recoveryRescanUsed = false;  // the one auto-rescan is spent
char lastTargetAddr[kAddrBytes] = {};  // remembered target for recovery
char lastTargetName[kNameBytes] = {};
uint32_t connectedSinceMs = 0;    // CONNECT SUCCESS time (unstable window)
uint32_t retryConnectAtMs = 0;    // scheduled auto-reconnect, 0 = none
uint32_t rescanAtMs = 0;          // scheduled auto-rescan, 0 = none
bool routeDirty = false;          // mode 2 entered, mode 1 not echo-confirmed since
uint32_t restoreSeq = 0;          // +1 per completed mode-1 restore (v3.26)
// Saved headphones (v3.20), most recently connected first.
constexpr int kMaxSaved = 8;
Device savedDevices[kMaxSaved];
int savedTotal = 0;
bool savedLoaded = false;
bool pendingSaveSaved = false;  // CONNECT SUCCESS: worker persists the list
char pendingSaveAddr[kAddrBytes] = {};  // snapshot at SUCCESS (v3.21)
char pendingSaveName[kNameBytes] = {};
// Module state suspect (v3.21): set on link drop, connect
// timeout/watchdog, scan failure and module-no-response. The next
// scan/connect then starts with the stock hardware reset + default
// mode-1 sequence instead of trusting enteredMode2 -- that flag is
// only our claim, and the single-slot command queue means a queued
// Disconnect restore can be overwritten by a later Pair/Connect, so
// the module may really be in mode 1 (or wedged mid-connect) while
// we send AT+CONNECT/AT+INQUIRING into it. That matched the device
// reports: stuck CONNECTING, rescan (which re-runs mode 2) fixed
// it, and a scan whose only RX line was a late SET MODE 1.
bool moduleSuspect = false;
bool recoveryFailed = false;  // episode exhausted: status 重連失敗 (v3.22)
bool rxEventsSuppressed = false;  // boot-path reset: stale RX lines ignored
bool autoScanRetryUsed = false;   // one auto-rescan per manual scan
uint32_t autoScanRetryAtMs = 0;   // scheduled auto-rescan, 0 = none
// Saved-headphone tap, scan-first (v3.37): a tap on a paired
// headphone no longer goes straight to AT+CONNECT -- on device the
// direct connect was unstable, while a headphone reconnecting by
// itself during the INQUIRING period connected reliably. The tap
// therefore runs the normal mode-2 + INQUIRING scan with the saved
// target remembered (savedScanPending, state Scanning) and waits
// out the scan period for the headphone's own CONNECT SUCCESS.
// Only when the scan period ends without one (INQ COMPLETE, or the
// scan watchdog) does it fall back to exactly one bare
// AT+CONNECT (savedDirectOnce: mode 2 is already echo-confirmed
// for the INQUIRING, so no mode sequence is re-sent). Failure of
// that one attempt stops with 連線失敗 + speaker restore, exactly
// like any other manual attempt: no retry, no rescan, no loop,
// and nothing here ever starts without the user's tap.
bool savedScanPending = false;  // saved tap waiting out INQUIRING
bool savedDirectOnce = false;   // queued Connect = bare AT+CONNECT once
bool savedInquirySent = false;  // this tap's INQUIRING is out (stale INQ guard)
char stepText[48] = "待機";       // Diagnostics.step, guarded by stateMutex
uint32_t stepSinceMs = 0;         // when stepText last changed (v3.23 diag)
int forceRestoresSincePlaybackOk = 0;  // ensureSpeakerRoute(force) escalation
char lastRxLine[kLineBytes] = {};  // latest sanitized RX line (v3.19)

// Scan diagnostics (v3.14, see SamBtAudio::Diagnostics): the pairing
// page shows these so one photo separates module-no-response from
// scanned-and-found-nothing from unparseable device lines.
enum class ScanEnd : uint8_t {
  None,
  Scanning,
  InqComplete,
  Watchdog,
  ModuleNoResponse,
  Cancelled,
  Connected  // headphone reconnected by itself during the scan (v3.37)
};
ScanEnd scanEnd = ScanEnd::None;
uint32_t scanStartMs = 0;      // startPairing() acceptance
uint32_t scanElapsedMs = 0;    // frozen at scan end
uint32_t scanCount = 0;        // scans started this boot
int32_t mode2EchoMs = -1;      // AT+MODE=2 -> echo, -1 = no echo
uint32_t mode2SentMs = 0;
bool inquiringStartSeen = false;
bool uartDriverInstalled = false;
uint32_t rxLineCount = 0;
uint32_t deviceParsedCount = 0;
uint32_t deviceDroppedCount = 0;
bool moduleNoResponse = false;
// Module power/enable diagnostics (v3.15, see SamBtAudio::Diagnostics).
bool expanderReadOk = false;
bool mainPwrOn = false;
bool paOn = false;
bool ampSelectEsp = false;
uint32_t powerCycleCount = 0;

// Caller holds stateMutex. Freezes the scan duration at its end.
void finishScanLocked(ScanEnd end) {
  scanEnd = end;
  scanElapsedMs = millis() - scanStartMs;
}

struct Lock {
  Lock() { xSemaphoreTake(stateMutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(stateMutex); }
};

// Caller holds stateMutex.
void setStepLocked(const char* step) {
  std::snprintf(stepText, sizeof(stepText), "%s", step);
  stepSinceMs = millis();
}
void setStep(const char* step) {
  Lock lock;
  setStepLocked(step);
}

// Samples the TCA9555 output register (MAIN_PWR/PA/AMP_SELECT actual
// levels) for the pairing diagnostics. I2C runs outside stateMutex;
// only the store is locked. Callable from UI or worker task.
void samplePower() {
  uint16_t value = 0;
  const bool ok = freeink::metalio::ready && freeink::metalio::readOutput(value);
  Lock lock;
  expanderReadOk = ok;
  if (ok) {
    mainPwrOn = (value & freeink::metalio::MAIN_POWER) != 0;
    paOn = (value & freeink::metalio::PA_POWER) != 0;
    ampSelectEsp = (value & freeink::metalio::AMP_SELECT) == 0;
  }
}

// Copies src into dst (dstBytes incl. NUL), never splitting a UTF-8
// sequence at the cut point.
void copyName(char* dst, size_t dstBytes, const char* src) {
  size_t len = std::strlen(src);
  if (len >= dstBytes) len = dstBytes - 1;
  while (len > 0 && (static_cast<unsigned char>(src[len - 1]) & 0xC0) == 0x80) len--;
  if (len > 0 && static_cast<unsigned char>(src[len - 1]) >= 0xC0) len--;
  std::memcpy(dst, src, len);
  dst[len] = '\0';
}

// Saved-headphone persistence: /samos/bt_headphones.tsv, one
// "addr TAB escaped-name" line per headphone, most recent first.
// SD (not NVS) so reflashing keeps the list, like vocab/todo.
constexpr const char* kSavedPath = "/samos/bt_headphones.tsv";
constexpr const char* kSavedTmpPath = "/samos/bt_headphones.tsv.tmp";

void escapeSavedName(const char* name, char* out, size_t outBytes) {
  size_t n = 0;
  for (const char* p = name; *p && n + 2 < outBytes; ++p) {
    if (*p == '\t' || *p == '\n' || *p == '\r' || *p == '\\') {
      out[n++] = '\\';
      out[n++] = *p == '\t' ? 't' : *p == '\\' ? '\\' : 'n';
    } else {
      out[n++] = *p;
    }
  }
  out[n] = '\0';
}

void unescapeSavedName(const char* in, char* out, size_t outBytes) {
  size_t n = 0;
  for (const char* p = in; *p && n + 1 < outBytes; ++p) {
    if (*p == '\\' && p[1]) {
      ++p;
      out[n++] = *p == 't' ? '\t' : *p == 'n' ? '\n' : *p;
    } else {
      out[n++] = *p;
    }
  }
  out[n] = '\0';
}

// Caller holds stateMutex. Reads the saved list and MERGES it into
// memory (v3.21): the first load can run before the SD card is
// ready (boot/wake auto-connect), and latching that empty result
// hid every paired headphone for the rest of the boot. Reloading
// never drops an in-memory entry (a just-connected headphone whose
// persist is still pending) and never resurrects order changes:
// existing entries keep their place, file-only entries append.
void loadSavedLocked(bool force = false) {
  if (savedLoaded && !force) return;
  savedLoaded = true;
  if (!Storage.exists(kSavedPath)) return;
  HalFile file;
  if (!Storage.openFileForRead("BT", kSavedPath, file)) return;
  char buffer[1024];
  const int read = file.read(buffer, sizeof(buffer) - 1);
  file.close();
  if (read <= 0) return;
  buffer[read] = '\0';
  char* line = buffer;
  while (line && *line) {
    char* newline = std::strchr(line, '\n');
    if (newline) *newline = '\0';
    const size_t len = std::strlen(line);
    if (len > 0 && line[len - 1] == '\r') line[len - 1] = '\0';
    char* tab = std::strchr(line, '\t');
    if (tab) {
      *tab = '\0';
      // Address must be exactly 12 hex chars, deduplicated.
      bool valid = std::strlen(line) == 12;
      for (int i = 0; valid && i < 12; ++i) valid = std::isxdigit(static_cast<unsigned char>(line[i])) != 0;
      bool duplicate = false;
      for (int i = 0; valid && i < savedTotal; ++i) {
        duplicate = duplicate || std::strcmp(savedDevices[i].addr, line) == 0;
      }
      if (valid && !duplicate && savedTotal < kMaxSaved) {
        Device& dev = savedDevices[savedTotal++];
        std::memcpy(dev.addr, line, kAddrBytes);
        char name[kNameBytes * 2];
        unescapeSavedName(tab + 1, name, sizeof(name));
        copyName(dev.name, kNameBytes, name[0] ? name : line);
      }
    }
    line = newline ? newline + 1 : nullptr;
  }
  LOG_INF("BT", "loaded %d saved headphone(s) from %s", savedTotal, kSavedPath);
}

// Snapshot under lock, file write outside it (tmp + replace, like
// SamTodo). Callable from worker or UI task.
bool persistSaved() {
  Device snapshot[kMaxSaved];
  int total = 0;
  {
    Lock lock;
    total = savedTotal;
    std::memcpy(snapshot, savedDevices, sizeof(snapshot));
  }
  Storage.ensureDirectoryExists("/samos");
  HalFile file;
  if (!Storage.openFileForWrite("BT", kSavedTmpPath, file)) {
    LOG_ERR("BT", "saved-headphone write failed (open %s)", kSavedTmpPath);
    return false;
  }
  bool ok = true;
  for (int i = 0; i < total && ok; ++i) {
    char escaped[kNameBytes * 2];
    escapeSavedName(snapshot[i].name, escaped, sizeof(escaped));
    char line[kAddrBytes + sizeof(escaped) + 2];
    const int len = std::snprintf(line, sizeof(line), "%s\t%s\n", snapshot[i].addr, escaped);
    ok = len > 0 && file.write(line, static_cast<size_t>(len)) == static_cast<size_t>(len);
  }
  file.flush();
  file.close();
  if (!ok) {
    Storage.remove(kSavedTmpPath);
    LOG_ERR("BT", "saved-headphone write failed");
    return false;
  }
  return Storage.replaceFile(kSavedTmpPath, kSavedPath);
}

// One write per command, exactly like stock sendString("AT+...\r\n").
// The byte-count check below is only a log sanity net: this framework's
// print() returns the length unconditionally, so it cannot detect a
// deleted driver -- ensureUartBegun()'s operator-bool check is the
// real guard, and the module's echoes are the real confirmation.
void sendAt(const char* cmd) {
  char buf[48];
  const int len = std::snprintf(buf, sizeof(buf), "%s\r\n", cmd);
  const size_t written = btUart.print(buf);
  btUart.flush();
  if (len < 0 || written != static_cast<size_t>(len)) {
    LOG_ERR("BT", "tx %s FAILED: wrote %u of %d bytes (UART2 driver gone?)", cmd,
            static_cast<unsigned>(written), len);
  } else {
    LOG_INF("BT", "tx %s (%u bytes)", cmd, static_cast<unsigned>(written));
  }
}

// Worker task only, before every AT sequence. Stock begins UART2 once
// at boot and never ends it; SamOS freeink-sdk begins/ends its own
// HardwareSerial(2) on audio acquire/release, so by the time we run
// the driver may be deleted, or installed with the SDK's default
// 256-byte RX buffer instead of our 1024. Re-beginning is a no-op when
// our install is still live, reinstalls after an SDK end(), and
// restarts the driver with our buffer size after an SDK begin()
// (Arduino uartBegin behaviour). Without this, pairing after any
// playback acquire+release wrote AT commands into a deleted driver:
// no replies, scan watchdog, 找不到裝置.
bool ensureUartBegun() {
  btUart.begin(115200, SERIAL_8N1, kUartRxPin, kUartTxPin);
  if (!btUart) {
    // operator bool is the only honest signal: print() returns the
    // byte count unconditionally in this framework, so the v3.13
    // write-length check could never fire. A failed begin is usually
    // the 1024-byte RX buffer allocation; retry smaller before
    // giving up, and record the outcome for the pairing page.
    LOG_ERR("BT", "UART2 begin FAILED (driver not installed); retrying with 256-byte RX buffer");
    btUart.setRxBufferSize(256);
    btUart.begin(115200, SERIAL_8N1, kUartRxPin, kUartTxPin);
    if (!btUart) {
      LOG_ERR("BT", "UART2 begin FAILED again with 256-byte RX buffer");
      Lock lock;
      uartDriverInstalled = false;
      return false;
    }
    LOG_INF("BT", "UART2 up with 256-byte RX buffer");
  }
  // Stock SimpleUart::begin pulls RX up so a powered-down module does
  // not leave the line floating into spurious bytes; Arduino begin
  // does not guarantee it, so assert it after every (re)begin.
  gpio_set_pull_mode(static_cast<gpio_num_t>(kUartRxPin), GPIO_PULLUP_ONLY);
  {
    Lock lock;
    uartDriverInstalled = true;
  }
  LOG_INF("BT", "UART2 begin asserted (TX=GPIO%d RX=GPIO%d 115200)", kUartTxPin, kUartRxPin);
  return true;
}

void setStateLocked(State next) {
  state = next;
  stateSinceMs = millis();
}

// Caller holds stateMutex. Resets the recovery episode (budget,
// phase, schedules); optionally forgets the remembered target.
// Manual scan/connect/disconnect, a stable link, and a user play
// press all funnel through here so no episode state survives into
// the next connect/drop cycle (v3.20 pollution fix).
void clearRecoveryLocked(bool clearLastTarget) {
  recoveryPhase = RecoveryPhase::None;
  recoveryAttempts = 0;
  recoveryRescanUsed = false;
  retryConnectAtMs = 0;
  rescanAtMs = 0;
  // Every manual scan/connect/disconnect/play-press and CONNECT
  // SUCCESS funnels through here, so the v3.37 saved-scan wait
  // cannot leak into a later attempt; connectSavedAt sets
  // savedScanPending again after this call for its own tap.
  savedScanPending = false;
  savedDirectOnce = false;
  savedInquirySent = false;
  if (clearLastTarget) {
    lastTargetAddr[0] = '\0';
    lastTargetName[0] = '\0';
  }
}

// Caller holds stateMutex. Episode exhausted: restore speaker mode
// 1 (Disconnect command wins the single queue slot -- a CAS that
// silently lost to an occupied slot left enteredMode2 stuck and the
// speaker PA off in v3.19), keep the device list and remembered
// target for a manual fallback, and end the episode. Attempts stay
// for diagnostics until the next manual/stable reset.
void finishRecoveryLocked(bool timedOut) {
  recoveryPhase = RecoveryPhase::None;
  retryConnectAtMs = 0;
  rescanAtMs = 0;
  savedScanPending = false;  // terminal failure: no scan-wait/direct left
  savedDirectOnce = false;
  savedInquirySent = false;
  connectTimedOut = timedOut;
  recoveryFailed = true;  // terminal, visible, manual tap/scan still works
  setStepLocked("連線失敗:點已配對再連");
  setStateLocked(deviceTotal > 0 ? State::Scanned : State::Idle);
  LOG_ERR("BT", "link attempt ended; restoring speaker mode, waiting for manual tap");
  pendingCommand.store(Command::Disconnect, std::memory_order_release);
}

// Caller holds stateMutex. One failure (link drop, CONNECT
// TIMEOUT, connect watchdog, module no response): manual-only
// policy (v3.24, user decision -- the auto-reconnect loop kept
// breaking a working link and made things worse). No reconnect,
// no auto-rescan, no loop: show the failure, restore speaker
// mode 1, and stop until the user taps a saved headphone again.
// Stock likewise has no auto-reconnect at all.
void scheduleRecoveryLocked(const char* why, bool timedOut) {
  // Never disturb a live link (v3.24): a late/stale DISCONNECT or
  // TIMEOUT line inside the grace window after CONNECT SUCCESS is
  // ignored, exactly as stock ignores DISCONNECT entirely.
  // v3.26: honour every disconnect/timeout, even right after
  // CONNECT SUCCESS. The v3.24 5 s grace ignored a genuine quick
  // drop, leaving fake 已連線 with the speaker PA off and no sound.
  // UART lines are parsed in order by one worker, so a disconnect
  // from a previous attempt is seen before a later CONNECT SUCCESS,
  // never after it -- no grace window is needed.
  moduleSuspect = true;  // next manual attempt re-verifies mode 2 first
  if (!lastTargetAddr[0] && targetAddr[0]) {
    std::memcpy(lastTargetAddr, targetAddr, kAddrBytes);
    std::memcpy(lastTargetName, targetName, kNameBytes);
  }
  LOG_ERR("BT", "%s: stopping (manual-only, no auto-reconnect)", why);
  finishRecoveryLocked(timedOut);
}

// Caller holds stateMutex. Auto-rescan found the remembered target:
// connect to it once (failure after this finishes the episode).
void startRescanConnectLocked() {
  std::memcpy(targetAddr, lastTargetAddr, kAddrBytes);
  std::memcpy(targetName, lastTargetName, kNameBytes);
  recoveryPhase = RecoveryPhase::RescanConnect;
  setStepLocked("再掃找到:直連中");
  retryConnectAtMs = 0;
  rescanAtMs = 0;
  enteredMode2 = true;
  routeDirty = true;
  setStateLocked(State::Connecting);
  LOG_INF("BT", "auto-rescan found %s (%s); reconnecting", targetName, targetAddr);
  pendingCommand.store(Command::Connect, std::memory_order_release);
}

bool lastTargetInDeviceListLocked() {
  if (!lastTargetAddr[0]) return false;
  for (int i = 0; i < deviceTotal; i++) {
    if (std::strcmp(devices[i].addr, lastTargetAddr) == 0) return true;
  }
  return false;
}

// Bluetooth addresses are hex; the module, the scan list and the SD
// paired list do not all agree on letter case, so address identity
// is case-insensitive everywhere below.
bool addrEqualCI(const char* a, const char* b) {
  if (!a || !b) return false;
  while (*a && *b) {
    if (std::toupper(static_cast<unsigned char>(*a)) !=
        std::toupper(static_cast<unsigned char>(*b))) {
      return false;
    }
    ++a;
    ++b;
  }
  return *a == *b;
}

// Caller holds stateMutex, on CONNECT SUCCESS (v3.37). A headphone
// that reconnects by itself during INQUIRING arrives with no
// AT+CONNECT from us, so the target may carry an address with an
// empty (or address-as-placeholder) name, or -- plain scan, target
// cleared by startPairing() -- no identity at all, and the music
// page then showed a connected headphone with no name. Fill what
// can be identified without guessing:
//   address known, name missing: reverse-look the address up in
//     the paired list, re-read from SD (/samos/bt_headphones.tsv)
//     first so a list that loaded empty at boot still resolves;
//   address unknown (scan self-reconnect): adopt the identity
//     only when it is unambiguous -- exactly one scanned device is
//     in the paired list, or no scanned device is paired but
//     exactly one headphone is paired at all (it reconnected
//     before/without answering the inquiry). Anything ambiguous
//     stays unnamed rather than labelling the link with the wrong
//     headphone.
// Runs before the target is copied to lastTarget/pendingSave, so
// the remembered target and the persisted paired list get the
// filled name too. No SD read when the name is already real (the
// saved-tap and scanned-tap paths), so the common connect is
// unchanged.
void fillTargetIdentityLocked() {
  if (targetAddr[0]) {
    if (targetName[0] && !addrEqualCI(targetName, targetAddr)) return;  // real name already
    loadSavedLocked(true);  // merge the SD paired list first
    for (int i = 0; i < savedTotal; ++i) {
      if (addrEqualCI(savedDevices[i].addr, targetAddr) && savedDevices[i].name[0] &&
          !addrEqualCI(savedDevices[i].name, targetAddr)) {
        copyName(targetName, kNameBytes, savedDevices[i].name);
        LOG_INF("BT", "filled headphone name from paired list: %s (%s)", targetName, targetAddr);
        return;
      }
    }
    return;  // not paired / no real name stored: keep what we have
  }
  loadSavedLocked(true);  // merge the SD paired list first
  int match = -1;
  int matches = 0;
  bool counted[kMaxSaved] = {};
  for (int i = 0; i < deviceTotal; ++i) {
    for (int j = 0; j < savedTotal; ++j) {
      if (!counted[j] && addrEqualCI(devices[i].addr, savedDevices[j].addr)) {
        counted[j] = true;  // same headphone reported twice counts once
        match = j;
        matches++;
      }
    }
  }
  if (matches == 1) {
    std::memcpy(targetAddr, savedDevices[match].addr, kAddrBytes);
    copyName(targetName, kNameBytes, savedDevices[match].name);
    LOG_INF("BT", "scan self-reconnect identified from paired list: %s (%s)", targetName,
            targetAddr);
  } else if (matches == 0 && savedTotal == 1) {
    std::memcpy(targetAddr, savedDevices[0].addr, kAddrBytes);
    copyName(targetName, kNameBytes, savedDevices[0].name);
    LOG_INF("BT", "scan self-reconnect not in scan list; only paired headphone: %s (%s)",
            targetName, targetAddr);
  } else {
    LOG_ERR("BT", "CONNECT SUCCESS with no identifiable target (scanned=%d paired=%d matches=%d); "
                  "name left empty",
            deviceTotal, savedTotal, matches);
  }
}

// Caller holds stateMutex. The saved tap's scan period ended (INQ
// COMPLETE or scan watchdog) with no self-reconnect: fall back to
// exactly one bare AT+CONNECT (v3.37). Mode 2 was echo-confirmed
// before the INQUIRING and nothing restored mode 1 since, so the
// queued Connect skips the mode sequence (savedDirectOnce) -- no
// extra mode commands. Its failure (TIMEOUT / DISCONNECT /
// connect watchdog) runs the normal terminal path: 連線失敗,
// speaker restore, stop. Never called twice for one tap:
// savedScanPending is cleared here and only a fresh tap sets it.
void startSavedDirectConnectLocked(const char* why) {
  savedScanPending = false;
  savedInquirySent = false;
  if (!targetAddr[0]) {
    LOG_ERR("BT", "saved direct-connect skipped (%s): no target", why);
    finishRecoveryLocked(false);
    return;
  }
  const Command queued = pendingCommand.load(std::memory_order_acquire);
  if (queued == Command::Disconnect) {
    // An explicit disconnect/restore already won the queue slot;
    // never overwrite it with a connect the user just cancelled.
    LOG_INF("BT", "saved direct-connect skipped (%s): disconnect already queued", why);
    setStateLocked(State::Idle);  // the queued restore owns the module now
    return;
  }
  savedDirectOnce = true;
  enteredMode2 = true;
  routeDirty = true;
  setStateLocked(State::Connecting);
  setStepLocked("等回連逾時:直連一次");
  LOG_INF("BT", "%s: no self-reconnect during scan; one direct AT+CONNECT to %s (%s)", why,
          targetName, targetAddr);
  pendingCommand.store(Command::Connect, std::memory_order_release);
}

// Caller holds stateMutex. `line` starts at "AT+BT". Returns true when
// the line was accepted as a device entry. Tolerant shape (v3.14):
// the v3.13 parser demanded "AT+BT:" immediately followed by 12 hex
// chars and silently dropped anything else, so a module variant
// printing "AT+BT: AA:BB:CC:DD:EE:FF Name" scanned forever and found
// nothing. Spaces after the colon and ':'/'-'/space separators
// between address bytes are accepted; rejected lines are counted by
// the caller for the pairing-page diagnostics.
bool parseDeviceLine(const char* line) {
  const char* p = line + 5;  // past "AT+BT"
  if (*p != ':') return false;
  ++p;
  while (*p == ' ' || *p == '\t') p++;
  char addrBuf[kAddrBytes];
  int digits = 0;
  while (digits < 12) {
    if (std::isxdigit(static_cast<unsigned char>(*p))) {
      addrBuf[digits++] = *p++;
    } else if (digits > 0 && (*p == ':' || *p == '-' || *p == ' ') &&
               std::isxdigit(static_cast<unsigned char>(p[1]))) {
      ++p;  // separator between address bytes
    } else {
      return false;
    }
  }
  addrBuf[12] = '\0';
  const char* name = p;
  while (*name == ' ' || *name == ':' || *name == ',' || *name == ';' || *name == '-') name++;

  for (int i = 0; i < deviceTotal; i++) {
    if (std::strcmp(devices[i].addr, addrBuf) == 0) {
      if (*name) copyName(devices[i].name, kNameBytes, name);
      return true;  // duplicate report: refresh the name, keep one entry
    }
  }
  if (deviceTotal >= kMaxDevices) {
    LOG_ERR("BT", "device list full, dropping %s", addrBuf);
    return false;  // counted as dropped in the diagnostics
  }
  Device& dev = devices[deviceTotal++];
  std::memcpy(dev.addr, addrBuf, kAddrBytes);
  copyName(dev.name, kNameBytes, *name ? name : addrBuf);
  LOG_INF("BT", "found %s %s", dev.addr, dev.name);
  return true;
}

// Worker task only: parses one received line and drives the state
// machine. Sends the music-mode commands on CONNECT SUCCESS.
void handleLine(char* line) {
  while (*line == ' ' || *line == '\t') line++;
  if (!*line) return;
  // Raw reply line, control/non-ASCII bytes dotted like stock's boot
  // RX logger (UTF-8 name bytes >= 0x80 pass through) so a baud/pin
  // problem shows as dots instead of corrupting the serial log.
  {
    char shown[kLineBytes];
    size_t n = 0;
    for (const char* p = line; *p && n + 1 < sizeof(shown); p++) {
      const unsigned char c = static_cast<unsigned char>(*p);
      shown[n++] = (c < 0x20 || c == 0x7F) ? '.' : *p;
    }
    shown[n] = '\0';
    LOG_INF("BT", "rx %s", shown);
    Lock lock;
    std::memcpy(lastRxLine, shown, n + 1);
  }

  bool sendMusicMode = false;
  {
    Lock lock;
    // Diagnostics count only the scan window (startPairing until the
    // scan ends); mode-1 restore chatter afterwards must not inflate
    // the numbers the pairing page shows for the scan.
    const bool inScanWindow = scanEnd == ScanEnd::Scanning;
    if (inScanWindow) rxLineCount++;
    if (std::strstr(line, "SET MODE 2")) {
      mode2EchoSeen = true;
      if (mode2EchoMs < 0 && mode2SentMs != 0) {
        mode2EchoMs = static_cast<int32_t>(millis() - mode2SentMs);
      }
      LOG_INF("BT", "module confirmed mode 2");
      return;
    }
    if (std::strstr(line, "SET MODE 1")) {
      mode1EchoSeen = true;
      LOG_INF("BT", "module confirmed mode 1");
      return;
    }
    if (rxEventsSuppressed && std::strstr(line, "AT+BT")) return;  // stale scan line
    if (const char* deviceLine = std::strstr(line, "AT+BT")) {
      if (parseDeviceLine(deviceLine)) {
        if (inScanWindow) deviceParsedCount++;
        if (state == State::Scanning) stateSinceMs = millis();  // inactivity watchdog
      } else {
        if (inScanWindow) deviceDroppedCount++;
        LOG_ERR("BT", "device line dropped (unparseable): %s", line);
      }
      return;
    }
    if (!rxEventsSuppressed && std::strstr(line, "INQUIRING START")) {
      // Stock clears its list here; ours was cleared in startPairing()
      // before AT+INQUIRING, so just re-stamp the watchdog.
      inquiringStartSeen = true;
      if (state == State::Scanning) stateSinceMs = millis();
      LOG_INF("BT", "scan started (module INQUIRING START)");
      return;
    }
    // Headphone media buttons (AVRCP): on-device evidence via the
    // v3.19 pairing-page RX: line -- the single-button headphone
    // alternates "AT+AVRCP=2" / "AT+AVRCP=3" per press, both meaning
    // toggle play/pause (v3.20). parseMediaKeyLine (SamBtAudio.h,
    // host-tested) also keeps the v3.19 token spellings, excludes
    // CONNECT lines, and returns None for any other numeric code so
    // unknown codes only show in the log / RX: line, never misfire.
    // Only while connected: a stray line during scan/connect must
    // not toggle playback. main.cpp polls the pending key on any
    // page and toggles by current SamAudio state.
    if (state == State::Connected) {
      const SamBtAudio::MediaKey key = SamBtAudio::parseMediaKeyLine(line);
      if (key != SamBtAudio::MediaKey::None) {
        pendingMediaKey.store(key, std::memory_order_release);
        LOG_INF("BT", "media key %u from rx line", static_cast<unsigned>(key));
        return;
      }
    }
    if (rxEventsSuppressed) {
      // Boot-path reset in progress (v3.22): lines queued from the
      // dead link (DISCONNECT/CONNECTING/TIMEOUT/old device lines)
      // must not reschedule recovery, burn budget, or flip state.
      // Mode echoes above are still honoured; everything else waits
      // for the fresh CONNECT/INQUIRING this sequence is about to send.
      LOG_INF("BT", "rx ignored during module reset: %s", line);
      return;
    }
    if (SamBtAudio::isDisconnectLine(line)) {
      // Link drop (any DISCONNECT spelling, v3.20). Runs the finite
      // auto-recovery episode, except a late line inside the grace
      // window after CONNECT SUCCESS, which scheduleRecoveryLocked
      // ignores so it cannot kill a live link (v3.24; stock ignores
      // DISCONNECT entirely). v3.19 only matched the exact
      // "DISCONNECTED", leaving stale Connected / no recovery.
      if (savedDirectOnce && state == State::Connecting) {
        // v3.37: the saved tap's scan period just ended and its one
        // direct AT+CONNECT is queued but not sent yet; a
        // DISCONNECT from the failed self-reconnect during the
        // scan must not cancel that single attempt before it runs.
        // Once AT+CONNECT is sent the flag clears and a disconnect
        // is the attempt's terminal failure, as usual.
        LOG_INF("BT", "disconnect line ignored: saved direct-connect not sent yet");
      } else if (state == State::Connected || state == State::Connecting) {
        const uint32_t upMs = state == State::Connected ? millis() - connectedSinceMs : 0;
        lastDisconnectAtMs.store(millis(), std::memory_order_release);
        LOG_ERR("BT", "link dropped (%s) after %u ms", targetName, static_cast<unsigned>(upMs));
        scheduleRecoveryLocked("link dropped", false);
      } else {
        LOG_INF("BT", "disconnect line ignored in state %u", static_cast<unsigned>(state));
      }
    } else if (std::strstr(line, "CONNECT SUCCESS") &&
               (state == State::Idle || state == State::Scanned)) {
      // Late success after a manual disconnect / user play-press /
      // finished scan cancelled the attempt: do not resurrect a
      // stale Connected over the speaker restore already
      // queued/running. On device this showed 已連線 while the
      // headphone was gone and sound came from the speaker (v3.20).
      LOG_ERR("BT", "late CONNECT SUCCESS ignored (state %u); restoring speaker mode",
              static_cast<unsigned>(state));
      pendingCommand.store(Command::Disconnect, std::memory_order_release);
    } else if (std::strstr(line, "CONNECT SUCCESS")) {
      // Includes the v3.37 scan self-reconnect (state Scanning,
      // saved tap or plain scan): the headphone connected by
      // itself during INQUIRING, no AT+CONNECT was sent.
      savedScanPending = false;
      savedDirectOnce = false;
      // Freeze the scan diagnostics at the self-reconnect instead
      // of leaving scanEnd Scanning (elapsed growing forever, RX
      // lines still counted as scan lines) after the link is up.
      if (scanEnd == ScanEnd::Scanning) finishScanLocked(ScanEnd::Connected);
      if (!targetAddr[0] && lastTargetAddr[0]) {
        std::memcpy(targetAddr, lastTargetAddr, kAddrBytes);
        std::memcpy(targetName, lastTargetName, kNameBytes);
      }
      // Empty/placeholder name (or no identity at all after a scan
      // self-reconnect): fill from the SD paired list by address
      // before lastTarget/pendingSave snapshot it (v3.37).
      fillTargetIdentityLocked();
      if (targetAddr[0]) {
        std::memcpy(lastTargetAddr, targetAddr, kAddrBytes);
        std::memcpy(lastTargetName, targetName, kNameBytes);
      }
      setStateLocked(State::Connected);
      connectTimedOut = false;
      recoveryFailed = false;
      // Cancel every recovery schedule/budget NOW (v3.24): keeping
      // phase/attempts armed through a 15 s unstable window left
      // recovering() true and let a late disconnect line run the
      // cold-reset reconnect sequence over this live link until it
      // really dropped. The remembered target stays for a genuine
      // later drop, which starts a fresh finite episode.
      clearRecoveryLocked(false);
      // Drop a queued stale scan/connect attempt too: running it
      // now would mode-switch/cold-reset over the live link. A
      // queued Disconnect is an explicit user action and stays.
      {
        Command queued = pendingCommand.load(std::memory_order_acquire);
        while ((queued == Command::Pair || queued == Command::Connect) &&
               !pendingCommand.compare_exchange_weak(queued, Command::None,
                                                     std::memory_order_acq_rel)) {
        }
        if (queued == Command::Pair || queued == Command::Connect) {
          LOG_INF("BT", "queued %s cancelled: already connected",
                  queued == Command::Pair ? "scan" : "connect");
        }
      }
      connectedSinceMs = millis();
      connectGenerationCount++;
      routeDirty = true;       // in mode 2; mode 1 not confirmed since
      mode1EchoSeen = false;
      moduleSuspect = false;
      autoScanRetryUsed = false;
      autoScanRetryAtMs = 0;
      setStepLocked("已連線");
      if (targetAddr[0]) {
        // Snapshot now (v3.21): v3.20 discarded the save when the
        // link dropped again before the worker loop persisted, so a
        // headphone that connected then dropped quickly never
        // appeared in the paired list at all.
        pendingSaveSaved = true;
        std::memcpy(pendingSaveAddr, targetAddr, kAddrBytes);
        std::memcpy(pendingSaveName, targetName, kNameBytes);
      }
      sendMusicMode = true;
      LOG_INF("BT", "connected to %s (%s) generation=%u recoveryAttempts=%d", targetName, targetAddr,
              static_cast<unsigned>(connectGenerationCount), recoveryAttempts);
    } else if (std::strstr(line, "CONNECT TIMEOUT")) {
      // A late TIMEOUT over a live link never schedules recovery
      // (v3.24); only an in-progress attempt can time out. Same
      // v3.37 guard as DISCONNECT: a TIMEOUT from the scan-period
      // self-reconnect must not cancel the one queued direct
      // AT+CONNECT before it is sent.
      if (savedDirectOnce && state == State::Connecting) {
        LOG_INF("BT", "connect timeout ignored: saved direct-connect not sent yet");
      } else if (state == State::Connecting) {
        LOG_ERR("BT", "connect timeout for %s (%s)", targetName, targetAddr);
        scheduleRecoveryLocked("connect timeout", true);
      } else {
        LOG_INF("BT", "connect timeout ignored in state %u", static_cast<unsigned>(state));
      }
    } else if (std::strstr(line, "CONNECTING")) {
      // Only an in-progress attempt is 連線中 (v3.25): a stale
      // CONNECTING line after a drop/failure must not resurrect
      // the connecting state -- on device the pairing page stayed
      // 連線中 while the headphone was actually disconnected.
      if (state == State::Connecting) {
        setStepLocked("連線中:等模組回覆");
      } else {
        LOG_INF("BT", "CONNECTING line ignored in state %u", static_cast<unsigned>(state));
      }
    } else if (std::strstr(line, "INQ COMPLETE")) {
      if (state == State::Scanning && savedScanPending && !savedInquirySent) {
        // Stale INQ COMPLETE from the previous scan, drained while
        // this tap is still in its mode-2 sequence: it must not end
        // the new tap's wait or fire its direct connect early. The
        // new scan's own INQ COMPLETE/watchdog decides.
        LOG_INF("BT", "stale INQ COMPLETE ignored: saved tap INQUIRING not sent yet");
      } else if (state == State::Scanning) {
        finishScanLocked(ScanEnd::InqComplete);
        LOG_INF("BT", "scan complete, %d device(s) in %u ms", deviceTotal,
                static_cast<unsigned>(scanElapsedMs));
        if (savedScanPending) {
          // v3.37: the saved tap waited out the whole scan period
          // and the headphone did not reconnect by itself (a
          // CONNECT SUCCESS would have cleared the flag and left
          // Scanning). One direct AT+CONNECT now, then stop either
          // way -- in particular no speaker restore here even when
          // the scan found zero devices.
          startSavedDirectConnectLocked("INQ COMPLETE");
        } else if (recoveryPhase == RecoveryPhase::RescanScanning) {
          if (lastTargetInDeviceListLocked()) {
            startRescanConnectLocked();
          } else {
            LOG_ERR("BT", "auto-rescan did not find %s; restoring speaker mode", lastTargetName);
            finishRecoveryLocked(false);
          }
        } else {
          setStateLocked(State::Scanned);
          if (deviceTotal == 0) {
            moduleSuspect = true;
            // Manual-only (v3.24): no automatic rescan. Stop and
            // wait for the user to tap 重新掃描.
            setStepLocked("掃不到裝置");
            // Nothing to connect to: leave mode 2 now so the speaker
            // PA comes back. Queued, not run inline: handleLine has
            // no line buffer for the restore sequence's RX draining.
            pendingCommand.store(Command::Disconnect, std::memory_order_release);
          } else {
            autoScanRetryUsed = false;
            setStepLocked("選擇耳機");
          }
        }
      }
    }
    // Anything else (OK, echoes, vendor chatter) is logged above only.
  }
  if (sendMusicMode) {
    // Stock music_mode_task sequence, sent on CONNECT SUCCESS in
    // v3.15-v3.18 when listening worked: AT+BTSCO=0, 200 ms,
    // AT+PP=1 (A2DP only, SCO off). v3.24 removed it fearing it
    // disturbed the link; afterwards the headphone connected then
    // dropped within moments with no sound -- the module was never
    // put into music/A2DP mode. Restore the proven sequence.
    sendAt("AT+BTSCO=0");
    vTaskDelay(pdMS_TO_TICKS(200));
    sendAt("AT+PP=1");
    scoCallMode.store(false, std::memory_order_release);
    LOG_INF("BT", "music mode (A2DP) set after CONNECT SUCCESS");
  }
}

// Worker task only: drains whatever RX bytes are available into the
// line buffer, dispatching complete lines. Returns bytes consumed.
int drainRx(char* lineBuf, size_t& lineLen) {
  int consumed = 0;
  // Bounded per call (v3.22): a module flooding bytes must not starve
  // the worker loop that fires scheduled reconnects/rescans.
  while (btUart.available() > 0 && consumed < 512) {
    const int c = btUart.read();
    if (c < 0) break;
    consumed++;
    if (c == '\n' || c == '\r') {
      if (lineLen > 0) {
        lineBuf[lineLen] = '\0';
        handleLine(lineBuf);
        lineLen = 0;
      }
    } else if (lineLen + 1 < kLineBytes) {
      lineBuf[lineLen++] = static_cast<char>(c);
    } else {
      LOG_ERR("BT", "rx line too long, discarding");
      lineLen = 0;
    }
  }
  return consumed;
}

// Worker task only: waits ms while still parsing RX lines, so replies
// arriving during the 700 ms vendor delays are not lost or delayed.
void delayDraining(uint32_t ms, char* lineBuf, size_t& lineLen) {
  const uint32_t deadline = millis() + ms;
  while (static_cast<int32_t>(deadline - millis()) > 0) {
    if (drainRx(lineBuf, lineLen) == 0) vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// Worker task only: drains and discards RX for ms (stale lines from
// the dead link), resetting any partial line. Boot starts with an
// empty UART; a post-drop attempt must too (v3.22).
void discardRx(uint32_t ms, char* lineBuf, size_t& lineLen) {
  const uint32_t deadline = millis() + ms;
  lineLen = 0;
  while (static_cast<int32_t>(deadline - millis()) > 0) {
    int n = 0;
    while (btUart.available() > 0 && n < 512) {
      if (btUart.read() < 0) break;
      n++;
    }
    if (n == 0) vTaskDelay(pdMS_TO_TICKS(10));
  }
  lineLen = 0;
  (void)lineBuf;
}

// Worker task only: waits for the module's "SET MODE n" echo while
// still parsing RX lines. Stock never sends AT+INQUIRING until the
// SET MODE 2 echo has enabled its scan button (plus a human tap), so
// sending INQUIRING in the same millisecond as AT+MODE=2 -- the v3.12
// behaviour -- races the module's mode switch. On timeout we log and
// let the caller proceed anyway, so a module that never echoes still
// gets its scan attempt and the log shows which case happened.
bool waitForModeEcho(bool mode2, char* lineBuf, size_t& lineLen) {
  const uint32_t startMs = millis();
  while (millis() - startMs < kModeEchoTimeoutMs) {
    if (pendingCommand.load(std::memory_order_acquire) != Command::None) {
      LOG_INF("BT", "mode-echo wait aborted: newer command queued");
      return false;
    }
    drainRx(lineBuf, lineLen);
    {
      Lock lock;
      if (mode2 ? mode2EchoSeen : mode1EchoSeen) {
        LOG_INF("BT", "SET MODE %d echo after %u ms", mode2 ? 2 : 1,
                static_cast<unsigned>(millis() - startMs));
        return true;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  LOG_ERR("BT", "no SET MODE %d echo within %u ms (see rx lines above)", mode2 ? 2 : 1,
          static_cast<unsigned>(kModeEchoTimeoutMs));
  return false;
}

// Worker task only: mode-2 switch sequence (AT+TX=1, 700 ms,
// AT+MODE=2, wait for the SET MODE 2 echo). Returns true only when
// the module echoed; the caller decides retry/failure. Stock gates
// its scan button on that echo, so no echo = module not ready (or
// not answering at all), never a reason to send INQUIRING blind.
bool enterMode2(char* lineBuf, size_t& lineLen) {
  ensureUartBegun();
  // Stock ApplyDefaultMode first sends a bare CRLF to flush any partial
  // command left in the module's parser, then waits 50 ms.
  btUart.print("\r\n");
  btUart.flush();
  delayDraining(50, lineBuf, lineLen);
  sendAt("AT+TX=1");
  delayDraining(700, lineBuf, lineLen);
  {
    Lock lock;
    mode2EchoSeen = false;  // only an echo of THIS MODE=2 counts
    mode2EchoMs = -1;
    mode2SentMs = millis();
  }
  sendAt("AT+MODE=2");
  return waitForModeEcho(true, lineBuf, lineLen);
}

// Worker task only: back to mode 1 (speaker/mic), clearing headphone
// ownership so the speaker PA can return on the next playback task
// (setAmplifier is no longer forced off once ownership clears).
// Ownership is kept until the restore sequence has run, so an
// immediate playback acquire cannot interleave its own
// AT+RX=2/AT+MODE=1. routeDirty only clears on the SET MODE 1 echo:
// v3.19 cleared ownership on echo timeout too and then
// ensureSpeakerRoute never re-ran the restore, while resume()
// skipped acquireAudio (speaker already begun), so nobody ever
// re-sent MODE=1 and playback stayed wedged paused (v3.20).
// Stock ApplyDefaultMode (boot + after every hardware reset):
// CRLF flush, AT+RX=2, 700 ms, AT+MODE=1, echo. Ownership is NOT
// touched here; restoreMode1 releases it, the v3.21 module-reset
// path keeps it and goes on to mode 2. Skipping this after a power
// cycle was a real difference from stock: on device the scan after
// a drop/power-cycle got no SET MODE 2 echo at all (only a late
// SET MODE 1), i.e. the freshly powered module was never put
// through its default-mode sequence before AT+TX=1/AT+MODE=2.
bool applyMode1Default(char* lineBuf, size_t& lineLen) {
  ensureUartBegun();
  btUart.print("\r\n");
  btUart.flush();
  delayDraining(50, lineBuf, lineLen);
  sendAt("AT+RX=2");
  delayDraining(700, lineBuf, lineLen);
  {
    Lock lock;
    mode1EchoSeen = false;  // only an echo of THIS MODE=1 counts
  }
  sendAt("AT+MODE=1");
  return waitForModeEcho(false, lineBuf, lineLen);
}

void restoreMode1(char* lineBuf, size_t& lineLen) {
  setStep("恢復喇叭模式1");
  const bool echoed = applyMode1Default(lineBuf, lineLen);
  {
    Lock lock;
    enteredMode2 = false;
    if (echoed) routeDirty = false;
    restoreSeq++;
  }
  samplePower();
  {
    Lock lock;
    if (recoveryFailed) setStepLocked("連線失敗:點已配對再連");
  }
  if (echoed) {
    LOG_INF("BT", "headphone mode released; speaker/mic mode restored (echo confirmed)");
  } else {
    LOG_ERR("BT", "headphone mode released without SET MODE 1 echo; route stays dirty, next play re-runs restore");
  }
}

// Worker task only: power-cycle the BT module on its MAIN_PWR rail,
// replicating the one condition proven on device to recover it: a
// reboot (board begin cold-resets the rail, first connect works).
// v3.28 evidence: after an A2DP session disconnects, SamOS restores
// speaker mode 1 (stock sends nothing on disconnect and stays in
// mode 2); from then on AT+MODE=2 never echoes again while
// AT+MODE=1 echoes every time (pairing photos: MODE2回顯無,
// RX:SET MODE 1), so the module is alive on UART but latched out
// of mode 2 until its power cycles. v3.21-v3.23 cold resets failed
// because they re-applied the default mode-1 sequence right after
// the reset, re-latching it before AT+MODE=2. Here: PA off, rail
// low 200 ms (stock boot timing), high, 1.6 s module boot wait
// discarding stale RX, then the caller goes straight to
// AT+TX=1/AT+MODE=2 -- no mode-1 default in between. Manual tap
// only (scan/connect when moduleSuspect), never a loop, never
// while connected; speaker restore on disconnect is unchanged, so
// unconnected speaker playback does not regress.
bool powerCycleModule(char* lineBuf, size_t& lineLen) {
  setStep("模組電源循環");
  if (!freeink::metalio::ready) {
    LOG_ERR("BT", "module power cycle skipped: board not ready");
    return false;
  }
  if (!freeink::metalio::updateOutput(
          static_cast<uint16_t>(freeink::metalio::MAIN_POWER | freeink::metalio::PA_POWER), 0)) {
    LOG_ERR("BT", "module power cycle: MAIN_PWR off failed");
    return false;
  }
  vTaskDelay(pdMS_TO_TICKS(200));
  if (!freeink::metalio::updateOutput(freeink::metalio::MAIN_POWER,
                                      freeink::metalio::MAIN_POWER)) {
    LOG_ERR("BT", "module power cycle: MAIN_PWR on failed");
    return false;
  }
  {
    Lock lock;
    powerCycleCount++;
    mode1EchoSeen = false;
    mode2EchoSeen = false;
  }
  // Module boot wait: stock boot speaks to it after 400 ms plus the
  // whole system boot; v3.23 showed AT at 400 ms after a rail cycle
  // is lost. Discard whatever the fresh module prints meanwhile.
  discardRx(1600, lineBuf, lineLen);
  ensureUartBegun();
  samplePower();
  LOG_INF("BT", "module power-cycled (MAIN_PWR 200 ms off, 1.6 s boot wait); no mode-1 default");
  return true;
}

// Worker task only: get the module verifiably into mode 2 (SET
// MODE 2 echo), shared by manual scan and manual connect.
// v3.25: back to the v3.15 sequence that connected on device
// (MODE2 echo 122 ms, music normal in v3.18): CRLF flush,
// AT+TX=1, 700 ms, AT+MODE=2, wait for the echo; one retry of
// the same sequence if no echo. The v3.21-v3.24 suspect-module
// path (MAIN_PWR cold reset + module boot wait + default mode 1
// + retries) never got a MODE2 echo on device -- RX stayed
// SET MODE 1 and manual connect always failed after the first
// boot connection. Boot cold reset (board begin, v3.15) stays;
// v3.28: a suspect module (post-disconnect/failure) is power-
// cycled once on the manual tap, without the mode-1 default that
// re-latched it in v3.21-v3.23 (see powerCycleModule).
// Returns true only on the echo; AT+INQUIRING/AT+CONNECT are
// never sent blind.
bool ensureMode2WithRecovery(char* lineBuf, size_t& lineLen) {
  {
    Lock lock;
    // Already connected: never run a mode switch over the live
    // link (v3.24). Callers check Connected before treating the
    // false return as module-no-response.
    if (state == State::Connected) {
      LOG_INF("BT", "mode-2 sequence skipped: already connected");
      return false;
    }
    enteredMode2 = true;
    routeDirty = true;
  }
  {
    bool suspect = false;
    {
      Lock lock;
      suspect = moduleSuspect;
    }
    // After a disconnect/failure the module is latched out of
    // mode 2 (see powerCycleModule): a plain AT+TX=1/AT+MODE=2
    // retry never echoes, a power cycle (reboot condition) does.
    // First attempt after boot is not suspect and stays the plain
    // v3.15 sequence.
    if (suspect) powerCycleModule(lineBuf, lineLen);
  }
  setStep("模式2切換");
  if (enterMode2(lineBuf, lineLen)) {
    Lock lock;
    moduleSuspect = false;
    return true;
  }
  if (pendingCommand.load(std::memory_order_acquire) != Command::None) return false;
  LOG_ERR("BT", "no SET MODE 2 echo; retrying mode sequence once");
  setStep("模式2切換重試");
  if (enterMode2(lineBuf, lineLen)) {
    Lock lock;
    moduleSuspect = false;
    return true;
  }
  return false;
}

// Worker task only: mode-2 switch + scan, shared by the manual
// pairing page (Command::Pair), the recovery auto-rescan, and the
// v3.37 saved-headphone tap (same INQUIRING, saved target kept,
// savedScanPending set; INQ COMPLETE then falls back to one
// direct AT+CONNECT instead of 選擇耳機).
void runPairScan(char* lineBuf, size_t& lineLen) {
  {
    Lock lock;
    if (state == State::Connected) {
      LOG_INF("BT", "scan skipped: already connected");
      return;
    }
  }
  const bool echoed = ensureMode2WithRecovery(lineBuf, lineLen);
  {
    // A late CONNECT SUCCESS during the mode sequence means the
    // link is live: do not scan, and do not fall into the
    // module-no-response speaker restore over it (v3.24).
    Lock lock;
    if (state == State::Connected) {
      LOG_INF("BT", "scan aborted: connected during mode sequence");
      return;
    }
  }
  if (!echoed && pendingCommand.load(std::memory_order_acquire) != Command::None) {
    return;  // a manual direct-connect took over; it runs next
  }
  if (!echoed) {
    {
      Lock lock;
      // Terminal for a saved tap too (v3.37): no mode-2 echo means
      // neither INQUIRING nor a blind AT+CONNECT is sent; the page
      // shows 模組無回應, speaker mode is restored below, and it
      // stops until the user taps again.
      savedScanPending = false;
      moduleNoResponse = true;
      moduleSuspect = true;
      finishScanLocked(ScanEnd::ModuleNoResponse);
      setStateLocked(State::Scanned);
      if (recoveryPhase == RecoveryPhase::RescanScanning) {
        recoveryPhase = RecoveryPhase::None;  // episode over; restore below
        rescanAtMs = 0;
        setStepLocked("模組無回應");
      } else {
        setStepLocked("模組無回應");
      }
    }
    LOG_ERR("BT", "module no response: no SET MODE 2 echo after retry + power cycle; INQUIRING not sent");
    restoreMode1(lineBuf, lineLen);
    samplePower();
    return;
  }
  // Stock has a human tap between the echo and the scan; give the
  // module ~500 ms to settle instead of INQUIRING in the same
  // instant as the echo.
  delayDraining(500, lineBuf, lineLen);
  if (pendingCommand.load(std::memory_order_acquire) != Command::None) return;
  {
    Lock lock;
    if (state == State::Connected) return;  // late success: never scan over a live link
    setStateLocked(State::Scanning);  // watchdog starts at INQUIRING
    if (savedScanPending) savedInquirySent = true;  // INQ COMPLETE is ours from here
    setStepLocked(savedScanPending ? "等耳機回連:送INQ" : "掃描中:送INQ");
  }
  // v3.27: re-assert UART2 immediately before INQUIRING, exactly as
  // the Connect path does before AT+CONNECT. This was missing here:
  // v3.26 pauses music before scanning, and the audio release can
  // end() the SDK's UART2 after enterMode2's begin(), so the
  // MODE2 echo arrived (131 ms on device) but AT+INQUIRING was
  // written into a deleted driver -- INQ never started, watchdog
  // 31.3 s, then speaker restore. v3.15 had no pause-before-scan,
  // so the driver stayed up and INQ COMPLETE arrived in 19.8 s.
  ensureUartBegun();
  sendAt("AT+INQUIRING");
  // Bounded confirmation: if the module (echo-confirmed mode 2)
  // does not answer INQUIRING START within 3 s, re-assert UART
  // and resend once. Not a loop: one resend, then the normal
  // scan watchdog / manual rescan applies.
  const uint32_t inqDeadline = millis() + 3000;
  while (static_cast<int32_t>(inqDeadline - millis()) > 0) {
    drainRx(lineBuf, lineLen);
    {
      Lock lock;
      if (inquiringStartSeen || deviceTotal > 0) {
        setStepLocked(savedScanPending ? "等耳機回連" : "掃描中");
        return;
      }
      if (state != State::Scanning) return;
    }
    if (pendingCommand.load(std::memory_order_acquire) != Command::None) return;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  {
    Lock lock;
    if (state != State::Scanning || inquiringStartSeen) return;
    setStepLocked(savedScanPending ? "等耳機回連:重送INQ" : "掃描中:重送INQ");
  }
  LOG_ERR("BT", "no INQUIRING START within 3 s of AT+INQUIRING; resending once");
  ensureUartBegun();
  sendAt("AT+INQUIRING");
}

void runCommand(Command cmd, char* lineBuf, size_t& lineLen) {
  switch (cmd) {
    case Command::Pair:
      runPairScan(lineBuf, lineLen);
      break;
    case Command::Connect: {
      char cmdBuf[32] = {};
      bool directOnce = false;
      {
        Lock lock;
        // Consume the v3.37 flag whatever happens next, so it can
        // never leak into a later, unrelated connect attempt.
        directOnce = savedDirectOnce;
        savedDirectOnce = false;
        if (!targetAddr[0] || state != State::Connecting) {
          LOG_ERR("BT", "connect command skipped (target/state changed)");
          break;
        }
        enteredMode2 = true;
        routeDirty = true;
        std::snprintf(cmdBuf, sizeof(cmdBuf), "AT+CONNECT=%s", targetAddr);
        setStateLocked(State::Connecting);  // connect watchdog from here
        setStepLocked(directOnce ? "直連:等模組回覆" : "直連:確認模式2");
        if (scanEnd == ScanEnd::Scanning) finishScanLocked(ScanEnd::Cancelled);
      }
      if (!directOnce) {
        // EVERY other connect attempt re-verifies mode 2 by echo
        // (v3.21), suspect module first cold-resets the stock way.
        // v3.20 sent AT+CONNECT on the enteredMode2 claim alone --
        // and the auto-reconnect path sent it with no mode
        // sequence at all -- so after a drop/restore the module
        // could sit in mode 1 or wedged mid-connect answering only
        // CONNECTING forever, until a manual rescan re-ran mode 2.
        // The v3.37 saved-tap fallback is the one exception: mode 2
        // was echo-confirmed for the INQUIRING that just ended and
        // no restore intervened, so it sends the bare AT+CONNECT
        // once, with no extra mode commands and no settle wait.
        if (!ensureMode2WithRecovery(lineBuf, lineLen)) {
          if (pendingCommand.load(std::memory_order_acquire) != Command::None) break;
          LOG_ERR("BT", "module no response before connect; entering recovery");
          Lock lock;
          if (state == State::Connecting) scheduleRecoveryLocked("module no response", false);
          break;
        }
        delayDraining(500, lineBuf, lineLen);  // stock human-tap settle
        {
          Lock lock;
          if (state != State::Connecting) break;  // superseded meanwhile
          setStateLocked(State::Connecting);       // watchdog from CONNECT
          setStepLocked("直連:等模組回覆");
        }
      }
      ensureUartBegun();
      sendAt(cmdBuf);
      break;
    }
    case Command::Disconnect: {
      scoCallMode.store(false, std::memory_order_release);
      // v3.25: never cold-reset on the manual/restore path; the
      // boot cold reset in board begin is the only one.
      restoreMode1(lineBuf, lineLen);
      break;
    }
    case Command::CallMode:
    case Command::MusicMode: {
      // A disconnect/manual action may have raced this queued SCO
      // switch; never send it over a dead link or a mode-1 restore.
      bool live = false;
      {
        Lock lock;
        live = state == State::Connected;
      }
      if (!live) {
        LOG_ERR("BT", "SCO mode command skipped (not connected)");
        scoCommandDone.fetch_add(1, std::memory_order_release);
        break;
      }
      ensureUartBegun();
      if (cmd == Command::CallMode) {
        // Stock call_mode_task: PP=1, 200 ms, BTSCO=1 (SCO mic+spk).
        sendAt("AT+PP=1");
        delayDraining(200, lineBuf, lineLen);
        sendAt("AT+BTSCO=1");
        scoCallMode.store(true, std::memory_order_release);
        LOG_INF("BT", "call mode (SCO) on for headphone mic");
      } else {
        // Stock music_mode_task: BTSCO=0, 200 ms, PP=1 (A2DP only).
        sendAt("AT+BTSCO=0");
        delayDraining(200, lineBuf, lineLen);
        sendAt("AT+PP=1");
        scoCallMode.store(false, std::memory_order_release);
        LOG_INF("BT", "music mode (A2DP) restored");
      }
      scoCommandDone.fetch_add(1, std::memory_order_release);
      break;
    }
    case Command::None:
      break;
  }
}

void checkWatchdog() {
  Lock lock;
  const uint32_t elapsed = millis() - stateSinceMs;
  if (state == State::Scanning && elapsed > kScanTimeoutMs) {
    LOG_ERR("BT", "scan watchdog: no INQ COMPLETE after %u ms, %d device(s)",
            static_cast<unsigned>(elapsed), deviceTotal);
    finishScanLocked(ScanEnd::Watchdog);
    if (savedScanPending) {
      // v3.37: no INQ COMPLETE and no self-reconnect within the
      // scan watchdog either -- same one direct AT+CONNECT as the
      // INQ COMPLETE path. moduleSuspect stays clear so the
      // fallback is the bare connect, not a power cycle first;
      // if it fails, scheduleRecoveryLocked marks it suspect.
      startSavedDirectConnectLocked("scan watchdog");
    } else if (recoveryPhase == RecoveryPhase::RescanScanning && lastTargetInDeviceListLocked()) {
      moduleSuspect = true;
      setStepLocked("掃描逾時");
      // Target already reported; do not waste it on a missing
      // INQ COMPLETE.
      startRescanConnectLocked();
    } else {
      moduleSuspect = true;
      setStepLocked("掃描逾時");
      if (recoveryPhase == RecoveryPhase::RescanScanning) {
        LOG_ERR("BT", "auto-rescan watchdog: %s not found; restoring speaker mode", lastTargetName);
        finishRecoveryLocked(false);
      } else {
        setStateLocked(State::Scanned);
        // A failed scan leaves mode 2 (speaker PA back); devices
        // already found stay listed, connectAt re-enters mode 2.
        pendingCommand.store(Command::Disconnect, std::memory_order_release);
      }
    }
  } else if (state == State::Connecting && retryConnectAtMs == 0 && rescanAtMs == 0 &&
             elapsed > kConnectTimeoutMs) {
    // Waiting on the module (not in backoff/rescan delay): a silent
    // attempt counts as one episode failure, same as CONNECT TIMEOUT.
    LOG_ERR("BT", "connect watchdog: no reply after %u ms (%s)", static_cast<unsigned>(elapsed),
            targetName);
    scheduleRecoveryLocked("connect watchdog", true);
  }
  // A link stable past the unstable window clears all episode
  // pollution (budget, phase, schedules, force-restore escalation),
  // so the next drop starts a fresh finite episode (v3.20).
  if (state == State::Connected && millis() - connectedSinceMs >= kUnstableWindowMs &&
      (recoveryPhase != RecoveryPhase::None || recoveryAttempts > 0 || recoveryRescanUsed ||
       forceRestoresSincePlaybackOk > 0)) {
    LOG_INF("BT", "link stable %u ms; recovery episode cleared", static_cast<unsigned>(kUnstableWindowMs));
    clearRecoveryLocked(false);
    forceRestoresSincePlaybackOk = 0;
  }
}

void workerTask(void*) {
  char lineBuf[kLineBytes];
  size_t lineLen = 0;
  for (;;) {
    const Command cmd = pendingCommand.exchange(Command::None);
    if (cmd != Command::None) runCommand(cmd, lineBuf, lineLen);
    checkWatchdog();
    {
      bool saveSaved = false;
      char addr[kAddrBytes] = {};
      char name[kNameBytes] = {};
      {
        Lock lock;
        if (pendingSaveSaved && pendingSaveAddr[0]) {
          pendingSaveSaved = false;
          saveSaved = true;
          std::memcpy(addr, pendingSaveAddr, kAddrBytes);
          std::memcpy(name, pendingSaveName, kNameBytes);
          loadSavedLocked(true);  // merge file first: never clobber others
          // Move to front (most recent first), dedupe, cap.
          int existing = -1;
          for (int i = 0; i < savedTotal; ++i) {
            if (std::strcmp(savedDevices[i].addr, addr) == 0) existing = i;
          }
          if (existing > 0) {
            const Device dev = savedDevices[existing];
            std::memmove(&savedDevices[1], &savedDevices[0], sizeof(Device) * existing);
            savedDevices[0] = dev;
          } else if (existing < 0) {
            const int keep = savedTotal < kMaxSaved ? savedTotal : kMaxSaved - 1;
            std::memmove(&savedDevices[1], &savedDevices[0], sizeof(Device) * keep);
            savedTotal = keep + 1;
          }
          std::memcpy(savedDevices[0].addr, addr, kAddrBytes);
          copyName(savedDevices[0].name, kNameBytes, name[0] ? name : addr);
        } else if (pendingSaveSaved) {
          pendingSaveSaved = false;
        }
      }
      if (saveSaved) {
        LOG_INF("BT", "saving paired headphone %s (%s)", name, addr);
        persistSaved();
      }
    }
    // Due auto-rescan: prepare a fresh scan (keeping the remembered
    // target) and run the same mode-2 + INQUIRING sequence as a
    // manual scan. No user tap needed (v3.20).
    bool rescanDue = false;
    {
      Lock lock;
      if (state != State::Connected && recoveryPhase == RecoveryPhase::RescanPending &&
          rescanAtMs != 0 && static_cast<int32_t>(millis() - rescanAtMs) >= 0) {
        rescanAtMs = 0;
        recoveryPhase = RecoveryPhase::RescanScanning;
        deviceTotal = 0;
        connectTimedOut = false;
        scanEnd = ScanEnd::Scanning;
        scanStartMs = millis();
        scanElapsedMs = 0;
        scanCount++;
        mode2EchoMs = -1;
        mode2SentMs = 0;
        inquiringStartSeen = false;
        rxLineCount = 0;
        deviceParsedCount = 0;
        deviceDroppedCount = 0;
        moduleNoResponse = false;
        enteredMode2 = true;
        routeDirty = true;
        setStateLocked(State::Scanning);
        rescanDue = true;
        LOG_INF("BT", "auto-rescan starting for %s (%s)", lastTargetName, lastTargetAddr);
      }
    }
    if (rescanDue) runPairScan(lineBuf, lineLen);
    {
      bool retryDue = false;
      {
        Lock lock;
        if (retryConnectAtMs != 0 && static_cast<int32_t>(millis() - retryConnectAtMs) >= 0 &&
            state == State::Connecting && recoveryPhase == RecoveryPhase::Reconnect && targetAddr[0]) {
          retryConnectAtMs = 0;
          enteredMode2 = true;
          routeDirty = true;
          setStateLocked(State::Connecting);
          setStepLocked("自動重連中");
          retryDue = true;
        }
      }
      // Full connect sequence (mode-2 echo / stock reset), never a
      // bare AT+CONNECT (v3.21, see Command::Connect).
      if (retryDue) runCommand(Command::Connect, lineBuf, lineLen);
    }
    // One automatic rescan after a failed manual scan (v3.21).
    {
      bool autoScanDue = false;
      {
        Lock lock;
        if (autoScanRetryAtMs != 0 && static_cast<int32_t>(millis() - autoScanRetryAtMs) >= 0 &&
            state != State::Connected && state != State::Connecting &&
            recoveryPhase == RecoveryPhase::None) {
          autoScanRetryAtMs = 0;
          deviceTotal = 0;
          connectTimedOut = false;
          scanEnd = ScanEnd::Scanning;
          scanStartMs = millis();
          scanElapsedMs = 0;
          scanCount++;
          mode2EchoMs = -1;
          mode2SentMs = 0;
          inquiringStartSeen = false;
          rxLineCount = 0;
          deviceParsedCount = 0;
          deviceDroppedCount = 0;
          moduleNoResponse = false;
          enteredMode2 = true;
          routeDirty = true;
          setStateLocked(State::Scanning);
          setStepLocked("自動再掃");
          autoScanDue = true;
          LOG_INF("BT", "auto-rescan after failed scan starting");
        } else if (autoScanRetryAtMs != 0 && static_cast<int32_t>(millis() - autoScanRetryAtMs) >= 0) {
          autoScanRetryAtMs = 0;  // superseded by connect/recovery
        }
      }
      if (autoScanDue) runPairScan(lineBuf, lineLen);
    }
    if (drainRx(lineBuf, lineLen) == 0) vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// UI/main task only (first call creates the mutex, UART and worker).
bool ensureStarted() {
  if (started.load(std::memory_order_acquire)) return true;
  if (!stateMutex) {
    stateMutex = xSemaphoreCreateMutex();
    if (!stateMutex) {
      LOG_ERR("BT", "mutex create failed");
      return false;
    }
  }
  {
    Lock lock;
    loadSavedLocked();
  }
  btUart.setRxBufferSize(1024);
  ensureUartBegun();
  // 4 KB stack: line buffer (192 B) + log formatting; same order as the
  // SamAudio capture task. Priority below audio (8/10), above idle UI
  // polling; the task sleeps 20 ms whenever the UART is quiet.
  if (xTaskCreatePinnedToCore(workerTask, "sam_bt", 4096, nullptr, 4, nullptr, 0) != pdPASS) {
    LOG_ERR("BT", "worker task create failed");
    return false;
  }
  started.store(true, std::memory_order_release);
  LOG_INF("BT", "UART2 up (TX=GPIO%d RX=GPIO%d 115200)", kUartTxPin, kUartRxPin);
  return true;
}

}  // namespace

namespace SamBtAudio {

}  // namespace SamBtAudio
// SDK hook (weak in freeink-sdk): true while the module is in headphone
// mode 2, so acquireAudio must not send AT+MODE=1 or re-begin UART2 and
// setAmplifier must keep the speaker PA off.
extern "C" bool samBtAudioOwnsMode() {
  if (!stateMutex) return false;
  Lock lock;
  return enteredMode2;
}
namespace SamBtAudio {
bool callMode() { return scoCallMode.load(std::memory_order_acquire); }

bool setCallMode(bool call) {
  if (!connected()) return false;
  if (callMode() == call) return true;
  const uint32_t before = scoCommandDone.load(std::memory_order_acquire);
  pendingCommand.store(call ? Command::CallMode : Command::MusicMode,
                       std::memory_order_release);
  const uint32_t deadline = millis() + 2000;
  while (static_cast<int32_t>(millis() - deadline) < 0) {
    if (scoCommandDone.load(std::memory_order_acquire) != before) return callMode() == call;
    delay(10);
  }
  LOG_ERR("BT", "setCallMode(%d) timed out", call ? 1 : 0);
  return false;
}

uint32_t lastDisconnectMs() { return lastDisconnectAtMs.load(std::memory_order_acquire); }

bool ensureSpeakerRoute(bool force, bool overConnected) {
  if (!started.load(std::memory_order_acquire)) return true;  // never entered mode 2
  uint32_t restoreSeqAtQueue = 0;
  {
    Lock lock;
    // v3.26: a Connected state is trustworthy now that disconnect
    // lines are honoured immediately; never force-restore speaker
    // mode over a live headphone link (that sent MODE=1 and killed
    // it). Playback goes to the headphone.
    if (state == State::Connected && !overConnected) return true;
    // v3.27: never queue a speaker restore over a manual scan /
    // connect in progress. The single-slot pendingCommand would
    // overwrite (or be overwritten by) the Pair/Connect command,
    // and runPairScan aborts on a queued command before sending
    // AT+INQUIRING. Playback waits; resume-after-pairing retries.
    if (state == State::Scanning || state == State::Connecting) {
      LOG_ERR("BT", "speaker route restore refused: pairing in progress");
      return false;
    }
    if (!enteredMode2 && !routeDirty && !force) return true;  // mode 1 echo-confirmed
    // User explicitly wants playback now: cancel any recovery
    // episode / stale link and restore speaker mode, even over a
    // supposedly Connected link (force, after an instant-end) or a
    // previous restore that never echoed (routeDirty). Claim
    // ownership for the whole restore so playback acquire/PA cannot
    // interleave, and so the wait below observes completion.
    if (force) forceRestoresSincePlaybackOk++;
    LOG_ERR("BT", "restoring speaker route (force=%d state=%u enteredMode2=%d routeDirty=%d phase=%u)",
            force ? 1 : 0, static_cast<unsigned>(state), enteredMode2 ? 1 : 0, routeDirty ? 1 : 0,
            static_cast<unsigned>(recoveryPhase));
    clearRecoveryLocked(true);
    targetAddr[0] = '\0';
    targetName[0] = '\0';
    connectTimedOut = false;
    if (scanEnd == ScanEnd::Scanning) finishScanLocked(ScanEnd::Cancelled);
    enteredMode2 = true;
    routeDirty = true;
    setStateLocked(State::Idle);
    restoreSeqAtQueue = restoreSeq;
  }
  pendingCommand.store(Command::Disconnect, std::memory_order_release);
  // Principle (v3.24): headphone not connected -> music plays on
  // speaker. Wait out a manual connect attempt's mode sequence
  // plus the mode-1 restore so
  // pressing play is not refused mid-sequence and wedged paused.
  const uint32_t deadline = millis() + 12000;
  while (static_cast<int32_t>(millis() - deadline) < 0) {
    {
      Lock lock;
      // Wait for THIS restore to finish, not just enteredMode2
      // clearing (a previous restore could clear it while the
      // queued one then re-sends MODE=1 over fresh playback).
      if (!enteredMode2 && restoreSeq != restoreSeqAtQueue) {
        LOG_INF("BT", "speaker route restore sequence done (routeDirty=%d)", routeDirty ? 1 : 0);
        return true;
      }
    }
    delay(20);
  }
  LOG_ERR("BT", "speaker route restore timed out (worker busy); press play to retry");
  return false;
}

bool recovering() {
  if (!started.load(std::memory_order_acquire)) return false;
  Lock lock;
  // A connected link is never "recovering" (v3.24: the carried-over
  // phase made it report true while connected).
  if (state == State::Connected) return false;
  // savedScanPending (v3.37): a saved tap waiting out INQUIRING is
  // a connection attempt in progress, not a plain scan -- the
  // pairing row shows its status and playback must not cancel it.
  return recoveryPhase != RecoveryPhase::None || state == State::Connecting || savedScanPending;
}

bool headphoneRouteActive() {
  if (!started.load(std::memory_order_acquire)) return false;
  Lock lock;
  return enteredMode2;
}

uint32_t connectGeneration() {
  if (!started.load(std::memory_order_acquire)) return 0;
  Lock lock;
  return connectGenerationCount;
}

void notePlaybackOk() {
  if (!started.load(std::memory_order_acquire)) return;
  Lock lock;
  forceRestoresSincePlaybackOk = 0;
}

MediaKey pollMediaKey() {
  return pendingMediaKey.exchange(MediaKey::None, std::memory_order_acq_rel);
}

bool connected() {
  if (!started.load(std::memory_order_acquire)) return false;
  Lock lock;
  // Both halves must agree: a Connected state whose headphone-mode
  // ownership was already released is a stale/false link (speaker
  // route restored), never report it as connected (v3.20).
  return state == State::Connected && enteredMode2;
}

bool pairing() {
  if (!started.load(std::memory_order_acquire)) return false;
  Lock lock;
  return state == State::Scanning || state == State::Connecting;
}

const char* deviceName() {
  if (!started.load(std::memory_order_acquire)) return "";
  Lock lock;
  return targetName;
}

bool scanning() {
  if (!started.load(std::memory_order_acquire)) return false;
  Lock lock;
  return state == State::Scanning;
}

const char* statusText() {
  if (!started.load(std::memory_order_acquire)) return "未連線";
  Lock lock;
  const bool waiting = (recoveryPhase == RecoveryPhase::Reconnect && retryConnectAtMs != 0) ||
                       (recoveryPhase == RecoveryPhase::RescanPending && rescanAtMs != 0);
  const bool recoveryActive = recoveryPhase != RecoveryPhase::None && !waiting;
  return linkStatusText(state == State::Connected && enteredMode2, state == State::Scanning,
                        waiting, recoveryActive, recoveryFailed, state == State::Connecting,
                        state == State::Scanned, deviceTotal > 0, moduleNoResponse,
                        connectTimedOut);
}

void startPairing() {
  if (!ensureStarted()) return;
  {
    Lock lock;
    if (state == State::Connecting || state == State::Scanning || state == State::Connected) {
      // A rescan tap mid-scan must not overwrite the single queued
      // command or restart the mode sequence under the running
      // scan; while connected a scan would kill the live link
      // (v3.24 -- the explicit rescan button disconnects first).
      LOG_INF("BT", "startPairing ignored while %s",
              state == State::Scanning ? "scanning"
              : state == State::Connected ? "connected" : "connecting");
      return;
    }
    if (state == State::Connected || state == State::Connecting) moduleSuspect = true;
    deviceTotal = 0;
    targetAddr[0] = '\0';
    targetName[0] = '\0';
    connectTimedOut = false;
    recoveryFailed = false;
    autoScanRetryUsed = false;  // manual scan earns one auto-rescan
    autoScanRetryAtMs = 0;
    setStepLocked("準備掃描");
    clearRecoveryLocked(true);  // manual scan: fresh episode, no stale target
    // Fresh diagnostics for this scan attempt.
    scanEnd = ScanEnd::Scanning;
    scanStartMs = millis();
    scanElapsedMs = 0;
    scanCount++;
    mode2EchoMs = -1;
    mode2SentMs = 0;
    inquiringStartSeen = false;
    rxLineCount = 0;
    deviceParsedCount = 0;
    deviceDroppedCount = 0;
    moduleNoResponse = false;
    // Claim mode ownership now, not when the worker reaches MODE=2:
    // until then an audio acquire would send AT+MODE=1 and a release
    // would end() UART2, either of which kills the scan before it
    // starts. The worker re-asserts this before AT+TX=1.
    enteredMode2 = true;
    routeDirty = true;
    setStateLocked(State::Scanning);  // worker re-stamps at INQUIRING
  }
  samplePower();
  LOG_INF("BT", "startPairing: queueing mode-2 switch + scan");
  pendingCommand.store(Command::Pair);
}

void disconnect() {
  if (!started.load(std::memory_order_acquire)) return;  // never entered mode 2
  {
    Lock lock;
    if (!enteredMode2 && state == State::Idle && recoveryPhase == RecoveryPhase::None && !routeDirty) {
      return;
    }
    // Manual disconnect ends everything: no auto-recovery after an
    // explicit disconnect, no remembered target, no stale budget.
    if (state == State::Connected || state == State::Connecting) moduleSuspect = true;
    clearRecoveryLocked(true);
    autoScanRetryAtMs = 0;
    deviceTotal = 0;
    targetAddr[0] = '\0';
    targetName[0] = '\0';
    connectTimedOut = false;
    if (scanEnd == ScanEnd::Scanning) finishScanLocked(ScanEnd::Cancelled);
    enteredMode2 = true;  // claim through the restore (re-runs it if routeDirty)
    routeDirty = true;
    setStateLocked(State::Idle);
  }
  pendingCommand.store(Command::Disconnect);
}

void leavePairing() {
  if (!started.load(std::memory_order_acquire)) return;  // never entered mode 2
  {
    Lock lock;
    if (state == State::Connected && enteredMode2) return;  // headphone in use: keep mode 2
    if (recoveryPhase != RecoveryPhase::None || state == State::Connecting || savedScanPending) {
      // Auto-recovery in progress: leaving the pairing page must not
      // cancel reconnect/rescan (v3.20); it completes on its own and
      // the music page auto-returns on the next CONNECT SUCCESS.
      // Same for a saved tap waiting out INQUIRING (v3.37): it is
      // state Scanning, but backing out to the music face must not
      // cancel the attempt the way leaving a plain scan does.
      LOG_INF("BT", "leavePairing: connect attempt continues in background");
      return;
    }
    if (!enteredMode2 && state == State::Idle && !routeDirty) return;
    // Keep the scanned list/diagnostics for the page to show on
    // return; just give the module (and speaker PA) back.
    clearRecoveryLocked(true);
    targetAddr[0] = '\0';
    targetName[0] = '\0';
    connectTimedOut = false;
    if (scanEnd == ScanEnd::Scanning) finishScanLocked(ScanEnd::Cancelled);
    enteredMode2 = true;  // claim through the restore (re-runs it if routeDirty)
    routeDirty = true;
    setStateLocked(State::Idle);
  }
  LOG_INF("BT", "leavePairing: restoring mode 1");
  pendingCommand.store(Command::Disconnect);
}

Diagnostics diagnostics() {
  Diagnostics diag;
  if (!started.load(std::memory_order_acquire)) return diag;
  Lock lock;
  switch (scanEnd) {
    case ScanEnd::Scanning: diag.endReason = "掃描中"; break;
    case ScanEnd::InqComplete: diag.endReason = "INQ COMPLETE"; break;
    case ScanEnd::Watchdog: diag.endReason = "watchdog逾時"; break;
    case ScanEnd::ModuleNoResponse: diag.endReason = "模組無回應"; break;
    case ScanEnd::Cancelled: diag.endReason = "已取消"; break;
    case ScanEnd::Connected: diag.endReason = "掃描中已連線"; break;
    case ScanEnd::None:
    default: diag.endReason = "尚未掃描"; break;
  }
  diag.scanElapsedMs = scanEnd == ScanEnd::Scanning ? millis() - scanStartMs : scanElapsedMs;
  diag.mode2Echo = mode2EchoMs >= 0;
  diag.mode2EchoMs = mode2EchoMs;
  diag.inquiringStart = inquiringStartSeen;
  diag.uartDriverInstalled = uartDriverInstalled;
  diag.rxLines = rxLineCount;
  diag.deviceParsed = deviceParsedCount;
  diag.deviceDropped = deviceDroppedCount;
  diag.scanCount = scanCount;
  diag.moduleNoResponse = moduleNoResponse;
  diag.expanderReadOk = expanderReadOk;
  diag.mainPwrOn = mainPwrOn;
  diag.paOn = paOn;
  diag.ampSelectEsp = ampSelectEsp;
  diag.bootColdReset = freeink::metalio::bootColdResetDone;
  diag.powerCycleCount = powerCycleCount;
  diag.lastRxLine = lastRxLine;
  diag.step = stepText;
  diag.stepElapsedMs = millis() - stepSinceMs;
  diag.connectGeneration = connectGenerationCount;
  diag.connectAttempts = static_cast<uint32_t>(recoveryAttempts);
  diag.rxPinLevel = gpio_get_level(static_cast<gpio_num_t>(kUartRxPin));
  diag.txPinLevel = gpio_get_level(static_cast<gpio_num_t>(kUartTxPin));
  return diag;
}

int deviceCount() {
  if (!started.load(std::memory_order_acquire)) return 0;
  Lock lock;
  return deviceTotal;
}

const char* deviceNameAt(int i) {
  if (!started.load(std::memory_order_acquire)) return "";
  Lock lock;
  if (i < 0 || i >= deviceTotal) return "";
  return devices[i].name;
}

void connectAt(int i) {
  if (!ensureStarted()) return;
  {
    Lock lock;
    if (i < 0 || i >= deviceTotal) return;
    if (state == State::Connected && enteredMode2 &&
        std::strcmp(targetAddr, devices[i].addr) == 0) {
      return;  // already connected to this one
    }
    if (state != State::Idle && state != State::Scanned && state != State::Scanning)
      moduleSuspect = true;
    std::memcpy(targetAddr, devices[i].addr, kAddrBytes);
    copyName(targetName, kNameBytes, devices[i].name);
    connectTimedOut = false;
    recoveryFailed = false;
    autoScanRetryAtMs = 0;
    clearRecoveryLocked(true);  // fresh manual attempt, fresh episode
    std::memcpy(lastTargetAddr, targetAddr, kAddrBytes);
    std::memcpy(lastTargetName, targetName, kNameBytes);
    // v3.26: save at tap time, not only on CONNECT SUCCESS. A link
    // that connected then dropped quickly (or a success whose save
    // was still queued behind a mode restore) left no paired list.
    pendingSaveSaved = true;
    std::memcpy(pendingSaveAddr, targetAddr, kAddrBytes);
    std::memcpy(pendingSaveName, targetName, kNameBytes);
    if (scanEnd == ScanEnd::Scanning) finishScanLocked(ScanEnd::Cancelled);
    enteredMode2 = true;
    routeDirty = true;
    setStateLocked(State::Connecting);
    setStepLocked("直連:確認模式2");
  }
  pendingCommand.store(Command::Connect);
}

int savedCount() {
  if (!ensureStarted()) return 0;  // loads the list on first ask
  Lock lock;
  return savedTotal;
}

void refreshSaved() {
  if (!ensureStarted()) return;
  Lock lock;
  loadSavedLocked(true);
}

const char* savedNameAt(int i) {
  if (!started.load(std::memory_order_acquire)) return "";
  Lock lock;
  if (i < 0 || i >= savedTotal) return "";
  return savedDevices[i].name;
}

const char* savedAddrAt(int i) {
  if (!started.load(std::memory_order_acquire)) return "";
  Lock lock;
  if (i < 0 || i >= savedTotal) return "";
  return savedDevices[i].addr;
}

const char* deviceAddr() {
  if (!started.load(std::memory_order_acquire)) return "";
  Lock lock;
  return targetAddr;
}

const char* deviceAddrAt(int i) {
  if (!started.load(std::memory_order_acquire)) return "";
  Lock lock;
  if (i < 0 || i >= deviceTotal) return "";
  return devices[i].addr;
}

bool connectSavedAt(int i) {
  if (!ensureStarted()) return false;
  {
    Lock lock;
    loadSavedLocked(true);  // list may have loaded empty at boot
    if (i < 0 || i >= savedTotal) return false;
    if (state == State::Connected && enteredMode2 &&
        addrEqualCI(targetAddr, savedDevices[i].addr)) {
      return true;  // already connected to this one
    }
    // Scan-first saved connect (v3.37, supersedes the v3.21 direct
    // connect): on device AT+CONNECT straight from the tap was
    // unstable, while the headphone reconnecting by itself during
    // the INQUIRING period was stable. The tap therefore starts
    // the normal mode-2 + INQUIRING scan with this target kept
    // (savedScanPending) and waits out the scan period; only INQ
    // COMPLETE / scan watchdog without a CONNECT SUCCESS falls
    // back to one bare AT+CONNECT (startSavedDirectConnectLocked),
    // and its failure stops with 連線失敗. Still all-manual: the
    // tap is the only trigger, nothing retries or rescans after.
    // The tap still overrides an in-progress scan/recovery/connect
    // attempt (v3.21: rejecting it left the page stuck in 掃描中).
    if (state != State::Idle && state != State::Scanned && state != State::Scanning)
      moduleSuspect = true;
    std::memcpy(targetAddr, savedDevices[i].addr, kAddrBytes);
    copyName(targetName, kNameBytes, savedDevices[i].name);
    connectTimedOut = false;
    recoveryFailed = false;
    autoScanRetryUsed = true;  // no auto-rescan after a saved tap
    autoScanRetryAtMs = 0;
    clearRecoveryLocked(true);  // fresh manual attempt, fresh episode
    std::memcpy(lastTargetAddr, targetAddr, kAddrBytes);
    std::memcpy(lastTargetName, targetName, kNameBytes);
    savedScanPending = true;  // after clearRecoveryLocked, which clears it
    // Fresh scan list/diagnostics, exactly like startPairing();
    // only the target (above) is kept instead of cleared.
    deviceTotal = 0;
    scanEnd = ScanEnd::Scanning;
    scanStartMs = millis();
    scanElapsedMs = 0;
    scanCount++;
    savedInquirySent = false;
    mode2EchoMs = -1;
    mode2SentMs = 0;
    inquiringStartSeen = false;
    rxLineCount = 0;
    deviceParsedCount = 0;
    deviceDroppedCount = 0;
    moduleNoResponse = false;
    enteredMode2 = true;  // claim ownership before the worker runs
    routeDirty = true;
    setStateLocked(State::Scanning);  // worker re-stamps at INQUIRING
    setStepLocked("等耳機回連:準備掃描");
    LOG_INF("BT", "saved headphone tap %s (%s): INQUIRING first, wait for self-reconnect, "
                  "one direct connect if the scan period ends without it",
            targetName, targetAddr);
  }
  samplePower();
  pendingCommand.store(Command::Pair);
  return true;
}

bool autoConnectSaved() {
  if (!ensureStarted()) return false;
  refreshSaved();  // SD may not have been ready at first load
  {
    Lock lock;
    if (savedTotal <= 0) return false;
    if ((state == State::Connected && enteredMode2) || state == State::Connecting ||
        state == State::Scanning || recoveryPhase != RecoveryPhase::None) {
      return false;  // already linked / recovering: never disturb it
    }
  }
  return connectSavedAt(0);  // most recently connected first
}

bool forgetSavedAt(int i) {
  if (!ensureStarted()) return false;
  char addr[kAddrBytes] = {};
  bool wasActive = false;
  {
    Lock lock;
    if (i < 0 || i >= savedTotal) return false;
    std::memcpy(addr, savedDevices[i].addr, kAddrBytes);
    wasActive = (targetAddr[0] && std::strcmp(targetAddr, addr) == 0) ||
                (lastTargetAddr[0] && std::strcmp(lastTargetAddr, addr) == 0);
  }
  // Forgetting the live/recovering headphone disconnects it first
  // (also clears the recovery episode and remembered target).
  if (wasActive) disconnect();
  {
    Lock lock;
    int index = -1;
    for (int j = 0; j < savedTotal; ++j) {
      if (std::strcmp(savedDevices[j].addr, addr) == 0) index = j;
    }
    if (index < 0) return false;
    for (int j = index; j + 1 < savedTotal; ++j) savedDevices[j] = savedDevices[j + 1];
    savedTotal--;
    LOG_INF("BT", "forgot saved headphone %s (%d left)", addr, savedTotal);
  }
  return persistSaved();
}

}  // namespace SamBtAudio
#endif  // SAMOS_PRODUCT
