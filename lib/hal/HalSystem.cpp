#include "HalSystem.h"

#include <BoardConfig.h>

#include <string>

#include "Arduino.h"
#include "HalStorage.h"
#include "Logging.h"
#include "driver/temperature_sensor.h"
#if __has_include(<sdkconfig.h>)
#include <sdkconfig.h>
#endif
#if defined(CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH) && CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH && \
    defined(CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF) && CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF && \
    __has_include(<esp_core_dump.h>)
#include <esp_core_dump.h>
#define HAL_SYSTEM_HAVE_COREDUMP_SUMMARY 1
#else
#define HAL_SYSTEM_HAVE_COREDUMP_SUMMARY 0
#endif
#include "esp_debug_helpers.h"
#include "esp_mac.h"
#include "esp_memory_utils.h"
#include "esp_private/esp_cpu_internal.h"
#include "esp_private/esp_system_attr.h"
#include "esp_private/panic_internal.h"
#include "esp_timer.h"
#if !__riscv
#include <xtensa_context.h>  // XtExcFrame for the stack capture below
#endif

#define MAX_PANIC_STACK_DEPTH 32
#define PANIC_CAPTURE_MAGIC 0x50414E49u

RTC_NOINIT_ATTR char panicMessage[256];
RTC_NOINIT_ATTR HalSystem::StackFrame panicStack[MAX_PANIC_STACK_DEPTH];
// Exception registers captured by __wrap_panic_print_backtrace. A
// hardware exception never passes through panic_abort (only abort()
// does), so panicMessage stays empty for exactly those crashes -- the
// v1.7 Xiaozhi crash report shows PANIC + empty reason + a present
// stack dump, proving this hook ran but recorded only the stack window,
// not the PC/cause/fault address/task. Capture those here, and also
// read back the flash coredump summary in checkPanic()/getPanicInfo()
// (CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH + the coredump partition), which
// carries the crashing task name and a real backtrace.
struct PanicExcCapture {
  uint32_t magic;
  uint32_t pc;
  uint32_t cause;
  uint32_t vaddr;
  uint32_t sp;
  uint32_t ra;
  int32_t core;
};
RTC_NOINIT_ATTR PanicExcCapture panicExc;
// RTC_NOINIT is uninitialized on cold boot, so only this exact marker proves a
// panic diagnostic was captured before the reset.
RTC_NOINIT_ATTR volatile uint32_t panicCaptureMarker;

extern "C" {

void __real_panic_abort(const char* message);
void __real_panic_print_backtrace(const void* frame, int core);

static DRAM_ATTR const char PANIC_REASON_UNKNOWN[] = "(unknown panic reason)";
void IRAM_ATTR __wrap_panic_abort(const char* message) {
  if (!message) message = PANIC_REASON_UNKNOWN;
  // IRAM-safe bounded copy (strncpy is not IRAM-safe in panic context)
  int i = 0;
  for (; i < (int)sizeof(panicMessage) - 1 && message[i]; i++) {
    panicMessage[i] = message[i];
  }
  panicMessage[i] = '\0';
  panicCaptureMarker = PANIC_CAPTURE_MAGIC;

  __real_panic_abort(message);
}

void IRAM_ATTR __wrap_panic_print_backtrace(const void* frame, int core) {
  if (!frame) {
    __real_panic_print_backtrace(frame, core);
    return;
  }

  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    panicStack[i].sp = 0;
  }

  // Capture the exception registers first: even when the stack pointer
  // is insane (the interesting case) the PC/cause/fault address survive.
#if __riscv
  const RvExcFrame* exc = (const RvExcFrame*)frame;
  panicExc.pc = (uint32_t)exc->mepc;
  panicExc.cause = (uint32_t)exc->mcause;
  panicExc.vaddr = (uint32_t)exc->mtval;
  panicExc.sp = (uint32_t)exc->sp;
  panicExc.ra = (uint32_t)exc->ra;
#else
  const XtExcFrame* exc = (const XtExcFrame*)frame;
  panicExc.pc = (uint32_t)exc->pc;
  panicExc.cause = (uint32_t)exc->exccause;
  panicExc.vaddr = (uint32_t)exc->excvaddr;
  panicExc.sp = (uint32_t)exc->a1;
  panicExc.ra = (uint32_t)exc->a0;
#endif
  panicExc.core = core;
  panicExc.magic = PANIC_CAPTURE_MAGIC;
  panicCaptureMarker = PANIC_CAPTURE_MAGIC;

  // Stack window dump, mirroring components/esp_system/port/arch/*/panic_arch.c.
  // Hardware exceptions never reach __wrap_panic_abort, so on both
  // architectures this dump is the only diagnostic a crash leaves on-device.
#if __riscv
  const uint32_t sp = (uint32_t)((RvExcFrame*)frame)->sp;
#else
  const uint32_t sp = (uint32_t)((XtExcFrame*)frame)->a1;
#endif
  constexpr uint32_t captureBytes = 1024;
  if (!esp_stack_ptr_is_sane(sp) || sp > UINT32_MAX - captureBytes ||
      !esp_ptr_in_dram(reinterpret_cast<const void*>(sp + captureBytes - 1))) {
    __real_panic_print_backtrace(frame, core);
    return;
  }
  const int per_line = 8;
  int depth = 0;
  for (int x = 0; x < captureBytes; x += per_line * sizeof(uint32_t)) {
    uint32_t* spp = (uint32_t*)(sp + x);
    panicStack[depth].sp = sp + x;
    for (int y = 0; y < per_line; y++) {
      panicStack[depth].spp[y] = spp[y];
    }

    depth++;
    if (depth >= MAX_PANIC_STACK_DEPTH) {
      break;
    }
  }
  panicCaptureMarker = PANIC_CAPTURE_MAGIC;

  __real_panic_print_backtrace(frame, core);
}
}

