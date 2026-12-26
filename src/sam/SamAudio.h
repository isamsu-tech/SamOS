#pragma once
// SamOS audio service: music playback (MP3/WAV from SD /music), voice
// recording (16 kHz mono WAV to SD /recordings) and alert tones, on top of
// the freeink-sdk AudioManager/Microphone Metalio module backend.
//
// The external Bluetooth-audio module supplies the I2S clocks at 16 kHz
// only (docs/metalio-audio.md in freeink-sdk), so every source is decoded
// and linearly resampled to 16 kHz mono in software before it reaches the
// speaker. Playback runs on the AudioManager task and recording on its own
// task, so music keeps playing while reading; update() (pumped from the
// main loop) advances the playlist and resumes music after an alert tone.
//
// Bluetooth pairing to external earbuds is NOT implemented: the vendor
// protocol beyond the AT+RX/AT+MODE clock setup is undocumented in the
// sources available here, so output is the built-in speaker only.
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace sam {

struct AudioEntry {
  std::string path;
  std::string name;  // filename without extension
  bool mp3 = false;
  uint32_t sizeBytes = 0;
};

enum class PlayState : uint8_t { Idle, Playing, Paused };
// Why playback last paused (v3.36, shown on the music page so one
// photo separates a user/AVRCP pause from a dead I2S clock):
// User = on-device tap/key, Avrcp = headphone button, I2sTimeout =
// mid-stream write timeout, PrimeTimeout = prime silence never
// queued, Disconnect = module DISCONNECT line / proven fake link.
enum class PauseReason : uint8_t { None, User, Avrcp, I2sTimeout, PrimeTimeout, Disconnect, Other };
enum class PlayKind : uint8_t { None, Music, Recording, Tone, Radio };
enum class ToneKind : uint8_t { FocusDone, BreakDone, AllDone };
// Playlist advance policy, persisted as SETTINGS.samMusicLoop.
enum class LoopMode : uint8_t { Sequential = 0, LoopAll = 1, LoopOne = 2, Shuffle = 3 };

// minimp3's per-frame scratch is a single compile-time hook in
// SamAudio.cpp (MINIMP3_SCRATCH_ALLOC). Local music decodes on the
// playback task; the radio worker (v3.40, HLS MP3) decodes on its own
// task, so it registers its own PSRAM scratch + task handle here and
// the hook hands each task its own buffer -- the two decoders can
// never share scratch even if a wedged radio worker outlives stop().
void registerRadioMp3Scratch(void* scratch, void* taskHandle);

class SamAudio {
 public:
  static SamAudio& instance();

  // --- Library ---------------------------------------------------------
  // Scans the SD-root music folder(s) -- any root directory named music /
  // Music / MUSIC / 音樂 / mp3 (matched case-insensitively against the name
  // actually on the card), recursing four folder levels -- plus MP3/WAV in
  // the SD root itself. Extensions match case-insensitively (.MP3/.WAV).
  // Cached; pass force after the card contents change (the music page does
  // this on every entry, so files added while the device was on -- USB
  // drive, web upload, card swap -- appear without a reboot). A scan that
  // cannot read the card keeps the previous list instead of reporting an
  // empty library. Returns the track count.
  size_t scanMusic(bool force = false);
  const std::vector<AudioEntry>& tracks() const { return tracks_; }
  // Index of path in tracks() (case-insensitive), or -1.
  int indexOfTrack(const std::string& path) const;
  // Scans /recordings (and a root 錄音 folder if present), newest first
  // (name order approximates it for the timestamped names this firmware
  // creates). WAV only, case-insensitive extension, two folder levels.
  size_t scanRecordings(bool force = false);
  const std::vector<AudioEntry>& recordings() const { return recordings_; }

  // --- Playback --------------------------------------------------------
  bool playTrack(int index);
  // Plays an MP3/WAV by path wherever it lives on the card (file-browser
  // tap). The file joins tracks() if the scan did not already list it, so
  // next/previous and the music page see it; re-tapping the file that is
  // already playing is a no-op, a paused one resumes.
  bool playFile(const std::string& path);
  bool playRecording(int index);
  // minVolume floors the speaker gain for this clip only (dictionary
  // pronunciation stays audible at music volume 0, like alert tones);
  // the persisted volume setting is not changed and the next play
  // re-applies it.
  bool playPath(const std::string& path, PlayKind kind, int index, uint8_t minVolume = 0);
  // Network radio station (v3.38): AAC/HLS stream via SamRadio,
  // same speaker/headphone route as music. Pause stops the live
  // stream (station kept); resume reconnects. Next/previous switch
  // station. currentIndex() is the station index while kind==Radio.
  bool playRadio(const std::string& name, const std::string& url, int index);
  void pause(PauseReason reason = PauseReason::User);
  bool resume();
  // origin tags a pause caused by this toggle (AVRCP from main.cpp);
  // on-device taps keep the User default.
  void togglePlayPause(PauseReason origin = PauseReason::User);
  PauseReason lastPauseReason() const { return lastPauseReason_; }
  const char* pauseReasonText() const;  // zh-TW label, "" when None
  // Stops playback and releases the speaker (next play re-runs the module
  // setup, ~700 ms). Pause keeps the module claimed for a fast resume.
  void stopPlayback();
  // User-initiated next/previous while paused/stopped only cues the
  // track (loaded, position 0, state Paused) and waits for play;
  // while playing it keeps playing. Automatic advance
  // (userInitiated=false, track ended) always plays.
  // Seek within the current music track to fractionX10000/10000 of its
  // duration. Playing: jumps and keeps playing. Paused/cued: jumps and
  // stays paused at the new position. MP3 seeks by byte fraction
  // (frame-accurate for CBR, approximate for VBR -- duration itself is
  // estimated from the first frame's bitrate); WAV seeks exactly.
  // Returns false when there is no current music track/duration.
  bool seekToFraction(int fractionX10000);
  bool nextTrack(bool userInitiated);
  bool previousTrack();
  PlayState state() const { return state_.load(std::memory_order_acquire); }
  PlayKind kind() const { return kind_; }
  int currentIndex() const { return currentIndex_; }
  std::string currentName() const;
  uint32_t positionMs() const;
  uint32_t durationMs() const;  // 0 when unknown (MP3 estimate may be off)
  bool isPlaying() const { return state() == PlayState::Playing; }

  uint8_t volume() const;
  void setVolume(uint8_t percent);
  void volumeStep(int delta);
  LoopMode loopMode() const;
  void cycleLoopMode();

  // Alert tone (Pomodoro). Preempts music and resumes it afterwards;
  // returns false while recording so the caller can fall back to vibration.
  bool playTone(ToneKind tone);

  // --- Recording -------------------------------------------------------
  // Pauses music first. Blocks up to ~700 ms on first use while the module
  // mode commands run; callers show a notice before calling.
  bool startRecording();
  // Finalizes the WAV header and saves; savedPath receives the file path.
  bool stopRecording(std::string& savedPath);
  // Pauses capture without closing the WAV: the mic keeps draining (I2S
  // clock stays up) but samples are discarded, so resume continues the
  // same file with no silent gap. No-op when not recording.
  void toggleRecordingPause();
  bool isRecording() const { return recording_.load(std::memory_order_acquire); }
  bool isRecordingPaused() const { return recordingPaused_.load(std::memory_order_acquire); }
  uint32_t recordMs() const;
  int recordLevel() const;  // 0..100 recent peak, decaying
  std::string recordingName() const { return recordName_; }
  bool deleteRecording(int index);
  // newName without extension; may be Zhuyin-typed. Sanitizes path
  // separators and avoids overwriting an existing file.
  bool renameRecording(int index, const std::string& newName);

  // --- Lifecycle -------------------------------------------------------
  // Main-loop pump: playlist advance, tone/music resume, volume save.
  void update();
  // True while sound is being produced or captured: auto-sleep must wait.
  bool busyForSleep() const { return isPlaying() || isRecording(); }
  // Before deep sleep: finalize any recording, stop playback, release the
  // module (PA off, I2S channels deleted).
  void shutdownForSleep();
  // Playback failures are prefixed by side: "open:<path>" is a
  // missing/corrupt file, "start:<path>" is the speaker/bus refusing to
  // start. Other values are short tags ("recording", "microphone", ...).
  const std::string& lastError() const { return lastError_; }

 private:
  SamAudio() = default;
  bool cueTrack(int index);  // load track without playing (paused at 0)
  struct Impl;
  // All decoder/task state lives in the .cpp behind a function-local
  // singleton so this header stays free of SDK audio types.
  std::vector<AudioEntry> tracks_;
  std::vector<AudioEntry> recordings_;
  bool musicScanned_ = false;
  bool recordingsScanned_ = false;
  std::atomic<PlayState> state_{PlayState::Idle};
  PlayKind kind_ = PlayKind::None;
  int currentIndex_ = -1;
  std::string currentPath_;
  std::string radioName_;
  std::string radioUrl_;
  std::string recordName_;
  std::atomic<bool> recording_{false};
  std::atomic<bool> recordingPaused_{false};
  std::string lastError_;
  uint32_t playStartedMs_ = 0;        // last playPath/resume start (v3.19)
  int consecutiveInstantEnds_ = 0;    // tracks ending ~instantly in a row
  // Route-loss pause (v3.20): playback instant-ended while the
  // headphone route was connected/recovering, so update() paused on
  // the current track instead of skipping/cancelling reconnect.
  // Auto-resumes when a NEW connect generation arrives; a user play
  // press instead forces speaker restore (routeSuspect_).
  bool routeLostPaused_ = false;
  bool routeSuspect_ = false;
  uint32_t routeLostGeneration_ = 0;
  uint32_t busConnectGeneration_ = 0;  // connect generation the I2S bus was built under (v3.29)
  PauseReason lastPauseReason_ = PauseReason::None;
  // Fake-link recovery (v3.36): abnormal end while Connected, then
  // the user's manual play press rebuilt the bus under the SAME
  // generation once. If that attempt also ends abnormally, the link
  // is proven fake: restore speaker mode over Connected and resume
  // on speaker. Bounded to this one manual-press episode; no
  // auto-reconnect, no loop.
  bool suspectRecoveryPending_ = false;
  uint32_t suspectRecoveryGeneration_ = 0;
  void rebuildBusForHeadphoneRoute(bool forceSameGeneration = false);
  bool playbackOkNoted_ = false;  // notePlaybackOk sent for this play start

  friend struct SamAudioAccess;
};

}  // namespace sam
