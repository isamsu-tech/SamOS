#pragma once
// SamOS network radio (v3.38): AAC internet streams integrated into
// the music page. Station list is user-editable on the SD card at
// /samos/radio.tsv (one "name<TAB>url" per line, '#' comments); the
// built-in defaults below are used only when that file is missing
// or empty, so editing the file never needs a reflash.
//
// Stream shapes supported, matching the default list:
//   * direct AAC (ADTS) or MP3 over HTTP/HTTPS (sniffed) --
//     中廣音樂/新聞, 飛碟, ICRT
//   * HLS (.m3u8, master or media playlist) with MPEG-TS segments
//     (PAT/PMT parsed; only the audio PID is demuxed, AAC or MPEG
//     Layer I/II/III per PMT stream type) or bare ADTS/MP3
//     segments -- 好事989, POP Radio, 警廣 (.aac segments)
// Decoding is the vendored Helix AAC decoder (third_party/helix-aac,
// RealNetworks RPSL; see licenses/samos/NOTICE-helix-aac.md), SBR
// enabled for HE-AAC, plus the minimp3 the local music path uses.
// Decoded audio is downmixed and resampled to
// the 16 kHz mono the module I2S clock requires, buffered in a
// PSRAM ring the speaker task drains through readPcm().
//
// A dedicated worker task owns WiFi join (saved credentials only),
// HTTP and decoding. Starting a station with WiFi down joins the
// last saved network first (user request: 點播放自動連網路); a
// failed join or stream ends in a truthful Error state after a
// bounded number of reconnects -- no endless retry loop.
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace sam {

struct RadioStation {
  std::string name;
  std::string url;
};

enum class RadioState : uint8_t { Idle, Connecting, Buffering, Playing, Error };

class SamRadio {
 public:
  static SamRadio& instance();

  // Loads /samos/radio.tsv (cached; force re-reads). Returns count.
  size_t loadStations(bool force = false);
  const std::vector<RadioStation>& stations() const { return stations_; }
  bool stationsFromSd() const { return fromSd_; }

  // Starts the worker for url (stops any current station first).
  // Returns false only when the worker cannot be created.
  bool start(const std::string& name, const std::string& url);
  // Stops the worker and waits for it (bounded). Safe when idle.
  void stop();
  bool active() const { return state_.load(std::memory_order_acquire) != RadioState::Idle; }
  RadioState state() const { return state_.load(std::memory_order_acquire); }
  const char* stateText() const;  // zh-TW: 連線中/緩衝中/播放中/連線失敗
  const std::string& stationName() const { return name_; }
  const std::string& lastError() const { return lastError_; }
  uint32_t playedMs() const;

  // AudioManager PCM source: 16 kHz mono int16. Underrun while
  // connecting/buffering/playing returns silence (the live stream
  // must not end the speaker task); Error/Idle with an empty ring
  // returns 0 so playback ends and SamAudio can pause truthfully.
  int readPcm(uint8_t* dst, size_t len);

  // Worker-task plumbing (SamRadio.cpp only).
  void setState(RadioState st) { state_.store(st, std::memory_order_release); }
  void setError(const std::string& e) { lastError_ = e; }

 private:
  SamRadio() = default;
  std::vector<RadioStation> stations_;
  bool loaded_ = false;
  bool fromSd_ = false;
  std::string name_;
  std::string url_;
  std::string lastError_;
  std::atomic<RadioState> state_{RadioState::Idle};
};

}  // namespace sam