namespace HalSystem {

namespace {

// --- Crash diagnostics read-back -------------------------------------------
// Hardware exceptions bypass panic_abort (see the PanicExcCapture
// comment above), so the flash coredump is the only on-device record
// of the crashing task name and a symbolizable backtrace. Read it
// once, cache the text, and erase the image after crash_report.txt has
// been written so a later reset cannot be misattributed to this crash;
// the cache keeps the reason available for CrashActivity afterwards.
std::string cachedCoredumpReason;   // esp_core_dump_get_panic_reason()
std::string cachedCoredumpSection;  // formatted summary for the report
std::string cachedShortReason;      // one-liner for the crash screen
bool coredumpCacheFilled = false;
bool coredumpPresentChecked = false;
bool coredumpPresentCached = false;

std::string hex32(uint32_t value) {
  char buffer[16];
  snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned>(value));
  return buffer;
}

const char* exceptionCauseName(uint32_t cause) {
#if __riscv
  switch (cause & 0x7FFFFFFFu) {
    case 0: return "Instruction address misaligned";
    case 1: return "Instruction access fault";
    case 2: return "Illegal instruction";
    case 3: return "Breakpoint";
    case 4: return "Load address misaligned";
    case 5: return "Load access fault";
    case 6: return "Store/AMO address misaligned";
    case 7: return "Store/AMO access fault";
    case 11: return "Environment call";
    default: return "RISC-V trap";
  }
#else
  switch (cause) {
    case 0: return "IllegalInstruction";
    case 2: return "InstructionFetchError";
    case 3: return "LoadStoreError";
    case 6: return "IntegerDivideByZero";
    case 8: return "Privileged";
    case 9: return "LoadStoreAlignment";
    case 12: return "InstrPIFDataError";
    case 13: return "LoadStorePIFDataError";
    case 14: return "InstrPIFAddrError";
    case 15: return "LoadStorePIFAddrError";
    case 20: return "InstructionFetchProhibited";
    case 28: return "LoadProhibited";
    case 29: return "StoreProhibited";
    default: return "Xtensa exception";
  }
#endif
}

bool coredumpPresent() {
#if HAL_SYSTEM_HAVE_COREDUMP_SUMMARY
  if (!coredumpPresentChecked) {
    coredumpPresentChecked = true;
    // esp_core_dump_image_check() verifies the CRC over the whole image;
    // only pay for it when a crash reboot is actually being diagnosed.
    coredumpPresentCached = esp_core_dump_image_check() == ESP_OK;
  }
  return coredumpPresentCached;
#else
  return false;
#endif
}

void fillCoredumpCache() {
  if (coredumpCacheFilled) return;
  coredumpCacheFilled = true;
#if HAL_SYSTEM_HAVE_COREDUMP_SUMMARY
  if (!coredumpPresent()) {
    cachedCoredumpSection = "Coredump: none found in flash (partition empty, erased, or CRC mismatch).\n";
    return;
  }
  char reason[256] = {0};
  if (esp_core_dump_get_panic_reason(reason, sizeof(reason)) == ESP_OK && reason[0] != '\0') {
    cachedCoredumpReason = reason;
  }
  // ~300 B summary; stack is fine on the boot/UI tasks that call this.
  esp_core_dump_summary_t summary = {};
  std::string section = "Coredump summary:\n";
  if (esp_core_dump_get_summary(&summary) != ESP_OK) {
    section += "  (summary unavailable; panic reason below may still apply)\n";
    if (!cachedCoredumpReason.empty()) section += "  Panic reason: " + cachedCoredumpReason + "\n";
    cachedCoredumpSection = section;
    return;
  }
  summary.exc_task[sizeof(summary.exc_task) - 1] = '\0';
  section += "  Task: " + std::string(summary.exc_task[0] ? summary.exc_task : "(unknown)") + "\n";
  section += "  PC: " + hex32(summary.exc_pc) + "\n";
#if __riscv
  section += "  Cause: " + std::to_string(summary.ex_info.mcause) + " (" +
             exceptionCauseName(summary.ex_info.mcause) + ")\n";
  section += "  Fault address (mtval): " + hex32(summary.ex_info.mtval) + "\n";
  section += "  RA: " + hex32(summary.ex_info.ra) + "  SP: " + hex32(summary.ex_info.sp) + "\n";
#else
  section += "  Cause: " + std::to_string(summary.ex_info.exc_cause) + " (" +
             exceptionCauseName(summary.ex_info.exc_cause) + ")\n";
  section += "  Fault address (excvaddr): " + hex32(summary.ex_info.exc_vaddr) + "\n";
  section += "  A0/RA: " + hex32(summary.ex_info.exc_a[0]) + "  A1/SP: " + hex32(summary.ex_info.exc_a[1]) + "\n";
  section += "  Backtrace:";
  const uint32_t depth = summary.exc_bt_info.depth > 16 ? 16 : summary.exc_bt_info.depth;
  if (depth == 0) section += " (none)";
  for (uint32_t i = 0; i < depth; ++i) section += " " + hex32(summary.exc_bt_info.bt[i]);
  if (summary.exc_bt_info.corrupted) section += " (corrupted)";
  section += "\n";
#endif
  if (!cachedCoredumpReason.empty()) section += "  Panic reason: " + cachedCoredumpReason + "\n";
  summary.app_elf_sha256[sizeof(summary.app_elf_sha256) - 1] = '\0';
  if (summary.app_elf_sha256[0] != '\0') {
    section += "  Crashing app ELF SHA-256 (prefix): " +
               std::string(reinterpret_cast<const char*>(summary.app_elf_sha256)) + "\n";
  }
  size_t imageAddr = 0;
  size_t imageSize = 0;
  if (esp_core_dump_image_get(&imageAddr, &imageSize) == ESP_OK) {
    section += "  Coredump image: " + std::to_string(imageSize) + " bytes at flash " +
               hex32(static_cast<uint32_t>(imageAddr)) + " (erased after this report is written)\n";
  }
  cachedCoredumpSection = section;

  // Short reason for the crash screen: prefer the IDF panic reason, else
  // synthesize task/cause/PC so the screen never shows "no reason" when
  // a coredump exists.
  if (!cachedCoredumpReason.empty()) {
    cachedShortReason = cachedCoredumpReason;
  } else {
    cachedShortReason = std::string(summary.exc_task[0] ? summary.exc_task : "task") + ": " +
#if __riscv
                        exceptionCauseName(summary.ex_info.mcause) + " at " + hex32(summary.exc_pc) +
                        ", fault " + hex32(summary.ex_info.mtval);
#else
                        exceptionCauseName(summary.ex_info.exc_cause) + " at " + hex32(summary.exc_pc) +
                        ", fault " + hex32(summary.ex_info.exc_vaddr);
#endif
  }
#else
  cachedCoredumpSection = "Coredump: summary API not enabled in this build.\n";
#endif
}

void eraseCoredumpAfterReport() {
#if HAL_SYSTEM_HAVE_COREDUMP_SUMMARY
  if (coredumpPresentCached && esp_core_dump_image_erase() == ESP_OK) {
    coredumpPresentCached = false;
    LOG_INF("SYS", "Coredump erased after crash report write");
  }
#endif
}

}  // namespace

