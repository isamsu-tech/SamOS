// Host tests for the headphone media-button line parser
// (SamBtAudio::parseMediaKeyLine in src/sam/SamBtAudio.h).
// On-device evidence (2026-12-21, v3.19 pairing-page RX: line): the
// single-button headphone alternates "AT+AVRCP=2" / "AT+AVRCP=3" per
// press; both must toggle play/pause. Every other numeric code must
// be None (log/RX display only, no misfire) -- including codes that
// merely start with 2 or 3 (20/23/32), which a substring match on
// "AVRCP=2" would wrongly trigger. Plain asserts, no gtest: builds
// standalone (cmake -S test/sam_bt_media_key) with no fetching.
#include <cassert>
#include <cstdio>
#include <string>

#include "sam/SamBtAudio.h"

namespace {
using MK = SamBtAudio::MediaKey;
int checks = 0;

void expect(const char* line, MK want) {
  ++checks;
  const MK got = SamBtAudio::parseMediaKeyLine(line);
  if (got != want) {
    std::printf("FAIL parseMediaKeyLine(\"%s\") = %u, want %u\n", line ? line : "(null)",
                static_cast<unsigned>(got), static_cast<unsigned>(want));
    assert(false);
  }
}
}  // namespace

int main() {
  // The exact on-device lines: both codes toggle, double-tap = next.
  expect("AT+AVRCP=2", MK::PlayPause);
  expect("AT+AVRCP=3", MK::PlayPause);
  expect("AT+AVRCP=5", MK::Next);
  expect("at+avrcp = 5", MK::Next);

  // Case / whitespace tolerance (v3.19 parser was case-insensitive).
  expect("at+avrcp=2", MK::PlayPause);
  expect("At+AvRcP=3", MK::PlayPause);
  expect("AT+AVRCP = 2", MK::PlayPause);
  expect("  AT+AVRCP=3  ", MK::PlayPause);
  expect("\tAT+AVRCP=\t2\r\n", MK::PlayPause);
  expect("+AVRCP=2", MK::PlayPause);
  expect("AVRCP:3", MK::PlayPause);

  // Other numeric codes: never a key, no prefix matching.
  expect("AT+AVRCP=0", MK::None);
  expect("AT+AVRCP=1", MK::None);
  expect("AT+AVRCP=4", MK::None);
  expect("AT+AVRCP=50", MK::None);
  expect("AT+AVRCP=51", MK::None);
  expect("AT+AVRCP=20", MK::None);
  expect("AT+AVRCP=21", MK::None);
  expect("AT+AVRCP=23", MK::None);
  expect("AT+AVRCP=30", MK::None);
  expect("AT+AVRCP=32", MK::None);
  expect("AT+AVRCP=123", MK::None);
  // Trailing junk / malformed: do not guess.
  expect("AT+AVRCP=2X", MK::None);
  expect("AT+AVRCP=2.0", MK::None);
  expect("AT+AVRCP=", MK::None);
  expect("AT+AVRCP=-2", MK::None);
  expect("AT+AVRCP", MK::None);
  // A numeric code suppresses token spellings on the same line.
  expect("AT+AVRCP=1 PLAY", MK::None);
  expect("AT+AVRCP=9 NEXT", MK::None);

  // CONNECT lines never parse as a button.
  expect("CONNECT SUCCESS", MK::None);
  expect("CONNECTING", MK::None);
  expect("DISCONNECTED", MK::None);

  // v3.19 token spellings still work (other headphones).
  expect("PLAY_PAUSE", MK::PlayPause);
  expect("play/pause", MK::PlayPause);
  expect("TOGGLE", MK::PlayPause);
  expect("AVRCP PLAY_PAUSE", MK::PlayPause);
  expect("NEXT", MK::Next);
  expect("SKIP FWD", MK::Next);
  expect("PREV", MK::Previous);
  expect("VOL+", MK::VolumeUp);
  expect("volume down", MK::VolumeDown);
  expect("PAUSE", MK::Pause);
  expect("STOP", MK::Pause);
  expect("PLAY", MK::Play);
  expect("DISPLAY", MK::None);  // PLAY inside DISPLAY must not fire

  // Module chatter / empty.
  expect("OK", MK::None);
  expect("SET MODE 2", MK::None);
  expect("INQ COMPLETE", MK::None);
  expect("", MK::None);
  expect(nullptr, MK::None);

  // Link-drop detection (v3.20): any DISCONNECT spelling counts;
  // v3.19's exact "DISCONNECTED" left stale Connected behind.
  auto expectDrop = [](const char* line, bool want) {
    ++checks;
    if (SamBtAudio::isDisconnectLine(line) != want) {
      std::printf("FAIL isDisconnectLine(\"%s\") != %d\n", line ? line : "(null)", want ? 1 : 0);
      assert(false);
    }
  };
  expectDrop("DISCONNECTED", true);
  expectDrop("DISCONNECT", true);
  expectDrop("AT+DISCONNECT", true);
  expectDrop("bt disconnect", true);
  expectDrop("CONNECT SUCCESS", false);
  expectDrop("CONNECTING", false);
  expectDrop("CONNECT TIMEOUT", false);
  expectDrop("OK", false);
  expectDrop("", false);
  expectDrop(nullptr, false);

  // Manual-only policy (v3.24): zero automatic reconnect attempts.
  ++checks;
  assert(SamBtAudio::kMaxReconnectAttempts == 0);

  // Late link-event grace (v3.24): a stale DISCONNECT/TIMEOUT line
  // right after CONNECT SUCCESS must not arm recovery over a live
  // link; a genuine drop after the window still does.
  ++checks;
  assert(!SamBtAudio::ignoreLateLinkEvent(true, 0));  // v3.26
  assert(!SamBtAudio::ignoreLateLinkEvent(true, 4999));
  assert(!SamBtAudio::ignoreLateLinkEvent(true, SamBtAudio::kLateLinkEventGraceMs));
  assert(!SamBtAudio::ignoreLateLinkEvent(true, 60000));
  assert(!SamBtAudio::ignoreLateLinkEvent(false, 0));
  assert(!SamBtAudio::ignoreLateLinkEvent(false, 1000));

  // Status wording (v3.22): dropped+waiting is never 連線中/掃描中.
  auto expectStatus = [](const char* want, bool c, bool sc, bool w, bool ra, bool rf, bool cg,
                         bool sd, bool hd, bool mnr, bool to) {
    ++checks;
    const char* got = SamBtAudio::linkStatusText(c, sc, w, ra, rf, cg, sd, hd, mnr, to);
    if (std::string(got) != want) {
      std::printf("FAIL linkStatusText = %s, want %s\n", got, want);
      assert(false);
    }
  };
  expectStatus("已連線", true, false, false, false, false, false, false, false, false, false);
  expectStatus("掃描中", false, true, false, false, false, false, false, false, false, false);
  expectStatus("已斷線・重連中", false, false, true, false, false, true, false, false, false, false);
  expectStatus("重連中", false, false, false, true, false, true, false, false, false, false);
  expectStatus("連線失敗", false, false, false, false, true, false, true, true, false, true);
  expectStatus("連線中", false, false, false, false, false, true, false, false, false, false);
  expectStatus("選擇耳機", false, false, false, false, false, false, true, true, false, false);
  expectStatus("找不到裝置", false, false, false, false, false, false, true, false, false, false);
  expectStatus("模組無回應", false, false, false, false, false, false, true, false, true, false);
  expectStatus("未連線", false, false, false, false, false, false, false, false, false, false);

  std::printf("SamBtMediaKeyTest: %d checks passed\n", checks);
  return 0;
}
