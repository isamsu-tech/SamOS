#ifdef SAMOS_PRODUCT
#include "XiaozhiActivity.h"

#include <HalDisplay.h>
#include <I18n.h>
#include <WiFi.h>
#include <ZhConvert.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "sam/SamUiFont.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "sam/SamAudio.h"
#include "sam/SamData.h"

namespace {
constexpr int kMargin = 24;
constexpr int kGap = 12;
constexpr int kHeaderGap = 20;  // keep in sync with Recorder/Music pages
// Status card height: v2.1 adds one text line (104 -> 132). The
// conversation panel below shrinks by the same amount because
// panelRect() spans card-bottom+gap to talk-button-top-gap; the
// talk button stays anchored to the bottom, so the three bands
// never overlap or push each other.
constexpr int kStatusCardH = 132;
constexpr int kTalkButtonH = 84;

bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

void drawCentered(const GfxRenderer& renderer, int fontId, const Rect& rect, int y, const char* text, bool black,
                  EpdFontFamily::Style style = EpdFontFamily::REGULAR) {
  // Short fixed labels only (already wrapped by the caller when long);
  // never ellipsis-truncate.
  const int tw = renderer.getTextWidth(fontId, text, style);
  renderer.drawText(fontId, rect.x + (rect.width - tw) / 2, y, text, black, style);
}

// Display-layer Simplified -> Traditional for server text (the public
// Xiaozhi server replies in Simplified). Original strings stay untouched.
std::string toTraditional(const std::string& text) {
  if (text.empty()) return text;
  char* converted = zh_convert_utf8_dup(text.c_str(), text.size(), ZH_CONVERT_TO_TRADITIONAL, nullptr);
  if (!converted) return text;
  std::string out(converted);
  free(converted);
  return out;
}

// Full wrap that never truncates. GfxRenderer::wrappedText only breaks on
// spaces, so a spaceless Chinese reply counts as one over-wide "word" and
// comes back as a single ellipsis-truncated line (the v1.9 "台北現…"
// photo). This wraps per UTF-8 codepoint instead: CJK breaks anywhere,
// Latin words prefer breaking at the last space, closing punctuation is
// pulled down with the previous character instead of starting a line,
// and every character of the input ends up on some line.
bool isClosingPunct(const std::string& cp) {
  static constexpr const char* kClosing[] = {"，", "。", "！", "？", "、", "；", "：", "）", "」",
                                             "』", "】", "》", "〉", "…",  "·",  ",",  ".",  "!",
                                             "?",  ";",  ":",  ")",  "]",  "}",  "%"};
  for (const char* p : kClosing)
    if (cp == p) return true;
  return false;
}

bool isOpeningPunct(const std::string& cp) {
  static constexpr const char* kOpening[] = {"（", "「", "『", "【", "《", "〈", "(", "[", "{"};
  for (const char* p : kOpening)
    if (cp == p) return true;
  return false;
}

// Byte offset of the last UTF-8 codepoint in `s` (s must be non-empty).
size_t lastCodepointStart(const std::string& s) {
  size_t i = s.size() - 1;
  while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
  return i;
}

std::vector<std::string> wrapFullText(const GfxRenderer& renderer, const int fontId, const std::string& text,
                                      const int maxWidth) {
  std::vector<std::string> lines;
  if (maxWidth <= 0) return lines;
  // Split into paragraphs first so blank lines survive but a trailing
  // newline does not add a phantom empty line at the tail.
  std::vector<std::string> paragraphs;
  size_t start = 0;
  while (start <= text.size()) {
    const size_t nl = text.find('\n', start);
    paragraphs.push_back(text.substr(start, nl == std::string::npos ? std::string::npos : nl - start));
    if (nl == std::string::npos) break;
    start = nl + 1;
  }
  while (paragraphs.size() > 1 && paragraphs.back().empty()) paragraphs.pop_back();

  for (const std::string& para : paragraphs) {
    std::string line;
    const auto flush = [&]() {
      while (!line.empty() && line.back() == ' ') line.pop_back();
      lines.push_back(line);
      line.clear();
    };
    size_t i = 0;
    while (i < para.size()) {
      const unsigned char lead = static_cast<unsigned char>(para[i]);
      size_t len = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2 : (lead & 0xF0) == 0xE0 ? 3 : 4;
      if (i + len > para.size()) len = para.size() - i;
      std::string cp = para.substr(i, len);
      if (cp == "\r" || cp == "\t") cp = " ";
      if (cp == " " && line.empty()) {
        i += len;
        continue;
      }
      if (line.empty() || renderer.getTextWidth(fontId, (line + cp).c_str()) <= maxWidth) {
        line += cp;
        i += len;
        continue;
      }
      // `cp` does not fit on this line.
      if (cp == " ") {
        flush();
        i += len;
        continue;
      }
      const size_t lastStart = lastCodepointStart(line);
      const std::string lastCp = line.substr(lastStart);
      if ((isClosingPunct(cp) || isOpeningPunct(lastCp)) && lastStart > 0) {
        // Kinsoku: never start a line with closing punctuation and never
        // end one with opening punctuation; pull the last character down.
        std::string tail = lastCp;
        line.erase(lastStart);
        flush();
        line = tail + cp;
        i += len;
        continue;
      }
      const size_t sp = line.rfind(' ');
      if (sp != std::string::npos && sp > 0 && (line.size() - sp - 1) * 2 <= line.size()) {
        // Latin word crossing the edge: break at the last space instead
        // of mid-word (only when the carried word is the shorter half,
        // so a stray early space in CJK text wastes no line).
        std::string tail = line.substr(sp + 1);
        line.erase(sp);
        flush();
        line = tail;
        continue;  // retry cp after the carried word
      }
      flush();  // break before cp; it starts the next line
    }
    if (!line.empty() || para.empty()) flush();
  }
  return lines;
}
}  // namespace