void begin() {
  // On a panic reboot, preserve diagnostics until checkPanic() has tried to write them to the SD card.
  // Ordinary boots clear any stale retained diagnostics.
  if (!isRebootFromPanic()) {
    clearPanic();
  } else {
    // Panic reboot: preserve logs and panic info, but clamp logHead in case the
    // panic occurred before begin() ever ran (e.g. in a static constructor).
    // If logHead was out of range, logMessages is also garbage — clear it so
    // getLastLogs() does not dump corrupt data into the crash report.
    if (sanitizeLogHead()) {
      clearLastLogs();
    }
  }
}

void checkPanic() {
  if (isRebootFromPanic()) {
    auto panicInfo = getPanicInfo(true);
    auto file = Storage.open("/crash_report.txt", O_WRITE | O_CREAT | O_TRUNC);
    if (file) {
      const size_t written = file.write(panicInfo.c_str(), panicInfo.size());
      file.close();
      if (written == panicInfo.size()) {
        // Keep the crash data for CrashActivity (the coredump text is
        // cached in RAM), but mark it consumed so a later watchdog reset
        // cannot be mistaken for this panic.
        panicCaptureMarker = 0;
        eraseCoredumpAfterReport();
        LOG_INF("SYS", "Dumped panic info to SD card");
      } else {
        LOG_ERR("SYS", "Failed to write complete crash report (%zu of %zu bytes)", written, panicInfo.size());
      }
    } else {
      LOG_ERR("SYS", "Failed to open crash_report.txt for writing");
    }
  }
}

