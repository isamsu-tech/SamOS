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
enum class PlayKind : uint8_t { None, Music, Recording, Tone };
enum class ToneKind : uint8_t { FocusDone, BreakDone, AllDone };
// Playlist advance policy, persisted as SETTINGS.samMusicLoop.
enum class LoopMode : uint8_t { Sequential = 0, LoopAll = 1, LoopOne = 2, Shuffle = 3 };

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
  void pause();
  bool resume();
  void togglePlayPause();
  // Stops playback and releases the speaker (next play re-runs the module
  // setup, ~700 ms). Pause keeps the module claimed for a fast resume.
  void stopPlayback();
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
  bool isRecording() const { return recording_.load(std::memory_order_acquire); }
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
  std::string recordName_;
  std::atomic<bool> recording_{false};
  std::string lastError_;

  friend struct SamAudioAccess;
};

}  // namespace sam
