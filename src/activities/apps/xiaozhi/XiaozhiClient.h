#pragma once
// SamOS Xiaozhi AI client: talks the open Xiaozhi protocol to the public
// xiaozhi.me service (OTA check-in + activation, then WebSocket hello /
// listen / Opus audio). Protocol facts come from the official
// xiaozhi-esp32 docs (docs/ota.md, docs/websocket.md; MIT) — see
// licenses/samos/NOTICE-xiaozhi.md. This is an original implementation;
// no upstream code is copied.
//
// Threading: one worker task owns the socket, the Opus codec state, the
// microphone and the speaker claim. The UI activity only flips atomic
// command flags and copies a Snapshot. stop() joins the worker, so the
// activity can be destroyed safely afterwards (AGENTS.md rule 9).
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace sam::xiaozhi {

enum class Phase : uint8_t {
  Idle,        // worker not started / stopped
  NoWifi,      // Wi-Fi is not connected; UI offers the Wi-Fi picker
  Connecting,  // OTA query / activation check / WebSocket hello
  Activating,  // waiting for the user to bind the 6-digit code on xiaozhi.me
  Ready,       // connected, waiting for push-to-talk
  Listening,   // microphone streaming to the server
  Thinking,    // utterance sent, waiting for the reply
  Speaking,    // playing the server's TTS audio
  Error,       // see Snapshot::error; push-to-talk or tap retries
};

enum class ErrorCode : uint8_t {
  None,
  NoWifi,
  OtaFailed,         // OTA check-in HTTP/JSON failure
  ActivationFailed,  // activation polling rejected
  WsFailed,          // WebSocket connect/upgrade failure
  HelloTimeout,      // server never answered hello
  MicFailed,
  SpeakerFailed,
  Disconnected,  // socket dropped mid-session
  ServerAlert,   // server sent an alert; detail carries its message
  Timeout,       // reply/playback watchdog fired
  AudioBusy,     // SamAudio recording owns the mic
};

// UI-facing state, copied under a mutex. Strings are UTF-8 as received
// (the server may answer in Simplified Chinese; the UI font covers it).
// Error text itself is localized by the activity via tr() from the code;
// errorDetail only carries server/technical detail (may be empty).
struct Snapshot {
  Phase phase = Phase::Idle;
  std::string activationCode;  // 6 digits while Activating
  std::string userText;        // last STT result / typed text
  uint32_t userTurnSeq = 0;    // ++ per user turn (repeat text still archives)
  std::string assistantText;   // current/last TTS sentences
  ErrorCode error = ErrorCode::None;
  std::string errorDetail;
  uint32_t listenMs = 0;  // elapsed while Listening
  int level = 0;          // mic level 0..100 while Listening
  bool bound = false;     // OTA said the device is bound (no code needed)
};

class Client {
 public:
  Client() = default;
  ~Client();
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Starts the worker (connect flow begins immediately). Returns false if
  // the task could not be created. Safe to call again after stop().
  bool start();
  // Requests shutdown and waits (bounded) for the worker to finish:
  // socket closed, mic/speaker released, codec state freed.
  void stop();
  bool running() const { return taskRunning_.load(std::memory_order_acquire); }

  // Push-to-talk edge from the UI: held=true starts listening (connecting
  // first if needed, interrupting TTS playback), held=false ends the
  // utterance. Level-triggered; call every UI loop with the current state.
  void setTalkHeld(bool held) { talkHeld_.store(held, std::memory_order_release); }
  // Queues typed text for the worker, which sends it as a
  // listen/detect message (the protocol's text-input path) once the
  // session is up; if the session is down it triggers one reconnect
  // attempt and sends after connecting. Latest text wins over an
  // unsent one. Returns false for empty/whitespace text or when the
  // worker is not running.
  bool sendText(std::string text);
  bool hasPendingText() const {
    std::lock_guard<std::mutex> lock(pendingTextMutex_);
    return !pendingText_.empty();
  }
  // Drop the current connection and run the connect flow again (tap on
  // the status area / after Wi-Fi selection returns).
  void requestReconnect() { reconnect_.store(true, std::memory_order_release); }
  // Speaker volume 0..100, applied live and at playback start.
  void setVolume(uint8_t percent);

  Snapshot snapshot() const;

 private:
  struct Impl;
  // All socket/codec/audio state lives in the .cpp so this header stays
  // free of SDK types. Impl is heap-allocated (PSRAM preferred) because it
  // carries the PCM ring buffer and frame scratch space.
  Impl* impl_ = nullptr;

  std::atomic<bool> taskRunning_{false};
  bool workerStackPsram_ = false;  // WithCaps(SPIRAM) stack: vTaskDeleteWithCaps
  std::atomic<bool> shutdown_{false};
  std::atomic<bool> talkHeld_{false};
  std::atomic<bool> reconnect_{false};
  std::atomic<uint8_t> volume_{60};

  mutable std::mutex snapshotMutex_;
  Snapshot snapshot_;

  // Typed text waiting for the worker (UI writes, worker takes).
  // pendingTextGen_ lets the worker's error wait trigger exactly one
  // reconnect attempt per queued text instead of spinning.
  mutable std::mutex pendingTextMutex_;
  std::string pendingText_;
  std::atomic<uint32_t> pendingTextGen_{0};
  bool takePendingText(std::string& out);
  void clearPendingText();

  void publish(const Snapshot& snap);
  void workerMain();
  static void workerEntry(void* self);

  friend struct Impl;
};

}  // namespace sam::xiaozhi