void clearPanic() {
  panicCaptureMarker = 0;
  panicExc.magic = 0;
  panicMessage[0] = '\0';
  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    panicStack[i].sp = 0;
  }
  clearLastLogs();
}

const char* getDeviceModel() { return BoardConfig::ACTIVE.name; }

const char* getChipModel() { return ESP.getChipModel(); }

bool getDeviceId(DeviceId& out) {
  out.fill(0);
  if (esp_efuse_mac_get_default(out.data()) != ESP_OK) {
    LOG_ERR("SYS", "Failed to read eFuse device ID");
    return false;
  }
  return true;
}

bool getWifiStationMac(DeviceId& out) {
  out.fill(0);
  if (esp_read_mac(out.data(), ESP_MAC_WIFI_STA) != ESP_OK) {
    LOG_ERR("SYS", "Failed to read Wi-Fi station MAC address");
    return false;
  }
  return true;
}

bool getChipTemperatureCelsius(float& out) {
  out = 0.0f;
  temperature_sensor_handle_t sensor = nullptr;
  const temperature_sensor_config_t config = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);

  // ESP-IDF owns two short-lived allocations here (about 112 bytes of payload);
  // its opaque handle has no supported stack/static alternative.
  if (temperature_sensor_install(&config, &sensor) != ESP_OK) {
    LOG_ERR("SYS", "Failed to install chip temperature sensor");
    return false;
  }
  if (temperature_sensor_enable(sensor) != ESP_OK) {
    LOG_ERR("SYS", "Failed to enable chip temperature sensor");
    if (temperature_sensor_uninstall(sensor) != ESP_OK) {
      LOG_ERR("SYS", "Failed to uninstall chip temperature sensor after enable failure");
    }
    return false;
  }

  const bool readOk = temperature_sensor_get_celsius(sensor, &out) == ESP_OK;
  if (!readOk) LOG_ERR("SYS", "Failed to read chip temperature");

  const bool disableOk = temperature_sensor_disable(sensor) == ESP_OK;
  if (!disableOk) LOG_ERR("SYS", "Failed to disable chip temperature sensor");

  const bool uninstallOk = temperature_sensor_uninstall(sensor) == ESP_OK;
  if (!uninstallOk) LOG_ERR("SYS", "Failed to uninstall chip temperature sensor");

  return readOk && disableOk && uninstallOk;
}

uint64_t getUptimeSeconds() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000000ULL; }

HeapInfo getHeapInfo() {
  return {static_cast<uint32_t>(ESP.getFreeHeap()), static_cast<uint32_t>(ESP.getHeapSize()),
          static_cast<uint32_t>(ESP.getMaxAllocHeap()), static_cast<uint32_t>(ESP.getFreePsram()),
          static_cast<uint32_t>(ESP.getPsramSize())};
}