using sam::xiaozhi::ErrorCode;
using sam::xiaozhi::Phase;
using sam::xiaozhi::Snapshot;

XiaozhiActivity::XiaozhiActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : Activity("Xiaozhi", renderer, mappedInput) {}

Rect XiaozhiActivity::statusCardRect() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int top = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing + kHeaderGap;
  return Rect{kMargin, top, renderer.getScreenWidth() - 2 * kMargin, kStatusCardH};
}

// Bottom band split side by side: hold-to-talk (wide, left) and
// text input (right), kGap apart so hit regions never touch.
Rect XiaozhiActivity::talkButtonRect() const {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int bottom = renderer.getScreenHeight() - metrics.buttonHintsHeight - 12;
  const int totalW = renderer.getScreenWidth() - 2 * kMargin;
  const int textW = 152;
  return Rect{kMargin, bottom - kTalkButtonH, totalW - textW - kGap, kTalkButtonH};
}

Rect XiaozhiActivity::textButtonRect() const {
  const Rect talk = talkButtonRect();
  const int totalW = renderer.getScreenWidth() - 2 * kMargin;
  const int textW = 152;
  return Rect{kMargin + totalW - textW, talk.y, textW, kTalkButtonH};
}

Rect XiaozhiActivity::panelRect() const {
  const Rect card = statusCardRect();
  const Rect talk = talkButtonRect();
  const int y = card.y + card.height + kGap;
  return Rect{kMargin, y, renderer.getScreenWidth() - 2 * kMargin, talk.y - kGap - y};
}

void XiaozhiActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  sam::loadZhConvertTables();  // SD OpenCC tables; built-in tables are the fallback
  auto& audio = sam::SamAudio::instance();
  audioBusy_ = audio.isRecording();
  if (!audioBusy_) {
    // The Xiaozhi worker claims the shared speaker/mic bus with its
    // own AudioManager/Microphone; SamAudio must release BOTH claims
    // first. stopPlayback() alone left a residual SamAudio mic claim
    // (e.g. after recording) that kept the bus alive with stale
    // channel state and blocked Xiaozhi's mic claim -- the v2.0
    // "second attempt mic cannot start" failure. shutdownForSleep()
    // stops playback AND ends the mic (not recording here, checked
    // above). Music/pronunciation playback does not resume.
    audio.shutdownForSleep();
    client_.setVolume(audio.volume());
    wantRunning_ = true;
    client_.start();
  }
  talkArmed_ = false;
  talkHeld_ = false;
  unsentText_.clear();
  prevTurnSeq_ = client_.snapshot().userTurnSeq;
  haveShown_ = false;
  scrollFirstLine_ = 0;
  followTail_ = true;
  totalLines_ = 0;
  pageLines_ = 1;
  requestUpdate();
}

void XiaozhiActivity::onExit() {
  wantRunning_ = false;
  client_.setTalkHeld(false);
  client_.stop();  // joins the worker; socket/audio fully released
  Activity::onExit();
}

