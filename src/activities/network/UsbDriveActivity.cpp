#include "UsbDriveActivity.h"
#include <LibraryBuilder.h>

#if FREEINK_CAP_USB_MSC

#include <Arduino.h>
#include <HalStorage.h>
#include <I18n.h>

#include <cstring>

#include "BleInput.h"
#include "MappedInputManager.h"
#include "SilentRestart.h"
#include "components/UITheme.h"
#include "fontIds.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include "activities/home/SamStorageActivity.h"
#endif
#ifdef SAMOS_PRODUCT
#include "sam/SamUiFont.h"
#endif

namespace {

// This screen is drawn directly with GfxRenderer instead of FreeInkUI text.
// The FUI path measured the long, space-less CJK detail strings with
// layoutText (character-level wrap, 2-3 lines reserved) but drew them via
// GfxRendererTarget::text -> wrappedText, which truncates a single
// over-wide "word" with an ellipsis instead of wrapping it; combined with
// FAST differential refresh over the previous screen and possible SD-card
// UI-font glyph loads after the card is handed to the USB host, the text
// came out garbled on device. Direct drawing with the built-in UI fonts
// (pinned in onEnter) and a full refresh per state frame avoids all three.
//
// Stack-only wrapping: at most 4 lines of 127 bytes, no heap allocation.
constexpr int kMaxLines = 4;
constexpr int kLineBytes = 128;

bool isClosingPunctuation(const char* cp, const int len) {
  // Never start a line with closing punctuation; let it overflow slightly.
  if (len == 1) return strchr(",.;:!?)", cp[0]) != nullptr;
  static constexpr const char* kClosing[] = {"，", "。", "；", "：", "、", "！", "？", "）", "」", "…"};
  for (const char* punct : kClosing) {
    if (static_cast<int>(strlen(punct)) == len && memcmp(cp, punct, len) == 0) return true;
  }
  return false;
}

int wrapTextLines(const GfxRenderer& renderer, const int fontId, const char* text, const int maxWidth,
                  const EpdFontFamily::Style style, char lines[][kLineBytes]) {
  int count = 0;
  int lineLen = 0;
  lines[0][0] = '\0';
  const char* p = text;
  while (*p != '\0' && count < kMaxLines) {
    const auto lead = static_cast<unsigned char>(*p);
    int cpLen = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
    for (int i = 1; i < cpLen; ++i) {
      if ((static_cast<unsigned char>(p[i]) & 0xC0) != 0x80) {
        cpLen = 1;  // malformed sequence: advance one byte, never split a valid codepoint
        break;
      }
    }
    if (lineLen == 0 && *p == ' ') {
      ++p;
      continue;
    }
    char candidate[kLineBytes];
    if (lineLen + cpLen >= kLineBytes) break;
    memcpy(candidate, lines[count], lineLen);
    memcpy(candidate + lineLen, p, cpLen);
    candidate[lineLen + cpLen] = '\0';
    if (lineLen > 0 && renderer.getTextWidth(fontId, candidate, style) > maxWidth &&
        !isClosingPunctuation(p, cpLen)) {
      ++count;
      if (count >= kMaxLines) break;
      lineLen = 0;
      lines[count][0] = '\0';
      continue;  // retry this codepoint at the start of the next line
    }
    memcpy(lines[count], candidate, lineLen + cpLen + 1);
    lineLen += cpLen;
    p += cpLen;
  }
  return lineLen > 0 || count == 0 ? count + 1 : count;
}

struct TextBlock {
  char lines[kMaxLines][kLineBytes];
  int count = 0;
  int fontId = 0;
  EpdFontFamily::Style style = EpdFontFamily::REGULAR;
};

}  // namespace

void UsbDriveActivity::onEnter() {
  bleinput::stop();
  Activity::onEnter();
#ifdef SAMOS_PRODUCT
  // Pin the UI font ids to the built-in faces (with the built-in CJK
  // fallback) before the SD card is handed to the host, so no glyph load
  // can touch the card while this screen is up.
  sam::applyUiFont(renderer);
#endif

  // Show the safety instructions before giving the raw SD card to the USB host.
  requestUpdateAndWait();
  if (!Storage.beginUsbDrive()) {
    LOG_ERR("USB", "Unable to start USB Drive");
    preparing = false;
    startFailed = true;
    state = State::IoError;
    startFailureStartedAt = millis();
    requestUpdate();
    return;
  }

  preparing = false;
  state = State::WaitingForHost;
  hostWaitStartedAt = millis();
  requestUpdate();
}

void UsbDriveActivity::onExit() {
  if (!restartRequested) Storage.endUsbDrive();
#ifdef SAMOS_LEGACY_PRODUCT
  SamStorageActivity::invalidateScan();  // files may have arrived or left
#endif
  // Only once the card is ours again; on the restart path the host still owns
  // it and the next boot's verify sees the changes anyway.
  if (!restartRequested) library::markLibraryIndexDirty();
  Activity::onExit();
}