static const char* resetReasonName(esp_reset_reason_t reason) {
  switch (reason) {
    case ESP_RST_PANIC:
      return "PANIC (exception/abort)";
    case ESP_RST_CPU_LOCKUP:
      return "CPU_LOCKUP";
    case ESP_RST_INT_WDT:
      return "INT_WDT";
    case ESP_RST_TASK_WDT:
      return "TASK_WDT";
    case ESP_RST_WDT:
      return "WDT (other)";
    case ESP_RST_BROWNOUT:
      return "BROWNOUT";
    case ESP_RST_POWERON:
      return "POWERON";
    case ESP_RST_SW:
      return "SW";
    case ESP_RST_DEEPSLEEP:
      return "DEEPSLEEP";
    default:
      return "OTHER";
  }
}

std::string getPanicInfo(bool full) {
  // The coredump read-back is what gives hardware exceptions a reason:
  // panicMessage is only filled on the abort() path, so it is empty for
  // exactly the crashes that most need explaining (v1.7 Xiaozhi crash:
  // PANIC + empty reason + stack dump present).
  fillCoredumpCache();
  if (!full) {
    if (panicMessage[0] != '\0') return panicMessage;
    if (!cachedShortReason.empty()) return cachedShortReason;
    if (panicExc.magic == PANIC_CAPTURE_MAGIC) {
      return std::string(exceptionCauseName(panicExc.cause)) + " at " + hex32(panicExc.pc) + ", fault " +
             hex32(panicExc.vaddr) + " (core " + std::to_string(panicExc.core) + ")";
    }
    // Still name the reset cause instead of "(no reason recorded)": a
    // lockup/watchdog with no coredump is itself the diagnosis.
    return std::string("Reset: ") + resetReasonName(esp_reset_reason()) + "; no coredump/exception record";
  }

  std::string info;
  info += "CrossPoint version: " CROSSPOINT_VERSION;
  info += "\n\nReset reason: " + std::string(resetReasonName(esp_reset_reason())) + " (" +
          std::to_string(static_cast<int>(esp_reset_reason())) + ")";
  info += "\n\nPanic reason: ";
  if (panicMessage[0] != '\0') {
    info += panicMessage;
  } else if (!cachedCoredumpReason.empty()) {
    info += cachedCoredumpReason;
  } else {
    info += "(empty: hardware exception/watchdog does not pass through panic_abort; see coredump below)";
  }
  info += "\n\n" + cachedCoredumpSection;
  if (panicExc.magic == PANIC_CAPTURE_MAGIC) {
    info += "\nRTC exception capture: PC " + hex32(panicExc.pc) + ", cause " + std::to_string(panicExc.cause) +
            " (" + exceptionCauseName(panicExc.cause) + "), fault " + hex32(panicExc.vaddr) + ", SP " +
            hex32(panicExc.sp) + ", RA " + hex32(panicExc.ra) + ", core " + std::to_string(panicExc.core) + "\n";
  }
  info += "\nLast logs:\n" + getLastLogs();
  info += "\nStack memory:\n";
  if (panicStack[0].sp == 0) {
    info += "(empty: backtrace hook not reached or stack pointer insane)\n";
  }
  for (size_t i = 0; i < MAX_PANIC_STACK_DEPTH; i++) {
    if (panicStack[i].sp == 0) {
      break;
    }
    info += hex32(panicStack[i].sp) + ": ";
    for (size_t j = 0; j < 8; j++) {
      info += hex32(panicStack[i].spp[j]) + " ";
    }
    info += "\n";
  }
  return info;
}

bool isRebootFromPanic() {
  const auto resetReason = esp_reset_reason();
  if (resetReason == ESP_RST_PANIC || resetReason == ESP_RST_CPU_LOCKUP) {
    return true;
  }

  const bool watchdogReset =
      resetReason == ESP_RST_INT_WDT || resetReason == ESP_RST_TASK_WDT || resetReason == ESP_RST_WDT;
  if (!watchdogReset) return false;
  if (panicCaptureMarker == PANIC_CAPTURE_MAGIC) return true;
  // Task/int watchdog panics write a coredump even when the RTC marker
  // was never set (a lockup may not reach the backtrace hook at all).
  return coredumpPresent();
}

}  // namespace HalSystem