void XiaozhiActivity::onReturnFromPushedActivity() {
  // The tap/keypress that closed the pushed page (keyboard OK, Wi-Fi
  // pick) must be released before it can start an utterance.
  talkArmed_ = false;
  talkHeld_ = false;
  client_.setTalkHeld(false);
  requestUpdate();
}

void XiaozhiActivity::prepareForSleep() {
  // Standby/sleep must not leave a live socket or claimed audio bus.
  // wantRunning_ stays set so loop() reconnects after wake.
  client_.setTalkHeld(false);
  client_.stop();
}

bool XiaozhiActivity::preventAutoSleep() {
  const Phase phase = client_.snapshot().phase;
  // Queued typed text must not be dropped by a standby stop() while
  // the session is down and waiting to reconnect.
  return phase == Phase::Connecting || phase == Phase::Activating || phase == Phase::Listening ||
         phase == Phase::Thinking || phase == Phase::Speaking || client_.hasPendingText() || !unsentText_.empty();
}

void XiaozhiActivity::scrollPage(const int dir) {
  const int maxFirst = std::max(0, totalLines_ - pageLines_);
  const int current = followTail_ ? maxFirst : std::clamp(scrollFirstLine_, 0, maxFirst);
  if (dir < 0) {
    followTail_ = false;
    scrollFirstLine_ = std::max(0, current - pageLines_);
  } else {
    scrollFirstLine_ = std::min(maxFirst, current + pageLines_);
    if (scrollFirstLine_ >= maxFirst) followTail_ = true;  // back at the tail: follow new text again
  }
  requestUpdate();
}

void XiaozhiActivity::openWifiPicker() {
  startActivityForResultWith<WifiSelectionActivity>(
      [this](const ActivityResult& result) {
        if (!result.isCancelled && WiFi.status() == WL_CONNECTED) client_.requestReconnect();
        requestUpdate();
      },
      true);
}

void XiaozhiActivity::openTextInput() {
  // KeyboardEntryActivity is the shared text field: on SamOS it opens
  // in the Zhuyin IME (Latin/symbols one language key away). Works in
  // any phase: the client queues the text, reconnects once if the
  // session is down, and sends when connected. Cancel/empty sends
  // nothing.
  startActivityForResultWith<KeyboardEntryActivity>(
      [this](const ActivityResult& result) {
        talkArmed_ = false;
        if (!result.isCancelled) {
          const std::string text = std::get<KeyboardResult>(result.data).text;
          if (!text.empty() && !client_.sendText(text)) unsentText_ = text;
        }
        requestUpdate();
      },
      tr(STR_SAM_XZ_TEXT_INPUT), std::string(), 600, InputType::Text);
}

std::string XiaozhiActivity::errorText(const Snapshot& snap) const {
  if (audioBusy_) return tr(STR_SAM_XZ_ERR_BUSY);
  switch (snap.error) {
    case ErrorCode::None: return "";
    case ErrorCode::NoWifi: return tr(STR_SAM_XZ_NO_WIFI);
    case ErrorCode::OtaFailed: return tr(STR_SAM_XZ_ERR_OTA);
    case ErrorCode::ActivationFailed: return tr(STR_SAM_XZ_ERR_ACTIVATION);
    case ErrorCode::WsFailed: return tr(STR_SAM_XZ_ERR_WS);
    case ErrorCode::HelloTimeout: return tr(STR_SAM_XZ_ERR_HELLO);
    case ErrorCode::MicFailed: return tr(STR_SAM_XZ_ERR_MIC);
    case ErrorCode::SpeakerFailed: return tr(STR_SAM_XZ_ERR_SPEAKER);
    case ErrorCode::Disconnected: return tr(STR_SAM_XZ_ERR_DISCONNECTED);
    case ErrorCode::ServerAlert:
      // Short label in the status card; the full detail is wrapped in
      // the conversation panel below, never truncated into the title.
      return tr(STR_SAM_XZ_ERR_ALERT);
    case ErrorCode::Timeout: return tr(STR_SAM_XZ_ERR_TIMEOUT);
    case ErrorCode::AudioBusy: return tr(STR_SAM_XZ_ERR_BUSY);
  }
  return "";
}