void UsbDriveActivity::loop() {
  if (!startFailed) {
    const State nextState = Storage.usbDriveState();
    if (nextState != state) {
      state = nextState;
      requestUpdate();
    }
  }

  // A battery-powered USB device may stay mounted after cable removal. End
  // sustained suspend sessions too; host sleep intentionally has the same policy.
  if (state == State::Connected && Storage.usbDriveHostSuspended()) {
    if (!hostSuspendPending) {
      hostSuspendPending = true;
      hostSuspendStartedAt = millis();
    } else if (millis() - hostSuspendStartedAt >= HOST_SUSPEND_TIMEOUT_MS) {
      LOG_INF("USB", "USB Drive host suspend timed out; ending session");
      // endUsbDrive() soft-disconnects before teardown and reboot.
      restartToHome();
      return;
    }
  } else {
    hostSuspendPending = false;
  }

  if (state == State::WaitingForHost && millis() - hostWaitStartedAt >= HOST_WAIT_TIMEOUT_MS) {
    LOG_INF("USB", "USB Drive host wait timed out");
    restartToHome();
    return;
  }

  if (startFailed && millis() - startFailureStartedAt >= START_FAILURE_TIMEOUT_MS) {
    LOG_INF("USB", "USB Drive startup failure timed out");
    restartToHome();
    return;
  }

  if (!startFailed && state == State::IoError) {
    if (!forcedDisconnectRequested) {
      forcedDisconnectRequested = true;
      forcedDisconnectRequestedAt = millis();
      LOG_ERR("USB", "USB Drive I/O error; disconnecting host");
      if (!Storage.disconnectUsbDriveHost()) {
        LOG_ERR("USB", "Unable to request USB Drive host disconnect");
      }
    } else if (millis() - forcedDisconnectRequestedAt >= FORCED_DISCONNECT_TIMEOUT_MS) {
      LOG_ERR("USB", "USB Drive host disconnect timed out; forcing restart");
      restartToHome();
    }
    return;
  }

  const bool canExitWithInput = state == State::WaitingForHost || startFailed;
  if (canExitWithInput && (mappedInput.wasPressed(MappedInputManager::Button::Back) ||
                           mappedInput.wasPressed(MappedInputManager::Button::Power) || mappedInput.wasHomeGesture())) {
    restartToHome();
    return;
  }

  if (state == State::Ejected || state == State::Disconnected || state == State::Unsupported) {
    restartToHome();
  }
}

void UsbDriveActivity::render(RenderLock&&) {
  const char* message = nullptr;
  const char* detail = nullptr;
  const char* secondaryDetail = nullptr;
  if (preparing) {
    message = tr(STR_USB_DRIVE_PREPARING);
    detail = tr(STR_USB_DRIVE_EJECT_HINT);
  } else {
    switch (state) {
      case State::WaitingForHost:
        message = tr(STR_USB_DRIVE_WAITING);
        break;
      case State::Connected:
        message = tr(STR_USB_DRIVE_CONNECTED);
        detail = tr(STR_USB_DRIVE_CONNECT_DELAY);
        secondaryDetail = tr(STR_USB_DRIVE_EJECT_HINT);
        break;
      case State::IoError:
        message = startFailed ? tr(STR_USB_DRIVE_START_ERROR) : tr(STR_USB_DRIVE_ERROR);
        break;
      case State::Ejected:
      case State::Disconnected:
      case State::Unsupported:
        return;
    }
  }

  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_USB_DRIVE));

  const bool inx = SETTINGS.uiTheme == CrossPointSettings::INX;
  const int messageFont = inx ? UI_12_FONT_ID : UI_10_FONT_ID;
  const int detailFont = inx ? UI_10_FONT_ID : SMALL_FONT_ID;
  const int bodyX = metrics.contentSidePadding;
  const int bodyY = metrics.topPadding + metrics.headerHeight;
  const int bodyWidth = pageWidth - metrics.contentSidePadding * 2;
  const int bodyHeight = pageHeight - bodyY - metrics.buttonHintsHeight;
  constexpr int kBlockGap = 16;

  TextBlock blocks[3];
  int blockCount = 0;
  const auto addBlock = [&](const char* text, const int fontId, const EpdFontFamily::Style style) {
    if (!text) return;
    TextBlock& block = blocks[blockCount++];
    block.fontId = fontId;
    block.style = style;
    block.count = wrapTextLines(renderer, fontId, text, bodyWidth, style, block.lines);
  };
  addBlock(message, messageFont, EpdFontFamily::BOLD);
  addBlock(detail, detailFont, EpdFontFamily::REGULAR);
  addBlock(secondaryDetail, detailFont, EpdFontFamily::REGULAR);

  int totalHeight = 0;
  for (int i = 0; i < blockCount; ++i) {
    totalHeight += blocks[i].count * renderer.getLineHeight(blocks[i].fontId);
    if (i + 1 < blockCount) totalHeight += kBlockGap;
  }
  int y = bodyY + (bodyHeight > totalHeight ? (bodyHeight - totalHeight) / 2 : 0);
  for (int i = 0; i < blockCount; ++i) {
    const TextBlock& block = blocks[i];
    const int lineHeight = renderer.getLineHeight(block.fontId);
    for (int line = 0; line < block.count; ++line) {
      const int textWidth = renderer.getTextWidth(block.fontId, block.lines[line], block.style);
      renderer.drawText(block.fontId, bodyX + (bodyWidth - textWidth) / 2, y, block.lines[line], true, block.style);
      y += lineHeight;
    }
    y += kBlockGap;
  }

  if (state == State::WaitingForHost || startFailed) {
    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  }
  // State frames are rare (preparing/waiting/connected/error): full refresh
  // so no differential-refresh residue from the previous screen can mangle
  // the text.
  renderer.displayBuffer(HalDisplay::FULL_REFRESH);
}

void UsbDriveActivity::restartToHome() {
  if (restartRequested) return;
  restartRequested = true;
  Storage.endUsbDrive();
  delay(20);
  restartToHomeAfterStorageHandoff();
}

#endif  // FREEINK_CAP_USB_MSC