std::string XiaozhiActivity::statusText(const Snapshot& snap) const {
  if (audioBusy_) return tr(STR_SAM_XZ_ERR_BUSY);
  // Mic/audio-session retry progress (麥克風重試 n/3) outranks phase.
  if (snap.errorDetail.rfind("麥克風重試", 0) == 0) return snap.errorDetail;
  switch (snap.phase) {
    case Phase::Idle:
    case Phase::Connecting: return tr(STR_SAM_XZ_CONNECTING);
    case Phase::NoWifi: return tr(STR_SAM_XZ_NO_WIFI);
    case Phase::Activating: return tr(STR_SAM_XZ_ACTIVATING);
    case Phase::Ready: return tr(STR_SAM_XZ_READY);
    case Phase::Listening: return tr(STR_SAM_XZ_LISTENING);
    case Phase::Thinking: return tr(STR_SAM_XZ_THINKING);
    case Phase::Speaking: return tr(STR_SAM_XZ_SPEAKING);
    case Phase::Error: return errorText(snap);
  }
  return "";
}

void XiaozhiActivity::loop() {
  // Reconnect after standby wake (prepareForSleep stopped the
  // worker). Release SamAudio's claims again first: an alarm tone
  // or other playback during standby may have re-claimed the bus.
  if (wantRunning_ && !audioBusy_ && !client_.running()) {
    auto& audio = sam::SamAudio::instance();
    if (audio.isRecording()) {
      audioBusy_ = true;
      wantRunning_ = false;
    } else {
      audio.shutdownForSleep();
      client_.start();
    }
  }

  // Typed text that could not be queued yet (worker was restarting).
  if (!unsentText_.empty() && client_.sendText(unsentText_)) unsentText_.clear();

  const Snapshot snap = client_.snapshot();

  // Push-to-talk: the original voice-dialogue key (BOOT, logical Confirm)
  // or holding the on-screen button. The entry press/tap that opened
  // this page must be released first so it cannot start an utterance.
  int touchX = 0;
  int touchY = 0;
  const bool touchDown = mappedInput.isScreenTouchHeld(touchX, touchY);
  // Once talking, finger drift outside the button must not cut the
  // utterance (v3.18: server sometimes heard only the first word);
  // any continued contact keeps the hold until actual release.
  const bool touchHeld = touchDown && (talkHeld_ || inRect(touchX, touchY, talkButtonRect()));
  const bool keyHeld = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  if (!talkArmed_ && !keyHeld && !touchDown) talkArmed_ = true;
  bool held = talkArmed_ && (keyHeld || touchHeld) && !audioBusy_;
  // Release hangover: a brief touch/key dropout (<350 ms) mid-hold
  // must not end the utterance early; only a sustained release does.
  if (held) {
    talkReleaseSinceMs_ = 0;
  } else if (talkHeld_) {
    const uint32_t nowMs = millis();
    if (talkReleaseSinceMs_ == 0) talkReleaseSinceMs_ = nowMs;
    if (nowMs - talkReleaseSinceMs_ < 350) held = true;
  }
  if (held != talkHeld_) {
    talkHeld_ = held;
    client_.setTalkHeld(held);
    requestUpdate();
  }

  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (!audioBusy_ && inRect(tapX, tapY, textButtonRect())) {
      openTextInput();
      return;
    }
    if (snap.phase == Phase::NoWifi && (inRect(tapX, tapY, statusCardRect()) || inRect(tapX, tapY, talkButtonRect()))) {
      openWifiPicker();
      return;
    }
    if (snap.phase == Phase::Error && (inRect(tapX, tapY, statusCardRect()) || inRect(tapX, tapY, talkButtonRect()))) {
      client_.requestReconnect();
      requestUpdate();
      return;
    }
    // Conversation paging: tap the panel's top half for the previous
    // page, bottom half for the next. The talk button is outside the
    // panel, so this never fights push-to-talk.
    const Rect panel = panelRect();
    if (inRect(tapX, tapY, panel)) {
      scrollPage(tapY < panel.y + panel.height / 2 ? -1 : +1);
      return;
    }
  }
  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    scrollPage(+1);  // finger up: reveal later lines
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    scrollPage(-1);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    scrollPage(-1);
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    scrollPage(+1);
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    auto& audio = sam::SamAudio::instance();
    audio.volumeStep(+1);
    client_.setVolume(audio.volume());
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    auto& audio = sam::SamAudio::instance();
    audio.volumeStep(-1);
    client_.setVolume(audio.volume());
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    activityManager.goToApps();
    return;
  }

  // Repaint when the worker published something new. Listening level /
  // elapsed time are bucketed so e-ink is not refreshed every frame.
  const uint32_t now = millis();
  if (now - lastRenderCheckMs_ >= 100) {
    lastRenderCheckMs_ = now;
    const bool changed = !haveShown_ || snap.phase != shown_.phase || snap.activationCode != shown_.activationCode ||
                         snap.userText != shown_.userText || snap.userTurnSeq != shown_.userTurnSeq ||
                         snap.assistantText != shown_.assistantText ||
                         snap.error != shown_.error || snap.errorDetail != shown_.errorDetail ||
                         snap.listenMs / 1000 != shown_.listenMs / 1000 || snap.level / 25 != shown_.level / 25;
    if (changed) requestUpdate();
  }
}

void XiaozhiActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  renderer.clearScreen();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, tr(STR_SAM_XZ_TITLE));

  const Snapshot snap = client_.snapshot();
  shown_ = snap;
  haveShown_ = true;

  // Status card: phase, hint/error detail, volume.
  const Rect card = statusCardRect();
  renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 12, true);
  const std::string status = statusText(snap);
  renderer.drawText(UI_12_FONT_ID, card.x + 18, card.y + 16, status.c_str(), true, EpdFontFamily::BOLD);
  std::string sub;
  if (snap.phase == Phase::NoWifi) {
    sub = tr(STR_SAM_XZ_WIFI_PICK);
  } else if (snap.phase == Phase::Error) {
    sub = std::string(tr(STR_SAM_XZ_RETRY));
    // errorDetail carries local diagnostics (SPK_* heap numbers) for the
    // log; never render it in the status card -- it overflowed the card
    // on device (v2.1 photo). ServerAlert text goes to the panel below.
  } else if (snap.phase == Phase::Listening) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lu.%lus", static_cast<unsigned long>(snap.listenMs / 1000),
             static_cast<unsigned long>((snap.listenMs % 1000) / 100));
    sub = buf;
  } else if (!errorText(snap).empty() && (snap.phase == Phase::Ready || snap.phase == Phase::Speaking)) {
    sub = errorText(snap);  // e.g. last reply timed out
  } else {
    sub = tr(STR_SAM_XZ_HINT);
  }
  const auto subLines = wrapFullText(renderer, SMALL_FONT_ID, sub, card.width - 130);
  int subY = card.y + 56;
  const int maxSubLines = std::max(1, (card.height - 56 - 8) / renderer.getLineHeight(SMALL_FONT_ID));
  for (size_t li = 0; li < subLines.size() && li < static_cast<size_t>(maxSubLines); ++li) {
    const std::string& line = subLines[li];
    renderer.drawText(SMALL_FONT_ID, card.x + 18, subY, line.c_str());
    subY += renderer.getLineHeight(SMALL_FONT_ID);
  }
  char volText[32];
  snprintf(volText, sizeof(volText), tr(STR_SAM_VOLUME),
           static_cast<unsigned>(sam::SamAudio::instance().volume()));
  const int vw = renderer.getTextWidth(SMALL_FONT_ID, volText);
  renderer.drawText(SMALL_FONT_ID, card.x + card.width - 18 - vw, card.y + 56, volText);

  // Conversation / activation panel.
  const Rect panel = panelRect();
  renderer.drawRoundedRect(panel.x, panel.y, panel.width, panel.height, 1, 12, true);
  const int textW = panel.width - 36;
  totalLines_ = 0;  // conversation branch below sets the real count
  if (snap.phase == Phase::Activating && !snap.activationCode.empty()) {
    drawCentered(renderer, UI_12_FONT_ID, panel, panel.y + 28, tr(STR_SAM_XZ_ACTIVATING), true, EpdFontFamily::BOLD);
    // 6-digit code, spaced out for readability across the room.
    std::string spaced;
    for (const char c : snap.activationCode) {
      if (!spaced.empty()) spaced += ' ';
      spaced += c;
    }
    drawCentered(renderer, NOTOSANS_18_FONT_ID, panel, panel.y + 76, spaced.c_str(), true, EpdFontFamily::BOLD);
    const auto steps = wrapFullText(renderer, UI_10_FONT_ID, tr(STR_SAM_XZ_ACTIVATE_STEPS), textW);
    int y = panel.y + 76 + renderer.getLineHeight(NOTOSANS_18_FONT_ID) + 24;
    for (size_t li = 0; li < steps.size() && li < 4; ++li) {
      const std::string& line = steps[li];
      drawCentered(renderer, UI_10_FONT_ID, panel, y, line.c_str(), true);
      y += renderer.getLineHeight(UI_10_FONT_ID) + 4;
    }
    drawCentered(renderer, SMALL_FONT_ID, panel, y + 8, tr(STR_SAM_XZ_WAIT_BIND), true);
  } else if (history_.empty() && snap.userText.empty() && snap.assistantText.empty() &&
             !(snap.error == ErrorCode::ServerAlert && !snap.errorDetail.empty())) {
    drawCentered(renderer, UI_10_FONT_ID, panel, panel.y + panel.height / 2 - 14, tr(STR_SAM_XZ_EMPTY_HINT), true);
  } else {
    // Larger conversation font, full per-character wrap (never an
    // ellipsis), Simplified -> Traditional at the display layer. When
    // the text outgrows the panel it pages: followTail_ keeps the
    // newest page in view as sentences arrive, and the reader can page
    // back through all of it (tap panel / swipe / Left-Right keys).
    const int lineH = renderer.getLineHeight(sam::SAM_XZ_FONT_ID) + 6;
    // Archive the previous turn when a new user turn (STT or typed
    // text) replaces it; the sequence number catches repeats of the
    // same text, which a string comparison would miss.
    if (!snap.userText.empty() && snap.userTurnSeq != prevTurnSeq_) {
      if (!prevUser_.empty() || !prevAssistant_.empty()) {
        history_.emplace_back(prevUser_, prevAssistant_);
        if (history_.size() > 20) history_.erase(history_.begin());
      }
      followTail_ = true;
      prevAssistant_.clear();
      prevTurnSeq_ = snap.userTurnSeq;
    }
    prevUser_ = snap.userText;
    if (!snap.assistantText.empty()) prevAssistant_ = snap.assistantText;
    std::vector<std::string> lines;
    const auto appendTurn = [&](const std::string& user, const std::string& assistant) {
      if (!user.empty()) {
        if (!lines.empty()) lines.push_back("");
        lines.push_back(std::string(tr(STR_SAM_XZ_YOU)) + "：");
        const auto wrapped = wrapFullText(renderer, sam::SAM_XZ_FONT_ID, toTraditional(user), textW);
        lines.insert(lines.end(), wrapped.begin(), wrapped.end());
      }
      if (!assistant.empty()) {
        if (!lines.empty()) lines.push_back("");
        lines.push_back(std::string(tr(STR_SAM_XZ_ASSISTANT)) + "：");
        const auto wrapped = wrapFullText(renderer, sam::SAM_XZ_FONT_ID, toTraditional(assistant), textW);
        lines.insert(lines.end(), wrapped.begin(), wrapped.end());
      }
    };
    for (const auto& turn : history_) appendTurn(turn.first, turn.second);
    if (!snap.userText.empty()) {
      if (!lines.empty()) lines.push_back("");
      lines.push_back(std::string(tr(STR_SAM_XZ_YOU)) + "：");
      const auto wrapped = wrapFullText(renderer, sam::SAM_XZ_FONT_ID, toTraditional(snap.userText), textW);
      lines.insert(lines.end(), wrapped.begin(), wrapped.end());
    }
    if (!snap.assistantText.empty()) {
      if (!lines.empty()) lines.push_back("");
      lines.push_back(std::string(tr(STR_SAM_XZ_ASSISTANT)) + "：");
      const auto wrapped = wrapFullText(renderer, sam::SAM_XZ_FONT_ID, toTraditional(snap.assistantText), textW);
      lines.insert(lines.end(), wrapped.begin(), wrapped.end());
    }
    if (lines.empty() && snap.error == ErrorCode::ServerAlert && !snap.errorDetail.empty()) {
      // Server alert detail: same full wrap + paging as dialogue.
      lines.push_back(std::string(tr(STR_SAM_XZ_ERR_ALERT)) + "：");
      const auto wrapped = wrapFullText(renderer, sam::SAM_XZ_FONT_ID, toTraditional(snap.errorDetail), textW);
      lines.insert(lines.end(), wrapped.begin(), wrapped.end());
    }
    const int indicatorH = renderer.getLineHeight(SMALL_FONT_ID);
    constexpr int kIndicatorBottomPad = 14;  // keep page count off the border (v2.8)
    int maxLines = std::max(1, (panel.height - 32) / lineH);
    const bool paged = static_cast<int>(lines.size()) > maxLines;
    if (paged) maxLines = std::max(1, (panel.height - 16 - indicatorH - kIndicatorBottomPad) / lineH);
    totalLines_ = static_cast<int>(lines.size());
    pageLines_ = maxLines;
    const int maxFirst = std::max(0, totalLines_ - maxLines);
    const int first = followTail_ ? maxFirst : std::clamp(scrollFirstLine_, 0, maxFirst);
    scrollFirstLine_ = first;
    int y = panel.y + 16;
    for (int i = first; i < std::min(totalLines_, first + maxLines); ++i) {
      if (!lines[static_cast<size_t>(i)].empty())
        renderer.drawText(sam::SAM_XZ_FONT_ID, panel.x + 18, y, lines[static_cast<size_t>(i)].c_str());
      y += lineH;
    }
    if (paged) {
      const int pages = (totalLines_ + maxLines - 1) / maxLines;
      const int page = first >= maxFirst ? pages : first / maxLines + 1;
      char pageText[24];
      snprintf(pageText, sizeof(pageText), "%d/%d", page, pages);
      const int pw = renderer.getTextWidth(SMALL_FONT_ID, pageText);
      const int py = panel.y + panel.height - kIndicatorBottomPad - indicatorH;
      const int triY = py + (indicatorH - 9) / 2;
      // Small up/down triangles left of the page count: more text above /
      // below. Dimmed by omission when that direction is exhausted.
      // cx anchors the up triangle (cx-6..cx+6); the down triangle spans
      // cx+12..cx+24, so cx must sit 32 px left of the text for the down
      // triangle's right edge to clear it by 8 px (at -16 it overlapped
      // the digits by 8 px, v2.8 real-device photo).
      const int cx = panel.x + panel.width - 18 - pw - 32;
      if (first > 0) {
        const int xs[3] = {cx - 6, cx + 6, cx};
        const int ys[3] = {triY + 9, triY + 9, triY};
        renderer.fillPolygon(xs, ys, 3, true);
      }
      if (first < maxFirst) {
        const int xs[3] = {cx + 12, cx + 24, cx + 18};
        const int ys[3] = {triY, triY, triY + 9};
        renderer.fillPolygon(xs, ys, 3, true);
      }
      renderer.drawText(SMALL_FONT_ID, panel.x + panel.width - 18 - pw, py, pageText);
    }
  }

  // Hold-to-talk button (filled while held / listening).
  const Rect talk = talkButtonRect();
  const bool active = talkHeld_ || snap.phase == Phase::Listening;
  if (active) {
    renderer.fillRoundedRect(talk.x, talk.y, talk.width, talk.height, 14, Color::Black);
  } else {
    renderer.drawRoundedRect(talk.x, talk.y, talk.width, talk.height, 3, 14, true);
  }
  const char* talkLabel = snap.phase == Phase::NoWifi    ? tr(STR_SAM_XZ_WIFI_PICK)
                          : snap.phase == Phase::Error   ? tr(STR_SAM_XZ_RETRY)
                          : snap.phase == Phase::Listening ? tr(STR_SAM_XZ_LISTENING)
                                                           : tr(STR_SAM_XZ_HOLD);
  drawCentered(renderer, UI_12_FONT_ID, talk, talk.y + (talk.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2,
               talkLabel, !active, EpdFontFamily::BOLD);
  if (snap.phase == Phase::Listening) {
    // Mic level bar inside the button.
    const Rect bar{talk.x + 24, talk.y + talk.height - 18, talk.width - 48, 8};
    renderer.drawRoundedRect(bar.x, bar.y, bar.width, bar.height, 1, 4, false);
    const int filled = (bar.width - 4) * std::min(100, snap.level) / 100;
    if (filled > 0) renderer.fillRect(bar.x + 2, bar.y + 2, filled, bar.height - 4, false);
  }

  // Text-input button beside hold-to-talk (same band, same height).
  const Rect textBtn = textButtonRect();
  renderer.drawRoundedRect(textBtn.x, textBtn.y, textBtn.width, textBtn.height, 3, 14, true);
  drawCentered(renderer, UI_12_FONT_ID, textBtn,
               textBtn.y + (textBtn.height - renderer.getLineHeight(UI_12_FONT_ID)) / 2, tr(STR_SAM_XZ_TEXT_INPUT),
               true, EpdFontFamily::BOLD);

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
