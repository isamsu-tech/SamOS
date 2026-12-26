#ifdef SAMOS_PRODUCT
#include "XiaozhiClient.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <AudioManager.h>
#include <Client.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Microphone.h>
#include <SecureClient.h>
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <opus.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <utility>
#include <vector>

#include "XiaozhiProtocol.h"
#include "activities/apps/todo/TodoMcp.h"
#include "network/WifiPowerSaveGuard.h"
#include "sam/SamBtAudio.h"

// SamOS Xiaozhi AI client.
//
// Wire protocol (official xiaozhi-esp32 docs, MIT; facts only):
//   1. POST https://api.tenclass.net/xiaozhi/ota/ with Device-Id (MAC),
//      Client-Id (persisted UUID), Activation-Version: 1 and a JSON body
//      describing the board/application. The response carries
//      websocket{url,token} and, for an unbound device,
//      activation{code,message,challenge}.
//   2. While activation is pending the user binds the 6-digit code at
//      xiaozhi.me (open-source edition); the device polls
//      POST .../xiaozhi/ota/activate with {} — 202 = still waiting,
//      200 = bound — then queries OTA again for fresh config.
//   3. WebSocket (binary protocol v1 = raw Opus frames) with headers
//      Authorization: Bearer <token>, Protocol-Version: 1, Device-Id,
//      Client-Id. Device sends hello (opus 16 kHz mono, 60 ms frames),
//      server replies hello with session_id and its downlink sample rate
//      (typically 24 kHz). Push-to-talk: listen start (manual) -> binary
//      Opus uplink -> listen stop; server answers stt, then tts
//      start/sentence_start/stop around binary Opus downlink. Typed
//      text uses listen state "detect" with a "text" field (the
//      wake-word-detected message in docs/websocket.md); the server
//      treats non-wake-word text as the user's utterance and answers
//      with the same stt/tts flow, so no audio uplink is needed.
//   Firmware offers in the OTA response are ignored: SamOS has no OTA
//   partition and never self-updates from this service.
//
// Audio lifecycle (v2.1): FULL DUPLEX for the whole page session.
// Music (TX only, never touches RX) and the recorder (RX only, never
// touches TX) both work on device; Xiaozhi's speaker never started in
// any version, and by v2.0 the mic failed on the second attempt too.
// The remaining structural difference from the working paths is
// channel toggling on the shared slave duplex pair: v2.0 enabled TX
// at prestart, then enabled RX at listen-start and DISABLED RX at
// listen-stop, right before TTS needed TX clocks. v2.1 therefore
// claims BOTH mic and speaker and enables BOTH channels once at
// worker start (before OTA/TLS, the fresh-claim conditions music
// enjoys), and never toggles either channel per utterance -- the
// official xiaozhi-esp32 pattern (duplex channels enabled once,
// output enable only toggles the PA/gain). Listen start only drains
// stale RX samples. Any audio failure tears the WHOLE session down
// (both claims released, bus destroyed, module AT setup re-run on
// rebuild) instead of recycling one side and leaving the other
// side's claim/channel state behind for the next attempt.
// The module clocks 16 kHz only, so the typical 24 kHz server
// downlink is decoded and resampled to 16 kHz mono before the ring;
// playPcm is always 16000/1. Idle gain is 0; user volume applies
// per utterance.
//
// Transport notes: TLS goes through the firmware's wolfSSL stack
// (freeink::SecureClient) because the precompiled mbedTLS has TLS 1.3
// stubbed out (see SecureNet). The WebSocket framing itself is the
// minimal RFC 6455 client in XiaozhiProtocol.h. Certificate verification
// currently uses setInsecure(), matching the rest of the firmware's
// non-OTA HTTPS (OPDS/WeRead): the wolfSSL transport has no CA bundle
// wired up and the tenclass chain root is not yet captured. Pinning the
// root CA is a follow-up once it can be verified on a real network.

namespace sam::xiaozhi {
namespace {

constexpr char kOtaUrl[] = "https://api.tenclass.net/xiaozhi/ota/";
constexpr char kOtaActivateUrl[] = "https://api.tenclass.net/xiaozhi/ota/activate";
constexpr char kFallbackWsUrl[] = "wss://api.tenclass.net/xiaozhi/v1/";
constexpr char kBoardType[] = "metalio-eink4";
// The public service gates clients by application.version (below the
// 1.6.x protocol baseline it refuses the session / offers firmware).
// SamOS is not xiaozhi-esp32, so the application name says so; the
// version declares the protocol baseline this client implements.
constexpr char kAppName[] = "samos-xiaozhi";
constexpr char kAppVersion[] = "1.9.9";
constexpr char kClientIdPath[] = "/.crosspoint/xiaozhi_client_id";

constexpr int kUplinkRate = 16000;
constexpr int kFrameMs = 60;
constexpr int kUplinkFrameSamples = kUplinkRate * kFrameMs / 1000;  // 960
constexpr int kUplinkBitrate = 32000;
constexpr int kEncoderComplexity = 0;  // stock firmware uses 0 (CPU/stack headroom)
constexpr uint32_t kMaxListenMs = 60000;
constexpr uint32_t kHelloTimeoutMs = 10000;
constexpr uint32_t kThinkingTimeoutMs = 45000;
constexpr uint32_t kSpeakingIdleTimeoutMs = 20000;
constexpr uint32_t kActivationPollMs = 3000;
constexpr uint32_t kActivationRoundMs = 9 * 60 * 1000;  // then re-query for a fresh code
constexpr size_t kPcmRingSamples = 16000 * 2;            // 2 s of 16 kHz mono

// Minimum free stack (bytes) this task has ever had. Logged at the
// listen/playback boundaries: the v1.7 crash (PANIC, empty panic reason,
// stack dump full of Opus spectral arrays, last log "hello ok" with no
// "utterance sent") died inside listenOnce, and the next crash report
// must show how close the worker stack actually came to overflowing.
unsigned stackFreeBytes() { return static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)); }

// Internal-heap evidence for speaker start failures. The AudioManager
// playback task stack (12 KB) and the I2S DMA buffers (32 KB duplex)
// must come from internal RAM, unlike the Opus/wolfSSL bulk allocations
// (PSRAM via CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=256). Music starts its
// playback task with no TLS session, no Opus codec and no 32 KB worker
// stack competing; Xiaozhi v1.9 created that task per utterance, after
// listen-stop, under full TLS load -- and the speaker never started.
// Every speaker lifecycle step therefore logs free/largest internal and
// DMA blocks so a device log distinguishes task-create OOM from an I2S
// enable/clock failure instead of another guess.
void logHeap(const char* tag) {
  LOG_INF("XZ", "heap[%s] internal free=%u largest=%u dma free=%u largest=%u stackFreeMin=%u", tag,
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_DMA | MALLOC_CAP_8BIT)),
          static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_8BIT)),
          stackFreeBytes());
}

std::string heapDetail(const char* code) {
  return std::string(code) + " intFree=" +
         std::to_string(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) +
         " intLargest=" + std::to_string(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)) +
         " dmaLargest=" + std::to_string(heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
}

// Server tool-call markup must not reach the conversation panel: the
// public service streams sentences like "%\nget_weather...<answer>"
// where the tool name is an internal detail, not assistant speech.
// Keep only the reply itself: drop markup, stray symbols and internal
// English identifiers, keep meaningful words/numbers.
std::string sanitizeSentence(const std::string& in) {
  std::string out;
  size_t pos = 0;
  while (pos <= in.size()) {
    const size_t nl = in.find('\n', pos);
    std::string line = in.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? in.size() + 1 : nl + 1;
    // Trim ASCII spaces/tabs/CR and markdown/list decoration.
    const size_t b = line.find_first_not_of(" \t\r#>*+-");
    const size_t e = line.find_last_not_of(" \t\r");
    line = b == std::string::npos ? "" : line.substr(b, e - b + 1);
    if (line.empty() || line == "%") continue;
    // "<tool_name>...<rest>" / "<tool_name>(...)<rest>": drop the tool
    // name, keep any real text after it.
    size_t i = 0;
    if ((line[0] >= 'a' && line[0] <= 'z') || (line[0] >= 'A' && line[0] <= 'Z')) {
      while (i < line.size() && ((line[i] >= 'a' && line[i] <= 'z') || (line[i] >= 'A' && line[i] <= 'Z') ||
                                 (line[i] >= '0' && line[i] <= '9') || line[i] == '_'))
        ++i;
      const bool toolLike = i > 2 && line.find('_') < i;
      if (toolLike && line.compare(i, 3, "...") == 0) {
        line = line.substr(i + 3);
      } else if (toolLike && i < line.size() && line[i] == '(') {
        const size_t close = line.find(')', i);
        line = close == std::string::npos ? "" : line.substr(close + 1);
      } else if (toolLike && i == line.size()) {
        continue;  // a lone internal identifier, not speech
      }
      const size_t b2 = line.find_first_not_of(" \t\r.:：%");
      line = b2 == std::string::npos ? "" : line.substr(b2);
      if (line.empty()) continue;
    }
    // Strip inline markup and stray symbols: **bold**, `code`, [tag],
    // <tag>, leading %, and snake_case identifiers embedded in text.
    std::string clean;
    for (size_t k = 0; k < line.size();) {
      const char c = line[k];
      if (c == '*' || c == '`' || c == '#') {
        ++k;
        continue;
      }
      if (c == '<') {
        const size_t close = line.find('>', k);
        if (close != std::string::npos && close - k <= 32) {
          k = close + 1;
          continue;
        }
      }
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
        size_t j = k;
        bool underscore = false;
        while (j < line.size() && ((line[j] >= 'a' && line[j] <= 'z') || (line[j] >= 'A' && line[j] <= 'Z') ||
                                   (line[j] >= '0' && line[j] <= '9') || line[j] == '_')) {
          if (line[j] == '_') underscore = true;
          ++j;
        }
        if (underscore) {  // internal identifier: drop it and trailing ...
          k = j;
          if (line.compare(k, 3, "...") == 0) k += 3;
          continue;
        }
        clean += line.substr(k, j - k);
        k = j;
        continue;
      }
      clean += c;
      ++k;
    }
    const size_t cb = clean.find_first_not_of(" \t\r%");
    const size_t ce = clean.find_last_not_of(" \t\r");
    clean = cb == std::string::npos ? "" : clean.substr(cb, ce - cb + 1);
    if (clean.empty()) continue;
    if (!out.empty()) out += "\n";
    out += clean;
  }
  return out;
}

bool validUuid(const std::string& s) {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < s.size(); ++i) {
    const char c = s[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
      return false;
    }
  }
  return true;
}

std::string generateUuid() {
  uint8_t b[16];
  for (int i = 0; i < 4; ++i) {
    const uint32_t r = esp_random();
    memcpy(b + i * 4, &r, 4);
  }
  b[6] = static_cast<uint8_t>((b[6] & 0x0F) | 0x40);  // version 4
  b[8] = static_cast<uint8_t>((b[8] & 0x3F) | 0x80);  // variant 1
  char buf[40];
  snprintf(buf, sizeof(buf), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2],
           b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return buf;
}

// Client-Id: generated once, persisted on SD (same pattern as the AirPage
// device id). Deleting the file or swapping the card makes the service
// see a new client instance; the MAC (Device-Id) stays the binding key.
std::string loadOrCreateClientId() {
  {
    HalStorage::StorageLock lock;
    std::string stored(Storage.readFile(kClientIdPath).c_str());
    // Trim trailing whitespace/newline a text editor may have added.
    while (!stored.empty() && (stored.back() == '\n' || stored.back() == '\r' || stored.back() == ' '))
      stored.pop_back();
    if (validUuid(stored)) return stored;
  }
  std::string id = generateUuid();
  {
    HalStorage::StorageLock lock;
    Storage.ensureDirectoryExists("/.crosspoint");
    if (!Storage.writeFile(kClientIdPath, String(id.c_str())))
      LOG_ERR("XZ", "Client-Id persist failed (SD?), will regenerate next time");
  }
  return id;
}

std::string deviceMac() {
  uint8_t mac[6] = {0};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char buf[24];
  // Lowercase: the public service is case-sensitive about Device-Id.
  snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return buf;
}

struct OtaConfig {
  std::string wsUrl;
  std::string wsToken;
  std::string activationCode;
  std::string activationMessage;
  bool hasWebsocket = false;
  bool hasMqttOnly = false;
};

}  // namespace

// Audio objects live in internal RAM, NOT inside the PSRAM Impl:
// AudioManager carries std::atomic playback state and a std::function
// source that the playback task touches from core 0; SamAudio's
// working music path keeps its AudioManager/Microphone in a static
// internal-RAM Engine. Atomics/mutexes in PSRAM are another
// structural difference from the working path, so Xiaozhi matches
// SamAudio here. The objects persist across page entries; every
// session explicitly powerDown()/end()s them (cleanupAudio) and
// worker start defensively resets any residual claim before use.
freeink::AudioManager& xzSpeaker() {
  static freeink::AudioManager speaker;
  return speaker;
}
freeink::Microphone& xzMic() {
  static freeink::Microphone mic;
  return mic;
}
std::mutex& xzRingMutex() {
  static std::mutex mutex;
  return mutex;
}

struct Client::Impl {
  // Identity / session
  std::string deviceId;
  std::string clientId;
  std::string sessionId;
  int serverRate = 24000;
  int serverFrameMs = kFrameMs;

  // Transport
  std::unique_ptr<::Client> socket;  // Arduino Client, not sam::xiaozhi::Client  // SecureClient (wss) or WiFiClient (ws)
  std::string rxBuffer;            // unparsed bytes from the socket
  std::string fragBuffer;          // fragmented message reassembly
  uint8_t fragOpcode = 0;
  bool fragActive = false;
  bool wsOpen = false;

  // Codec / audio
  OpusEncoder* encoder = nullptr;
  OpusDecoder* decoder = nullptr;
  freeink::AudioManager& speaker = xzSpeaker();
  freeink::Microphone& mic = xzMic();
  bool speakerBegun = false;
  bool micBegun = false;
  // Persistent full-duplex session (v2.1): both claims, both I2S
  // channels and the playback task start once at worker start and
  // stay up until page exit or a full teardown/rebuild on failure.
  // Utterances only feed/drain the ring and drain stale RX samples;
  // they never create tasks or toggle channels.
  bool playing = false;  // persistent speaker task is alive (ring consumer)
  bool speakerUnavailable = false;  // this reply is text-only (start failed)
  std::atomic<bool> utteranceActive{false};  // between tts start and drain/abort
  bool utteranceEof = false;                 // tts stop seen; drain then Ready
  uint32_t ttsStopMs = 0;
  std::string lastSpeakerError;  // coded detail (SPK_*) for snapshot/log

  // PCM ring (16 kHz mono int16) between the worker (producer, TTS
  // decode) and the AudioManager playback task (consumer). Heap/PSRAM
  // because 64 KB must not sit in internal RAM or on a task stack.
  int16_t* ring = nullptr;
  size_t ringHead = 0;  // consumer index
  size_t ringTail = 0;  // producer index
  std::mutex& ringMutex = xzRingMutex();
  // ringAbort is final shutdown only: it makes ringRead return 0, which
  // ends the persistent playback task. Utterance abort (barge-in) just
  // clears the ring and bumps the generation; the task stays alive.
  std::atomic<bool> ringAbort{false};
  std::atomic<uint32_t> ringGeneration{0};

  // Resampler state (server rate -> 16 kHz, linear interpolation).
  double resamplePos = 0.0;
  int16_t resamplePrev = 0;
  bool resamplePrimed = false;

  // Scratch (worker task only)
  int16_t uplinkPcm[kUplinkFrameSamples];
  uint8_t uplinkPacket[1500];
  int16_t downlinkPcm[5760];  // 120 ms at 48 kHz, the largest Opus frame
  int16_t resampled[2048];

  bool awaitingTextEcho = false;  // typed text sent; swallow its stt echo
  Snapshot snap;  // worker-owned copy, published on change
  uint32_t decodeFrames = 0;  // TTS frames this playback (first-frame log)
  uint32_t phaseSinceMs = 0;
  uint32_t lastAudioMs = 0;  // last TTS binary frame (speaking watchdog)

  // Worker-side operations (defined below; Impl is a friend of Client).
  void publish(Client& client);
  void setPhase(Client& client, Phase phase, ErrorCode error = ErrorCode::None, std::string detail = {});
  bool sleepInterruptible(Client& client, uint32_t ms);
  bool otaQuery(Client& client, OtaConfig& out, ErrorCode& error, std::string& detail);
  int otaActivateOnce(Client& client);
  bool connectWebSocket(Client& client, const OtaConfig& cfg, ErrorCode& error, std::string& detail);
  void closeSocket();
  bool wsSend(uint8_t opcode, const uint8_t* data, size_t len);
  bool wsSendText(const std::string& text);
  enum class Rx { None, Text, Binary, Closed, Error };
  Rx wsPoll(std::string& payload);
  bool waitHello(Client& client, ErrorCode& error, std::string& detail);
  void handleJson(Client& client, const std::string& text);
  bool ensureCodec();
  bool ensureAudioSession(Client& client, const char* why);
  void teardownAudioSession(const char* why);
  bool beginUtterance(Client& client);
  void abortUtterance(const char* why);
  bool decodeAndPlay(Client& client, const uint8_t* packet, size_t len);
  bool listenOnce(Client& client);
  bool sendTextOnce(Client& client, const std::string& text);
  bool connectFlow(Client& client);
  void sessionLoop(Client& client);
  void cleanupAudio();


  // --- PCM ring -----------------------------------------------------------
  size_t ringUsed() {
    std::lock_guard<std::mutex> lock(ringMutex);
    return (ringTail + kPcmRingSamples - ringHead) % kPcmRingSamples;
  }

  // Producer side (worker). Blocks while full so TCP backpressure paces
  // the server; returns false when playback was aborted or shutting down.
  bool ringPush(Client& client, const int16_t* samples, size_t count, uint32_t generation) {
    size_t done = 0;
    while (done < count) {
      if (ringAbort.load(std::memory_order_acquire) || client.shutdown_.load(std::memory_order_acquire) ||
          ringGeneration.load(std::memory_order_acquire) != generation)
        return false;
      // If the playback task died (I2S write failure / missing module
      // clocks) nobody will ever drain the ring; blocking here would
      // wedge the worker forever with the session watchdogs unreachable.
      if (playing && !speaker.isPlaying()) {
        LOG_ERR("XZ", "SPK_TASK_DIED while ringPush blocked (ring used %u)",
                static_cast<unsigned>(ringUsed()));
        logHeap("ringpush-task-died");
        return false;
      }
      {
        std::lock_guard<std::mutex> lock(ringMutex);
        const size_t used = (ringTail + kPcmRingSamples - ringHead) % kPcmRingSamples;
        const size_t freeSpace = kPcmRingSamples - 1 - used;
        const size_t n = std::min(freeSpace, count - done);
        for (size_t i = 0; i < n; ++i) {
          ring[ringTail] = samples[done + i];
          ringTail = (ringTail + 1) % kPcmRingSamples;
        }
        done += n;
        if (n > 0) continue;
      }
      delay(5);
    }
    return true;
  }

  // Consumer side (persistent AudioManager playback task). Returning 0
  // ends the task, so block while the ring is empty (the slave I2S DMA
  // auto-clears to silence) and only return short on final shutdown.
  int ringRead(uint8_t* dst, size_t len) {
    const size_t want = len / sizeof(int16_t);
    size_t done = 0;
    while (done < want) {
      if (ringAbort.load(std::memory_order_acquire)) break;
      {
        std::lock_guard<std::mutex> lock(ringMutex);
        const size_t used = (ringTail + kPcmRingSamples - ringHead) % kPcmRingSamples;
        const size_t n = std::min(used, want - done);
        int16_t* out = reinterpret_cast<int16_t*>(dst);
        for (size_t i = 0; i < n; ++i) {
          out[done + i] = ring[ringHead];
          ringHead = (ringHead + 1) % kPcmRingSamples;
        }
        done += n;
        if (n > 0) continue;
      }
      delay(5);
    }
    return static_cast<int>(done * sizeof(int16_t));
  }

  void ringClear() {
    std::lock_guard<std::mutex> lock(ringMutex);
    ringHead = ringTail = 0;
  }

  ~Impl() {
    if (encoder) opus_encoder_destroy(encoder);
    if (decoder) opus_decoder_destroy(decoder);
    if (ring) heap_caps_free(ring);
  }
};


void Client::Impl::publish(Client& client) {
  std::lock_guard<std::mutex> lock(client.snapshotMutex_);
  client.snapshot_ = snap;
}

void Client::Impl::setPhase(Client& client, Phase phase, ErrorCode error, std::string detail) {
  snap.phase = phase;
  snap.error = error;
  snap.errorDetail = std::move(detail);
  phaseSinceMs = millis();
  publish(client);
}

// Sleeps in small slices; returns false when shutdown/reconnect was asked.
bool Client::Impl::sleepInterruptible(Client& client, uint32_t ms) {
  const uint32_t deadline = millis() + ms;
  while (static_cast<int32_t>(millis() - deadline) < 0) {
    if (client.shutdown_.load(std::memory_order_acquire) || client.reconnect_.load(std::memory_order_acquire))
      return false;
    delay(20);
  }
  return true;
}

bool Client::Impl::otaQuery(Client& client, OtaConfig& out, ErrorCode& error, std::string& detail) {
  // Request body per docs/ota.md: identity also travels in headers; the
  // body uuid must match Client-Id. No serial_number: this device uses
  // activation v1 (no provisioned serial/HMAC key).
  std::string body = "{\"version\":2,\"language\":\"zh-TW\",\"flash_size\":16777216,\"mac_address\":\"" + deviceId +
                     "\",\"uuid\":\"" + clientId + "\",\"chip_model_name\":\"esp32s3\",\"application\":{\"name\":\"" +
                     kAppName + "\",\"version\":\"" + kAppVersion + "\"},\"board\":{\"type\":\"" + kBoardType +
                     "\",\"name\":\"" + kBoardType + "\",\"ssid\":\"" + wire::jsonEscape(WiFi.SSID().c_str()) +
                     "\",\"rssi\":" + std::to_string(WiFi.RSSI()) + ",\"channel\":" + std::to_string(WiFi.channel()) +
                     ",\"ip\":\"" + WiFi.localIP().toString().c_str() + "\",\"mac\":\"" + deviceId +
                     "\"},\"display\":{\"monochrome\":true,\"width\":480,\"height\":800},"
                     "\"protocol\":{\"features\":{\"mcp\":true,\"aec\":false}}}";

  freeink::SecureHttpClient http;
  http.setInsecure();  // see transport note at the top of this file
  http.setTimeout(15000);
  http.setReuse(false);
  http.setUserAgent(std::string(kBoardType) + "/" + kAppVersion);
  if (!http.begin(kOtaUrl)) {
    error = ErrorCode::OtaFailed;
    detail = "bad OTA URL";
    return false;
  }
  http.addHeader("Device-Id", deviceId);
  http.addHeader("Client-Id", clientId);
  http.addHeader("Activation-Version", "1");
  http.addHeader("Accept-Language", "zh-TW");
  http.addHeader("Content-Type", "application/json");
  std::string response;
  const int status = http.sendRequest(
      "POST", reinterpret_cast<const uint8_t*>(body.data()), body.size(),
      [&response](const uint8_t* data, size_t len) {
        if (response.size() + len > 32768) return false;  // config is small; cap abuse
        response.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      [&client] {
        return client.shutdown_.load(std::memory_order_acquire) ||
               client.reconnect_.load(std::memory_order_acquire);
      });
  http.end();
  if (status != 200) {
    error = ErrorCode::OtaFailed;
    detail = "HTTP " + std::to_string(status);
    LOG_ERR("XZ", "OTA query failed: %s", detail.c_str());
    return false;
  }
  JsonDocument doc;
  if (deserializeJson(doc, response) != DeserializationError::Ok) {
    error = ErrorCode::OtaFailed;
    detail = "bad JSON";
    return false;
  }
  out = OtaConfig{};
  JsonObjectConst ws = doc["websocket"];
  if (!ws.isNull()) {
    out.hasWebsocket = true;
    out.wsUrl = ws["url"] | "";
    out.wsToken = ws["token"] | "";
  }
  out.hasMqttOnly = !out.hasWebsocket && !doc["mqtt"].isNull();
  JsonObjectConst activation = doc["activation"];
  if (!activation.isNull()) {
    out.activationCode = activation["code"] | "";
    out.activationMessage = activation["message"] | "";
  }
  const char* fwVersion = doc["firmware"]["version"] | "";
  if (fwVersion[0] != '\0') LOG_INF("XZ", "OTA firmware offer ignored: %s", fwVersion);
  LOG_INF("XZ", "OTA ok: ws=%d activation=%s", out.hasWebsocket ? 1 : 0,
          out.activationCode.empty() ? "none" : out.activationCode.c_str());
  return true;
}

// One activation poll. Returns the HTTP status (202 pending, 200 bound),
// or -1 on transport failure/abort.
int Client::Impl::otaActivateOnce(Client& client) {
  freeink::SecureHttpClient http;
  http.setInsecure();
  http.setTimeout(15000);
  http.setReuse(false);
  http.setUserAgent(std::string(kBoardType) + "/" + kAppVersion);
  if (!http.begin(kOtaActivateUrl)) return -1;
  http.addHeader("Device-Id", deviceId);
  http.addHeader("Client-Id", clientId);
  http.addHeader("Activation-Version", "1");
  http.addHeader("Accept-Language", "zh-TW");
  http.addHeader("Content-Type", "application/json");
  const char* body = "{}";  // v1: no serial-number proof
  const int status = http.sendRequest(
      "POST", reinterpret_cast<const uint8_t*>(body), 2,
      [](const uint8_t*, size_t) { return true; },
      [&client] {
        return client.shutdown_.load(std::memory_order_acquire) ||
               client.reconnect_.load(std::memory_order_acquire);
      });
  http.end();
  return status;
}

void Client::Impl::closeSocket() {
  if (socket) {
    socket->stop();
    socket.reset();
  }
  wsOpen = false;
  rxBuffer.clear();
  fragBuffer.clear();
  fragActive = false;
  sessionId.clear();
}

bool Client::Impl::connectWebSocket(Client& client, const OtaConfig& cfg, ErrorCode& error, std::string& detail) {
  const std::string url = cfg.wsUrl.empty() ? kFallbackWsUrl : cfg.wsUrl;
  bool secure = false;
  std::string rest;
  if (url.rfind("wss://", 0) == 0) {
    secure = true;
    rest = url.substr(6);
  } else if (url.rfind("ws://", 0) == 0) {
    rest = url.substr(5);
  } else {
    error = ErrorCode::WsFailed;
    detail = "bad ws url";
    return false;
  }
  std::string hostPort = rest;
  std::string path = "/";
  const size_t slash = rest.find('/');
  if (slash != std::string::npos) {
    hostPort = rest.substr(0, slash);
    path = rest.substr(slash);
  }
  std::string host = hostPort;
  uint16_t port = secure ? 443 : 80;
  const size_t colon = hostPort.rfind(':');
  if (colon != std::string::npos) {
    host = hostPort.substr(0, colon);
    const std::string portText = hostPort.substr(colon + 1);
    long parsedPort = 0;
    for (const char c : portText) {
      if (c < '0' || c > '9') { parsedPort = -1; break; }
      parsedPort = parsedPort * 10 + (c - '0');
      if (parsedPort > 65535) break;
    }
    if (parsedPort <= 0 || parsedPort > 65535) {
      error = ErrorCode::WsFailed;
      detail = "bad ws port";
      return false;
    }
    port = static_cast<uint16_t>(parsedPort);
  }
  if (host.empty()) {
    error = ErrorCode::WsFailed;
    detail = "bad ws host";
    return false;
  }

  closeSocket();
  if (secure) {
    auto secureClient = std::make_unique<freeink::SecureClient>();
    secureClient->setInsecure();  // see transport note at the top of this file
    secureClient->setTimeout(10000);
    secureClient->setAbortCallback([&client] {
      return client.shutdown_.load(std::memory_order_acquire) ||
             client.reconnect_.load(std::memory_order_acquire);
    });
    socket = std::move(secureClient);
  } else {
    socket = std::make_unique<WiFiClient>();
    socket->setTimeout(10000);
  }
  if (!socket->connect(host.c_str(), port)) {
    error = ErrorCode::WsFailed;
    detail = "connect " + host;
    closeSocket();
    return false;
  }

  uint8_t keyBytes[16];
  for (int i = 0; i < 4; ++i) {
    const uint32_t r = esp_random();
    memcpy(keyBytes + i * 4, &r, 4);
  }
  std::string request = "GET " + path + " HTTP/1.1\r\nHost: " + hostPort +
                        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " +
                        wire::base64(keyBytes, sizeof(keyBytes)) +
                        "\r\nSec-WebSocket-Version: 13\r\nProtocol-Version: 1\r\nDevice-Id: " + deviceId +
                        "\r\nClient-Id: " + clientId + "\r\nUser-Agent: " + kBoardType + "/" + kAppVersion + "\r\n";
  if (!cfg.wsToken.empty()) {
    request += "Authorization: ";
    if (cfg.wsToken.find(' ') == std::string::npos) request += "Bearer ";
    request += cfg.wsToken + "\r\n";
  }
  request += "\r\n";
  if (socket->write(reinterpret_cast<const uint8_t*>(request.data()), request.size()) != request.size()) {
    error = ErrorCode::WsFailed;
    detail = "upgrade write";
    closeSocket();
    return false;
  }

  // Read the upgrade response headers; bytes past the header terminator
  // belong to the first WebSocket frame and stay in rxBuffer.
  std::string response;
  const uint32_t deadline = millis() + 10000;
  size_t headerEnd = std::string::npos;
  while (static_cast<int32_t>(millis() - deadline) < 0) {
    if (client.shutdown_.load(std::memory_order_acquire) || client.reconnect_.load(std::memory_order_acquire)) {
      closeSocket();
      error = ErrorCode::WsFailed;
      detail = "aborted";
      return false;
    }
    const int avail = socket->available();
    if (avail > 0) {
      char buf[512];
      const int n = socket->read(reinterpret_cast<uint8_t*>(buf), std::min<int>(avail, sizeof(buf)));
      if (n > 0) {
        response.append(buf, static_cast<size_t>(n));
        if (response.size() > 8192) break;
        headerEnd = response.find("\r\n\r\n");
        if (headerEnd != std::string::npos) break;
        continue;
      }
    }
    if (!socket->connected() && socket->available() == 0) break;
    delay(5);
  }
  if (headerEnd == std::string::npos || response.find(" 101") > response.find("\r\n")) {
    error = ErrorCode::WsFailed;
    detail = "upgrade rejected";
    LOG_ERR("XZ", "WS upgrade failed: %.80s", response.c_str());
    closeSocket();
    return false;
  }
  rxBuffer = response.substr(headerEnd + 4);
  wsOpen = true;
  LOG_INF("XZ", "WS connected: %s%s", host.c_str(), path.c_str());
  return true;
}

bool Client::Impl::wsSend(uint8_t opcode, const uint8_t* data, size_t len) {
  if (!wsOpen || !socket) return false;
  uint8_t maskKey[4];
  const uint32_t r = esp_random();
  memcpy(maskKey, &r, 4);
  uint8_t header[14];
  const size_t headerLen = wire::frameHeader(opcode, len, maskKey, header);
  std::string frame;
  frame.reserve(headerLen + len);
  frame.append(reinterpret_cast<const char*>(header), headerLen);
  const size_t payloadAt = frame.size();
  frame.append(reinterpret_cast<const char*>(data), len);
  wire::applyMask(reinterpret_cast<uint8_t*>(&frame[payloadAt]), len, maskKey);
  size_t sent = 0;
  while (sent < frame.size()) {
    const size_t n = socket->write(reinterpret_cast<const uint8_t*>(frame.data()) + sent, frame.size() - sent);
    if (n == 0) {
      LOG_ERR("XZ", "WS send failed (%u/%u)", static_cast<unsigned>(sent), static_cast<unsigned>(frame.size()));
      return false;
    }
    sent += n;
  }
  return true;
}

bool Client::Impl::wsSendText(const std::string& text) {
  return wsSend(wire::kOpText, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

// Non-blocking receive of one complete message. Control frames are
// handled inline (ping -> pong); fragmented messages are reassembled.
Client::Impl::Rx Client::Impl::wsPoll(std::string& payload) {
  if (!wsOpen || !socket) return Rx::Error;
  // Drain whatever the transport has buffered.
  for (;;) {
    const int avail = socket->available();
    if (avail <= 0) break;
    uint8_t buf[1024];
    const int n = socket->read(buf, std::min<int>(avail, sizeof(buf)));
    if (n <= 0) break;
    rxBuffer.append(reinterpret_cast<const char*>(buf), static_cast<size_t>(n));
    if (rxBuffer.size() > wire::kMaxMessageBytes + 1024) return Rx::Error;
  }
  wire::FrameHead head;
  const int parsed = wire::parseFrameHead(reinterpret_cast<const uint8_t*>(rxBuffer.data()), rxBuffer.size(), head);
  if (parsed < 0) return Rx::Error;
  if (parsed == 0 || rxBuffer.size() < head.headerLen + head.payloadLen) {
    // Incomplete frame: only wait if more bytes can still arrive.
    if (!socket->connected() && socket->available() == 0) return Rx::Closed;
    return Rx::None;
  }

  std::string framePayload = rxBuffer.substr(head.headerLen, static_cast<size_t>(head.payloadLen));
  rxBuffer.erase(0, head.headerLen + static_cast<size_t>(head.payloadLen));
  if (head.masked)
    wire::applyMask(reinterpret_cast<uint8_t*>(&framePayload[0]), framePayload.size(), head.maskKey);

  switch (head.opcode) {
    case wire::kOpPing:
      wsSend(wire::kOpPong, reinterpret_cast<const uint8_t*>(framePayload.data()), framePayload.size());
      return Rx::None;
    case wire::kOpPong:
      return Rx::None;
    case wire::kOpClose:
      wsSend(wire::kOpClose, nullptr, 0);
      return Rx::Closed;
    case wire::kOpText:
    case wire::kOpBinary:
      if (head.fin) {
        payload = std::move(framePayload);
        return head.opcode == wire::kOpText ? Rx::Text : Rx::Binary;
      }
      fragBuffer = std::move(framePayload);
      fragOpcode = head.opcode;
      fragActive = true;
      return Rx::None;
    case wire::kOpContinuation:
      if (!fragActive) return Rx::Error;
      fragBuffer += framePayload;
      if (fragBuffer.size() > wire::kMaxMessageBytes) return Rx::Error;
      if (!head.fin) return Rx::None;
      payload = std::move(fragBuffer);
      fragBuffer.clear();
      fragActive = false;
      return fragOpcode == wire::kOpText ? Rx::Text : Rx::Binary;
    default:
      return Rx::Error;
  }
}

bool Client::Impl::waitHello(Client& client, ErrorCode& error, std::string& detail) {
  const std::string hello =
      "{\"type\":\"hello\",\"version\":1,\"features\":{\"mcp\":true,\"aec\":false},\"transport\":\"websocket\","
      "\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,\"channels\":1,\"frame_duration\":60}}";
  if (!wsSendText(hello)) {
    error = ErrorCode::WsFailed;
    detail = "hello send";
    return false;
  }
  const uint32_t deadline = millis() + kHelloTimeoutMs;
  while (static_cast<int32_t>(millis() - deadline) < 0) {
    if (client.shutdown_.load(std::memory_order_acquire) || client.reconnect_.load(std::memory_order_acquire)) {
      error = ErrorCode::WsFailed;
      detail = "aborted";
      return false;
    }
    std::string payload;
    const Rx rx = wsPoll(payload);
    if (rx == Rx::Text) {
      JsonDocument doc;
      if (deserializeJson(doc, payload) == DeserializationError::Ok &&
          std::string(doc["type"] | "") == "hello") {
        sessionId = doc["session_id"] | "";
        const int rate = doc["audio_params"]["sample_rate"] | 24000;
        const int frameMs = doc["audio_params"]["frame_duration"] | kFrameMs;
        serverRate = (rate == 8000 || rate == 12000 || rate == 16000 || rate == 24000 || rate == 48000) ? rate : 24000;
        serverFrameMs = frameMs > 0 ? frameMs : kFrameMs;
        LOG_INF("XZ", "hello ok: session=%s serverRate=%d frame=%dms", sessionId.c_str(), serverRate, serverFrameMs);
        return true;
      }
      // Other JSON before hello (alert etc.): keep waiting for hello.
      handleJson(client, payload);
    } else if (rx == Rx::Closed || rx == Rx::Error) {
      error = ErrorCode::WsFailed;
      detail = "closed before hello";
      return false;
    }
    delay(5);
  }
  error = ErrorCode::HelloTimeout;
  detail = "no server hello";
  return false;
}

void Client::Impl::handleJson(Client& client, const std::string& text) {
  JsonDocument doc;
  if (deserializeJson(doc, text) != DeserializationError::Ok) {
    LOG_ERR("XZ", "bad JSON from server (%u bytes)", static_cast<unsigned>(text.size()));
    return;
  }
  const std::string type = doc["type"] | "";
  if (type == "stt") {
    if (snap.phase != Phase::Listening && snap.phase != Phase::Thinking) return;
    if (awaitingTextEcho && snap.phase == Phase::Thinking) {
      // Echo of typed text (the server may normalize punctuation):
      // keep what the user typed on screen, just refresh the watchdog.
      awaitingTextEcho = false;
      setPhase(client, Phase::Thinking);
      return;
    }
    snap.userText = doc["text"] | "";
    ++snap.userTurnSeq;
    snap.assistantText.clear();
    setPhase(client, Phase::Thinking);
  } else if (type == "tts") {
    // A previous reply arriving after barge-in must not hijack the
    // listening state (or start playback into the open microphone).
    if (snap.phase == Phase::Listening) return;
    const std::string state = doc["state"] | "";
    if (state == "start") {
      awaitingTextEcho = false;  // reply began; no stt echo is coming
      snap.assistantText.clear();
      lastAudioMs = millis();
      setPhase(client, Phase::Speaking);
      LOG_INF("XZ", "tts start serverRate=%d (stack free min %u)", serverRate, stackFreeBytes());
      logHeap("tts-start");
      beginUtterance(client);
    } else if (state == "sentence_start") {
      const std::string sentence = sanitizeSentence(doc["text"] | "");
      if (!sentence.empty()) {
        if (!snap.assistantText.empty()) snap.assistantText += "\n";
        snap.assistantText += sentence;
        publish(client);
      }
    } else if (state == "stop") {
      // Let the ring drain; sessionLoop flips back to Ready. The
      // persistent playback task keeps running (silence) afterwards.
      LOG_INF("XZ", "tts stop (ring used %u, frames %u)", static_cast<unsigned>(ringUsed()),
              static_cast<unsigned>(decodeFrames));
      utteranceEof = true;
      ttsStopMs = millis();
    }
  } else if (type == "alert") {
    const std::string message = doc["message"] | "";
    LOG_ERR("XZ", "server alert: %s", message.c_str());
    snap.error = ErrorCode::ServerAlert;
    snap.errorDetail = message;
    publish(client);
  } else if (type == "mcp") {
    // MCP device tools (v1.7): to-do list tools the server LLM can call
    // by voice; unknown methods still get a polite unsupported reply.
    JsonVariantConst payload = doc["payload"];
    const std::string method = payload["method"] | "";
    if (!payload["id"].isNull() && !method.empty()) {
      std::string idJson;
      serializeJson(payload["id"], idJson);
      std::string result;
      if (method == "initialize") {
        result = "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},\"serverInfo\":{\"name\":\"" +
                 std::string(kAppName) + "\",\"version\":\"" + kAppVersion + "\"}}";
      } else if (method == "tools/list") {
        result = std::string("{\"tools\":") + sam::todo_mcp::toolsListJson() + "}";
      } else if (method == "tools/call" &&
                 sam::todo_mcp::callTool(payload["params"]["name"] | "", payload["params"]["arguments"], result)) {
        // result filled by the to-do tool handler.
      } else if (method == "ping") {
        result = "{}";
      } else {
        result = "{\"content\":[{\"type\":\"text\",\"text\":\"unsupported on this device\"}],\"isError\":true}";
      }
      wsSendText("{\"session_id\":\"" + wire::jsonEscape(sessionId) +
                 "\",\"type\":\"mcp\",\"payload\":{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"result\":" + result +
                 "}}");
    }
  } else if (type == "system") {
    // Never obey remote reboot etc. from the voice service.
    LOG_INF("XZ", "ignoring system command: %s", doc["command"] | "");
  }
  // llm (emotion), hello, custom, iot: nothing to do.
}

bool Client::Impl::ensureCodec() {
  int err = 0;
  if (!encoder) {
    encoder = opus_encoder_create(kUplinkRate, 1, OPUS_APPLICATION_VOIP, &err);
    if (!encoder || err != OPUS_OK) {
      LOG_ERR("XZ", "opus encoder create failed: %d", err);
      logHeap("opus-encoder-fail");
      return false;
    }
    opus_encoder_ctl(encoder, OPUS_SET_BITRATE(kUplinkBitrate));
    opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(kEncoderComplexity));
    opus_encoder_ctl(encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(encoder, OPUS_SET_DTX(0));
  }
  if (!decoder) {
    decoder = opus_decoder_create(serverRate, 1, &err);
    if (!decoder || err != OPUS_OK) {
      LOG_ERR("XZ", "opus decoder create failed: %d (rate %d)", err, serverRate);
      logHeap("opus-decoder-fail");
      return false;
    }
    LOG_INF("XZ", "opus decoder created @%d (downlink resampled to 16000 for the module)", serverRate);
  }
  return true;
}

// Full teardown of the audio session: playback task stopped, BOTH
// claims released, shared bus destroyed (channels deleted, module
// UART closed, PA off). This is the only way audio state is ever
// recycled -- v2.0 and earlier released/recycled one side at a time
// (speaker powerDown while the mic claim kept the bus alive, mic
// end() toggling RX between utterances), so a failure left
// half-torn-down state that the next attempt inherited: first the
// speaker could not start, then the mic could not either.
// ringAbort must already be set by the caller when a playback task
// may be blocked in ringRead (cleanup); during a session rebuild
// the task is either dead or drained via stop() first.
void Client::Impl::teardownAudioSession(const char* why) {
  if (playing || speakerBegun || micBegun)
    LOG_INF("XZ", "audio session teardown why=%s playing=%d spk=%d mic=%d", why, playing ? 1 : 0,
            speakerBegun ? 1 : 0, micBegun ? 1 : 0);
  // powerDown() stops the task and releases the speaker claim; it
  // refuses to release while the task is still alive (SDK guard),
  // in which case speakerBegun stays set and the next ensure retries
  // the teardown instead of claiming over a live task.
  speaker.powerDown();
  if (!speaker.isPlaying()) speakerBegun = false;
  playing = false;
  mic.end();
  micBegun = false;
  utteranceActive.store(false, std::memory_order_release);
  utteranceEof = false;
  ringClear();
}

// Starts (or fully rebuilds) the persistent full-duplex session:
// speaker claim -> mic claim (RX enabled) -> playback task (TX
// enabled). Both channels then stay enabled for the whole page
// session; utterances never toggle them. Called at worker start
// (before OTA/TLS), at connect, and at TTS time only if the session
// is not already up. A failed attempt tears everything down and
// retries once from a clean bus (module AT setup re-runs), with a
// settle delay so the module sees a clean UART/mode sequence.
bool Client::Impl::ensureAudioSession(Client& client, const char* why) {
  if (playing && speaker.isPlaying() && micBegun) return true;
  if (playing && !speaker.isPlaying())
    LOG_ERR("XZ", "SPK_TASK_DIED detected at ensureAudioSession(%s); full rebuild", why);
  // Teardown clears utterance state; a rebuild triggered from
  // beginUtterance must not lose the in-progress reply marker.
  const bool wasUtterance = utteranceActive.load(std::memory_order_acquire);
  // Max 3 retries (4 attempts total) with growing backoff, then stop
  // and surface the failure -- never loop forever draining power.
  for (int attempt = 0; attempt < 4; ++attempt) {
    if (attempt > 0) {
      snap.errorDetail = "麥克風重試 " + std::to_string(attempt) + "/3";
      publish(client);
      LOG_INF("XZ", "audio session retry %d/3 why=%s", attempt, why);
      delay(250 * attempt);  // 250/500/750 ms backoff
    }
    teardownAudioSession(why);
    if (speakerBegun) {
      // Previous playback task still alive: do not claim over it.
      lastSpeakerError = heapDetail("SPK_TASK_STUCK");
      LOG_ERR("XZ", "%s attempt %d why=%s (old playback task did not stop)", lastSpeakerError.c_str(),
              attempt, why);
      delay(250);
      continue;
    }
    logHeap(why);
    if (!speaker.begin()) {
      lastSpeakerError = heapDetail("SPK_BEGIN");
      LOG_ERR("XZ", "%s attempt %d why=%s (claim/UART/DMA; see [metalio-audio] line above)",
              lastSpeakerError.c_str(), attempt, why);
      logHeap("spk-begin-fail");
      continue;
    }
    speakerBegun = true;
    // Mic claim + RX enable BEFORE TX enable/streaming, so both
    // directions of the slave duplex pair come up together and
    // neither is ever toggled afterwards (see lifecycle note).
    if (!mic.begin(kUplinkRate)) {
      lastSpeakerError = heapDetail("MIC_BEGIN");
      LOG_ERR("XZ", "%s attempt %d why=%s (mic claim/RX enable; see [metalio-audio] line above)",
              lastSpeakerError.c_str(), attempt, why);
      logHeap("mic-begin-fail");
      continue;
    }
    micBegun = true;
    // Idle/listening gain is 0 so a barge-in tail or PA hiss never
    // feeds the microphone; beginUtterance restores user volume.
    speaker.setVolume(utteranceActive.load(std::memory_order_acquire)
                          ? client.volume_.load(std::memory_order_acquire)
                          : 0);
    freeink::AudioManager::PcmSource source;
    Impl* self = this;
    source.read = [self](uint8_t* dst, size_t len) { return self->ringRead(dst, len); };
    source.seek = nullptr;
    // 16000 mono always: the Metalio module only clocks 16 kHz, so
    // the 24 kHz server downlink is resampled in decodeAndPlay.
    // 6K stack: source only copies from the PCM ring; buffers are PSRAM.
    if (!speaker.playPcm(source, 16000, 1, 6144)) {
      lastSpeakerError = heapDetail("SPK_PLAYPCM");
      LOG_ERR("XZ", "%s attempt %d why=%s (tx enable or 6KB task stack; see [metalio-audio] line above)",
              lastSpeakerError.c_str(), attempt, why);
      logHeap("spk-playpcm-fail");
      continue;
    }
    // Verify the task survives priming (silence write + PA on).
    bool alive = false;
    for (int i = 0; i < 25; ++i) {
      delay(10);
      if (!speaker.isPlaying()) break;
      if (i == 24) alive = true;
    }
    if (!alive) {
      lastSpeakerError = heapDetail("SPK_PRIME_DEAD");
      LOG_ERR("XZ", "%s attempt %d why=%s (task died priming; module clocks?)", lastSpeakerError.c_str(),
              attempt, why);
      logHeap("spk-prime-dead");
      continue;
    }
    playing = true;
    if (wasUtterance) utteranceActive.store(true, std::memory_order_release);
    snap.errorDetail.clear();
    LOG_INF("XZ", "full-duplex audio session up why=%s attempt %d (stack free min %u)", why, attempt,
            stackFreeBytes());
    logHeap("audio-session-up");
    return true;
  }
  teardownAudioSession("ensure-failed");
  if (wasUtterance) {
    speakerUnavailable = true;
    snap.error = ErrorCode::SpeakerFailed;
    snap.errorDetail = lastSpeakerError;
    publish(client);
  }
  LOG_ERR("XZ", "audio session unavailable why=%s: %s", why, lastSpeakerError.c_str());
  return false;
}


// One TTS reply: reset ring/resampler and make sure the persistent
// task is alive. Failure is NOT fatal to the session: the reply
// continues text-only and the next utterance retries.
bool Client::Impl::beginUtterance(Client& client) {
  if (utteranceActive.load(std::memory_order_acquire)) {
    if (!utteranceEof) return !speakerUnavailable;
    abortUtterance("next-tts");  // previous reply still draining: cut its tail
  }
  utteranceActive.store(true, std::memory_order_release);
  utteranceEof = false;
  speakerUnavailable = false;
  decodeFrames = 0;
  ringClear();
  resamplePos = 0.0;
  resamplePrimed = false;
  if (!ensureAudioSession(client, "tts")) return false;
  speaker.setVolume(client.volume_.load(std::memory_order_acquire));
  if (snap.error == ErrorCode::SpeakerFailed) {
    snap.error = ErrorCode::None;
    snap.errorDetail.clear();
    publish(client);
  }
  LOG_INF("XZ", "utterance playback ready vol=%u ringUsed=%u",
          static_cast<unsigned>(client.volume_.load(std::memory_order_acquire)),
          static_cast<unsigned>(ringUsed()));
  return true;
}

// Barge-in / session teardown of the current reply only. The playback
// task and TX channel stay up; queued ring audio is dropped (a <=32 ms
// consumer buffer + DMA tail may still sound, gain is cut to 0).
void Client::Impl::abortUtterance(const char* why) {
  const size_t used = ringUsed();
  ringGeneration.fetch_add(1, std::memory_order_acq_rel);
  ringClear();
  utteranceActive.store(false, std::memory_order_release);
  utteranceEof = false;
  if (speakerBegun) speaker.setVolume(0);
  if (used > 0) LOG_INF("XZ", "utterance aborted why=%s dropped %u samples", why, static_cast<unsigned>(used));
}

bool Client::Impl::decodeAndPlay(Client& client, const uint8_t* packet, size_t len) {
  if (!ensureCodec()) return false;
  if (!utteranceActive.load(std::memory_order_acquire)) beginUtterance(client);
  if (speakerUnavailable) { lastAudioMs = millis(); return true; }  // text-only reply: drop audio
  const uint32_t generation = ringGeneration.load(std::memory_order_acquire);
  // Shared tail for both ringPush sites: a failed push is shutdown
  // (return false), a barge-in generation change (drop frame, keep
  // session), or a dead playback task (text-only reply, keep session;
  // v1.9 let this kill sessionLoop and wedge the page).
  auto pushed = [this, &client, generation](bool ok) {
    if (ok) return true;
    if (client.shutdown_.load(std::memory_order_acquire)) return false;
    if (ringGeneration.load(std::memory_order_acquire) != generation) return true;
    playing = false;
    speakerUnavailable = true;
    lastSpeakerError = heapDetail("SPK_TASK_DIED");
    snap.error = ErrorCode::SpeakerFailed;
    snap.errorDetail = lastSpeakerError;
    publish(client);
    ringClear();
    LOG_ERR("XZ", "%s during TTS; reply continues text-only", lastSpeakerError.c_str());
    return true;
  };
  // Pass the packet's exact sample count as frame_size, never the whole
  // scratch buffer: libopus is built with VAR_ARRAYS, so its temporary
  // arrays are sized from frame_size on this task's stack. A 60 ms
  // 24 kHz frame is 1440 samples; the old 5760 cap asked for 4x the
  // stack temporaries the frame needs.
  const int expected = opus_packet_get_nb_samples(packet, static_cast<opus_int32>(len), serverRate);
  if (expected <= 0 || expected > static_cast<int>(sizeof(downlinkPcm) / sizeof(downlinkPcm[0]))) {
    LOG_ERR("XZ", "opus packet rejected: nb_samples=%d (%u bytes, rate %d)", expected,
            static_cast<unsigned>(len), serverRate);
    return true;  // skip the bad frame, keep the session
  }
  const int samples = opus_decode(decoder, packet, static_cast<opus_int32>(len), downlinkPcm, expected, 0);
  if (samples < 0) {
    LOG_ERR("XZ", "opus decode failed: %d (%u bytes)", samples, static_cast<unsigned>(len));
    return true;  // skip the bad frame, keep the session
  }
  if (decodeFrames++ == 0) {
    LOG_INF("XZ", "first TTS frame: %u bytes -> %d samples @%d playing=%d ringUsed=%u (stack free min %u)",
            static_cast<unsigned>(len), samples, serverRate, speaker.isPlaying() ? 1 : 0,
            static_cast<unsigned>(ringUsed()), stackFreeBytes());
  }
  lastAudioMs = millis();
  if (serverRate == 16000) return pushed(ringPush(client, downlinkPcm, static_cast<size_t>(samples), generation));
  // Linear resample serverRate -> 16 kHz (the Metalio module only clocks
  // 16 kHz). Speech-grade; SamAudio uses the same approach for music.
  const double step = static_cast<double>(serverRate) / 16000.0;
  size_t outCount = 0;
  double pos = resamplePrimed ? resamplePos : 0.0;
  while (pos < samples && outCount < sizeof(resampled) / sizeof(resampled[0])) {
    const int i = static_cast<int>(pos);
    const double frac = pos - i;
    const int16_t a = i < 0 ? resamplePrev : downlinkPcm[i];
    const int16_t b = (i + 1 < samples) ? downlinkPcm[i + 1] : downlinkPcm[samples - 1];
    resampled[outCount++] = static_cast<int16_t>(a + (b - a) * frac);
    pos += step;
  }
  resamplePos = pos - samples;
  resamplePrev = downlinkPcm[samples - 1];
  resamplePrimed = true;
  return pushed(ringPush(client, resampled, outCount, generation));
}

// One push-to-talk utterance: listen start, stream Opus while held,
// listen stop. Returns false when the session is broken.
bool Client::Impl::listenOnce(Client& client) {
  if (!ensureCodec()) {
    setPhase(client, Phase::Error, ErrorCode::MicFailed, "opus");
    return false;
  }
  opus_encoder_ctl(encoder, OPUS_RESET_STATE);
  if (decoder) opus_decoder_ctl(decoder, OPUS_RESET_STATE);
  // Mic claim + RX channel are session-persistent (v2.1 full
  // duplex); listen start never begins/ends the mic. If the session
  // is down (earlier failure), rebuild it whole here.
  if (!micBegun || !playing || !speaker.isPlaying()) {
    if (!ensureAudioSession(client, "listen")) {
      setPhase(client, Phase::Error, ErrorCode::MicFailed, lastSpeakerError);
      return false;
    }
  }
  // Headphone connected: module is in music (A2DP) mode where no
  // mic path is fed -- switch to call (SCO) mode for the utterance
  // so the headphone mic reaches I2S RX (stock call_mode_task).
  const bool headphoneCall = SamBtAudio::connected() && SamBtAudio::setCallMode(true);
  if (SamBtAudio::connected())
    LOG_INF("XZ", "headphone listen: call mode %s", headphoneCall ? "on" : "FAILED");
  // Drain stale RX samples captured while idle/speaking so the
  // utterance starts at the key press, not up to a DMA ring earlier.
  {
    int16_t stale[32];
    for (int i = 0; i < 200 && mic.read(stale, 32, 0) > 0; ++i) {
    }
  }
  const std::string start = "{\"session_id\":\"" + wire::jsonEscape(sessionId) +
                            "\",\"type\":\"listen\",\"state\":\"start\",\"mode\":\"manual\"}";
  if (!wsSendText(start)) {
    setPhase(client, Phase::Error, ErrorCode::Disconnected);
    return false;
  }
  snap.error = ErrorCode::None;
  snap.listenMs = 0;
  snap.level = 0;
  snap.assistantText.clear();
  awaitingTextEcho = false;
  setPhase(client, Phase::Listening);
  // Boundary log: v1.7's crash report ended at "hello ok" with no
  // utterance log, so the next report must bracket listenOnce exactly.
  LOG_INF("XZ", "listen start (stack free min %u)", stackFreeBytes());

  const uint32_t startedMs = millis();
  uint32_t lastPublishMs = 0;
  uint32_t framesSent = 0;
  bool ok = true;
  bool sentAny = false;
  // Diagnostics (v3.18, utterance sometimes truncated to first word):
  // distinguish early key release / mic silence / short reads / send
  // failure from the log alone.
  uint32_t samplesRead = 0;
  uint32_t zeroReads = 0;
  uint32_t zeroStreak = 0;
  uint32_t voicedFrames = 0;
  uint32_t bytesSent = 0;
  int maxPeak = 0;
  uint32_t tailFrames = 0;  // frames captured after key release
  while (!client.shutdown_.load(std::memory_order_acquire) && millis() - startedMs < kMaxListenMs &&
         (client.talkHeld_.load(std::memory_order_acquire) || (sentAny && tailFrames < 6))) {
    if (!client.talkHeld_.load(std::memory_order_acquire)) ++tailFrames;
    // Fill one 60 ms frame. Metalio mic.read returns at most 32 samples.
    // Tail frames fill fully even after release so the last syllable
    // is captured, not padded over (360 ms tail).
    size_t filled = 0;
    int peak = 0;
    while (filled < kUplinkFrameSamples && !client.shutdown_.load(std::memory_order_acquire)) {
      const int got = mic.read(uplinkPcm + filled, std::min<size_t>(32, kUplinkFrameSamples - filled), 20);
      if (got < 0) {
        ok = false;
        break;
      }
      if (got == 0) {
        ++zeroReads;
        if (++zeroStreak > 200) {  // mic stalled ~4 s: fail, don't hang
          ok = false;
          break;
        }
        if (!client.talkHeld_.load(std::memory_order_acquire) && tailFrames > 0) break;
        continue;
      }
      zeroStreak = 0;
      samplesRead += static_cast<uint32_t>(got);
      for (int i = 0; i < got; ++i) {
        const int v = uplinkPcm[filled + i] < 0 ? -uplinkPcm[filled + i] : uplinkPcm[filled + i];
        if (v > peak) peak = v;
      }
      filled += static_cast<size_t>(got);
    }
    if (!ok) break;
    if (filled == 0) break;
    if (filled < kUplinkFrameSamples) {
      // Key released mid-frame: pad with silence so the tail is heard.
      memset(uplinkPcm + filled, 0, (kUplinkFrameSamples - filled) * sizeof(int16_t));
    }
    const int packetLen = opus_encode(encoder, uplinkPcm, kUplinkFrameSamples, uplinkPacket, sizeof(uplinkPacket));
    if (packetLen < 0) {
      LOG_ERR("XZ", "opus encode failed: %d", packetLen);
      ok = false;
      break;
    }
    if (packetLen > 0 && !wsSend(wire::kOpBinary, uplinkPacket, static_cast<size_t>(packetLen))) {
      ok = false;
      break;
    }
    if (framesSent++ == 0) {
      LOG_INF("XZ", "first uplink frame: %d bytes (stack free min %u)", packetLen, stackFreeBytes());
    }
    sentAny = true;
    if (peak > maxPeak) maxPeak = peak;
    if (peak > 500) ++voicedFrames;
    if (packetLen > 0) bytesSent += static_cast<uint32_t>(packetLen);
    // Service ping/close between frames; server audio is not expected
    // while listening and is dropped if it arrives.
    std::string payload;
    const Rx rx = wsPoll(payload);
    if (rx == Rx::Text) handleJson(client, payload);
    if (rx == Rx::Closed || rx == Rx::Error) {
      ok = false;
      break;
    }
    const uint32_t now = millis();
    if (now - lastPublishMs >= 250) {
      lastPublishMs = now;
      snap.listenMs = now - startedMs;
      snap.level = std::min(100, peak * 100 / 32767);
      publish(client);
    }
  }

  LOG_INF("XZ",
          "listen end: %u frames (%u voiced, tail %u), %lu ms, samples %u, zeroReads %u, "
          "maxPeak %d, bytes %u, ok=%d (stack free min %u)",
          static_cast<unsigned>(framesSent), static_cast<unsigned>(voicedFrames),
          static_cast<unsigned>(tailFrames), static_cast<unsigned long>(millis() - startedMs),
          static_cast<unsigned>(samplesRead), static_cast<unsigned>(zeroReads), maxPeak,
          static_cast<unsigned>(bytesSent), ok ? 1 : 0, stackFreeBytes());
  // RX stays enabled (full-duplex session); disabling it here is
  // what preceded every TTS speaker failure through v2.0.
  snap.listenMs = millis() - startedMs;
  snap.level = 0;
  if (headphoneCall) SamBtAudio::setCallMode(false);  // TTS via A2DP
  if (!ok) {
    setPhase(client, Phase::Error, ErrorCode::Disconnected);
    return false;
  }
  if (!sentAny) {
    // Key released before the first frame: nothing for the server to
    // recognize, so abort instead of waiting out the thinking timeout.
    wsSendText("{\"session_id\":\"" + wire::jsonEscape(sessionId) +
               "\",\"type\":\"abort\",\"reason\":\"wake_word_detected\"}");
    setPhase(client, Phase::Ready);
    return true;
  }
  const std::string stop = "{\"session_id\":\"" + wire::jsonEscape(sessionId) +
                           "\",\"type\":\"listen\",\"state\":\"stop\"}";
  if (!wsSendText(stop)) {
    setPhase(client, Phase::Error, ErrorCode::Disconnected);
    return false;
  }
  LOG_INF("XZ", "utterance sent: %lu ms, %u frames (stack free min %u)",
          static_cast<unsigned long>(snap.listenMs), static_cast<unsigned>(framesSent), stackFreeBytes());
  // Both channels stay up across listen (v2.1 full duplex):
  // nothing is created, enabled, disabled or recycled here, so TTS
  // start cannot fail the way the per-utterance toggling did.
  logHeap("listen-end");
  setPhase(client, Phase::Thinking);
  return true;
}

// Typed-text utterance: listen/detect carrying the text (see the
// protocol note at the top). Barges in over a reply like push-to-talk
// does. Returns false when the session is broken.
bool Client::Impl::sendTextOnce(Client& client, const std::string& text) {
  if (snap.phase == Phase::Speaking || snap.phase == Phase::Thinking ||
      utteranceActive.load(std::memory_order_acquire)) {
    wsSendText("{\"session_id\":\"" + wire::jsonEscape(sessionId) +
               "\",\"type\":\"abort\",\"reason\":\"wake_word_detected\"}");
    abortUtterance("text-barge-in");
  }
  const std::string msg = "{\"session_id\":\"" + wire::jsonEscape(sessionId) +
                          "\",\"type\":\"listen\",\"state\":\"detect\",\"text\":\"" + wire::jsonEscape(text) + "\"}";
  if (!wsSendText(msg)) {
    // Socket died while typing (idle close is common): keep the text
    // queued so the retry tap reconnects and sends it, instead of
    // making the user retype. No generation bump: no auto-reconnect
    // loop if the server keeps dropping the session.
    std::lock_guard<std::mutex> lock(client.pendingTextMutex_);
    if (client.pendingText_.empty()) client.pendingText_ = text;
    setPhase(client, Phase::Error, ErrorCode::Disconnected);
    return false;
  }
  LOG_INF("XZ", "text sent: %u bytes", static_cast<unsigned>(text.size()));
  snap.userText = text;
  ++snap.userTurnSeq;
  snap.assistantText.clear();
  snap.listenMs = 0;
  snap.level = 0;
  awaitingTextEcho = true;
  setPhase(client, Phase::Thinking);
  return true;
}

// Wi-Fi check -> OTA -> (activation) -> WebSocket -> hello. On success
// the phase is Ready. Error phases are published here.
bool Client::Impl::connectFlow(Client& client) {
  if (WiFi.status() != WL_CONNECTED) {
    setPhase(client, Phase::NoWifi, ErrorCode::NoWifi);
    return false;
  }
  if (deviceId.empty()) deviceId = deviceMac();
  if (clientId.empty()) clientId = loadOrCreateClientId();

  for (int round = 0; round < 4; ++round) {
    if (client.shutdown_.load(std::memory_order_acquire) || client.reconnect_.load(std::memory_order_acquire))
      return false;
    setPhase(client, Phase::Connecting);
    OtaConfig cfg;
    ErrorCode error = ErrorCode::None;
    std::string detail;
    if (!otaQuery(client, cfg, error, detail)) {
      setPhase(client, Phase::Error, error, detail);
      return false;
    }
    if (!cfg.activationCode.empty()) {
      snap.bound = false;
      snap.activationCode = cfg.activationCode;
      setPhase(client, Phase::Activating);
      LOG_INF("XZ", "activation code: %s", cfg.activationCode.c_str());
      const uint32_t roundDeadline = millis() + kActivationRoundMs;
      bool bound = false;
      while (static_cast<int32_t>(millis() - roundDeadline) < 0) {
        if (!sleepInterruptible(client, kActivationPollMs)) return false;
        const int status = otaActivateOnce(client);
        if (status == 200) {
          bound = true;
          break;
        }
        if (status == 202) continue;
        LOG_ERR("XZ", "activation poll: HTTP %d", status);
        if (status > 0 && status != 404) {
          setPhase(client, Phase::Error, ErrorCode::ActivationFailed, "HTTP " + std::to_string(status));
          return false;
        }
        // Transport hiccup / 404 (code not yet registered server-side):
        // keep polling until the round deadline.
      }
      snap.activationCode.clear();
      if (!bound) continue;  // code expired: re-query for a fresh one
      snap.bound = true;
      continue;  // re-query OTA for the bound config (fresh token)
    }
    snap.bound = true;
    snap.activationCode.clear();
    if (cfg.hasMqttOnly) {
      setPhase(client, Phase::Error, ErrorCode::WsFailed, "mqtt only");
      return false;
    }
    if (!connectWebSocket(client, cfg, error, detail)) {
      setPhase(client, Phase::Error, error, detail);
      return false;
    }
    // Decoder rate follows the server hello; recreate it per session.
    if (decoder) {
      opus_decoder_destroy(decoder);
      decoder = nullptr;
    }
    if (!waitHello(client, error, detail)) {
      closeSocket();
      setPhase(client, Phase::Error, error, detail);
      return false;
    }
    if (!ensureCodec()) {
      closeSocket();
      setPhase(client, Phase::Error, ErrorCode::MicFailed, "opus");
      return false;
    }
    // Playback was pre-started at worker start (before TLS). If that
    // failed (e.g. SamAudio still held the claim) or the task died,
    // retry here; failure is not fatal -- text dialogue still works
    // and beginUtterance retries at TTS time with coded logs.
    if (!ensureAudioSession(client, "connect"))
      LOG_ERR("XZ", "audio session not ready at connect: %s (will retry at TTS)", lastSpeakerError.c_str());
    logHeap("connect-ready");
    setPhase(client, Phase::Ready);
    return true;
  }
  setPhase(client, Phase::Error, ErrorCode::ActivationFailed, "too many rounds");
  return false;
}

void Client::Impl::sessionLoop(Client& client) {
  while (!client.shutdown_.load(std::memory_order_acquire) &&
         !client.reconnect_.load(std::memory_order_acquire)) {
    if (WiFi.status() != WL_CONNECTED) {
      abortUtterance("wifi-lost");
      closeSocket();
      setPhase(client, Phase::NoWifi, ErrorCode::NoWifi);
      return;
    }
    const Phase phase = snap.phase;
    if (phase == Phase::Error) return;  // workerMain waits for talk/reconnect/text
    // Queued typed text goes out before push-to-talk so a talk press
    // right after submitting cannot abort the text reply instead.
    if (phase == Phase::Ready || phase == Phase::Thinking || phase == Phase::Speaking) {
      std::string text;
      if (client.takePendingText(text)) {
        if (!sendTextOnce(client, text)) return;
        continue;
      }
    }
    if (client.talkHeld_.load(std::memory_order_acquire) &&
        (phase == Phase::Ready || phase == Phase::Thinking || phase == Phase::Speaking)) {
      if (phase == Phase::Speaking || phase == Phase::Thinking ||
          utteranceActive.load(std::memory_order_acquire)) {
        // Barge-in: tell the server to stop speaking, drop local audio.
        wsSendText("{\"session_id\":\"" + wire::jsonEscape(sessionId) +
                   "\",\"type\":\"abort\",\"reason\":\"wake_word_detected\"}");
        abortUtterance("barge-in");
      }
      if (!listenOnce(client)) return;
      continue;
    }

    std::string payload;
    const Rx rx = wsPoll(payload);
    if (rx == Rx::Text) {
      handleJson(client, payload);
    } else if (rx == Rx::Binary) {
      if (snap.phase == Phase::Speaking || snap.phase == Phase::Thinking) {
        if (snap.phase == Phase::Thinking) setPhase(client, Phase::Speaking);
        if (!decodeAndPlay(client, reinterpret_cast<const uint8_t*>(payload.data()), payload.size())) {
          abortUtterance("decode-shutdown");
          return;  // only shutdown ends the session here; speaker
                   // failure is handled inside as text-only reply
        }
      }
      // Binary while Ready/Listening is dropped per the protocol.
    } else if (rx == Rx::Closed || rx == Rx::Error) {
      abortUtterance("socket-closed");
      closeSocket();
      setPhase(client, Phase::Error, ErrorCode::Disconnected);
      return;
    }

    // Watchdogs and playback drain.
    const uint32_t now = millis();
    if (snap.phase == Phase::Thinking && now - phaseSinceMs > kThinkingTimeoutMs) {
      LOG_ERR("XZ", "thinking timeout");
      setPhase(client, Phase::Ready, ErrorCode::Timeout);
    } else if (snap.phase == Phase::Speaking) {
      if (playing && !speaker.isPlaying() && decodeFrames > 0 && !speakerUnavailable) {
        // Task died mid-reply (DMA write timeout = module clocks gone).
        playing = false;
        speakerUnavailable = true;
        lastSpeakerError = heapDetail("SPK_TASK_DIED");
        snap.error = ErrorCode::SpeakerFailed;
        snap.errorDetail = lastSpeakerError;
        publish(client);
        ringClear();
        LOG_ERR("XZ", "%s mid-reply; text-only until next utterance", lastSpeakerError.c_str());
      }
      if (utteranceEof && ringUsed() == 0 && now - ttsStopMs >= 250) {
        // 250 ms grace covers the consumer buffer + DMA tail still
        // sounding after the ring empties.
        utteranceActive.store(false, std::memory_order_release);
        utteranceEof = false;
        if (speakerBegun) speaker.setVolume(0);
        LOG_INF("XZ", "utterance drained; back to Ready (playing=%d)", speaker.isPlaying() ? 1 : 0);
        setPhase(client, Phase::Ready, snap.error, snap.errorDetail);
      } else if (now - lastAudioMs > kSpeakingIdleTimeoutMs && ringUsed() == 0) {
        LOG_ERR("XZ", "speaking idle timeout");
        abortUtterance("speaking-idle-timeout");
        setPhase(client, Phase::Ready, ErrorCode::Timeout);
      }
    }
    if (rx == Rx::None) delay(5);
  }
}

void Client::Impl::cleanupAudio() {
  // Final shutdown: ringAbort makes ringRead return 0 so the
  // persistent task drains and exits; teardown then releases BOTH
  // claims and destroys the bus for SamAudio, leaving no residual
  // claim/channel state for the next page entry.
  abortUtterance("cleanup");
  ringAbort.store(true, std::memory_order_release);
  teardownAudioSession("cleanup");
  if (speakerBegun)
    LOG_ERR("XZ", "cleanup: playback task still alive, speaker claim retained for retry");
  logHeap("cleanup");
}

// --- Client lifecycle -----------------------------------------------------

Client::~Client() { stop(); }

bool Client::start() {
  if (taskRunning_.load(std::memory_order_acquire)) return true;
  shutdown_.store(false, std::memory_order_release);
  reconnect_.store(false, std::memory_order_release);
  talkHeld_.store(false, std::memory_order_release);
  clearPendingText();  // never send text typed in a previous page visit
  if (!impl_) {
    // Impl carries the 64 KB PCM ring plus codec/audio objects; prefer
    // PSRAM, fall back to internal heap. Placement-new because Impl has
    // non-trivial members (mutex, strings, SDK audio objects).
    void* mem = heap_caps_malloc(sizeof(Impl), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mem) mem = heap_caps_malloc(sizeof(Impl), MALLOC_CAP_8BIT);
    if (!mem) {
      LOG_ERR("XZ", "OOM: Impl (%u bytes)", static_cast<unsigned>(sizeof(Impl)));
      return false;
    }
    impl_ = new (mem) Impl();
    impl_->ring = static_cast<int16_t*>(
        heap_caps_malloc(kPcmRingSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!impl_->ring)
      impl_->ring =
          static_cast<int16_t*>(heap_caps_malloc(kPcmRingSamples * sizeof(int16_t), MALLOC_CAP_8BIT));
    if (!impl_->ring) {
      LOG_ERR("XZ", "OOM: PCM ring");
      impl_->~Impl();
      heap_caps_free(impl_);
      impl_ = nullptr;
      return false;
    }
  }
  taskRunning_.store(true, std::memory_order_release);
  // 32 KB stack: libopus is built with VAR_ARRAYS, so encode/decode
  // temporaries live on this stack, nested inside wsPoll/handleJson and
  // sharing the task with the wolfSSL handshake. The v1.7 crash dump
  // (PANIC, empty reason, stack window full of Opus spectral arrays,
  // death inside listenOnce before "utterance sent") is consistent with
  // the old 24 KB stack being overrun/corrupted on the release path;
  // boundary logs now print the high-water mark to prove the margin.
  // Stack in PSRAM first, like the stock firmware's opus_codec task
  // (26 KB PSRAM stack, internal TCB): the 32 KB contiguous internal
  // stack was a major internal-RAM consumer competing with I2S DMA.
  workerStackPsram_ = true;
  if (xTaskCreatePinnedToCoreWithCaps(workerEntry, "xiaozhi", 32768, this, 8, nullptr, 0,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
    workerStackPsram_ = false;
    if (xTaskCreatePinnedToCore(workerEntry, "xiaozhi", 32768, this, 8, nullptr, 0) != pdPASS) {
      taskRunning_.store(false, std::memory_order_release);
      LOG_ERR("XZ", "worker task create failed");
      return false;
    }
  }
  return true;
}

void Client::stop() {
  shutdown_.store(true, std::memory_order_release);
  talkHeld_.store(false, std::memory_order_release);
  clearPendingText();
  // Bounded join: every worker wait is interruptible or time-capped
  // (HTTP abort callback, socket timeouts, ring flags). 20 s covers a
  // worst-case TLS handshake + activation poll cycle.
  for (int i = 0; i < 2000 && taskRunning_.load(std::memory_order_acquire); ++i) delay(10);
  if (taskRunning_.load(std::memory_order_acquire)) {
    LOG_ERR("XZ", "worker did not stop in time; leaking Impl to stay safe");
    return;  // never free state a live task may touch
  }
  if (impl_) {
    impl_->~Impl();
    heap_caps_free(impl_);
    impl_ = nullptr;
  }
}

void Client::setVolume(uint8_t percent) {
  if (percent > 100) percent = 100;
  volume_.store(percent, std::memory_order_release);
  // Idle/listening gain stays 0 (see ensureAudioSession); the stored volume
  // is applied at beginUtterance and live during a reply.
  if (impl_ && impl_->speakerBegun && impl_->utteranceActive.load(std::memory_order_acquire))
    impl_->speaker.setVolume(percent);
}

bool Client::sendText(std::string text) {
  const size_t first = text.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return false;  // empty / whitespace only
  const size_t last = text.find_last_not_of(" \t\r\n");
  text = text.substr(first, last - first + 1);
  if (!running() || shutdown_.load(std::memory_order_acquire)) return false;
  {
    std::lock_guard<std::mutex> lock(pendingTextMutex_);
    pendingText_ = std::move(text);
  }
  pendingTextGen_.fetch_add(1, std::memory_order_acq_rel);
  return true;
}

bool Client::takePendingText(std::string& out) {
  std::lock_guard<std::mutex> lock(pendingTextMutex_);
  if (pendingText_.empty()) return false;
  out = std::move(pendingText_);
  pendingText_.clear();
  return true;
}

void Client::clearPendingText() {
  std::lock_guard<std::mutex> lock(pendingTextMutex_);
  pendingText_.clear();
}

Snapshot Client::snapshot() const {
  std::lock_guard<std::mutex> lock(snapshotMutex_);
  return snapshot_;
}

void Client::workerEntry(void* self) {
  auto* client = static_cast<Client*>(self);
  client->workerMain();
  if (client->workerStackPsram_) vTaskDeleteWithCaps(nullptr); else vTaskDelete(nullptr);
}

void Client::workerMain() {
  Impl& im = *impl_;
  // Modem sleep adds seconds to TLS handshakes and stalls audio packets;
  // hold it off while this page owns the connection (restored on exit).
  WifiPowerSaveGuard psGuard;
  // Pre-start the full-duplex session BEFORE any OTA/TLS
  // allocation: this is the music-like moment (both claims + UART
  // mode setup + DMA + both channel enables + playback task stack).
  // Failure here is logged with codes and retried at
  // connect/listen/TTS with a full teardown/rebuild, not fatal.
  // Defensive reset first: the audio objects are static, so any
  // claim a previous session failed to release is cleared here
  // instead of being inherited (ensureAudioSession also tears
  // down before claiming; this covers a stuck-task residual).
  im.ringAbort.store(true, std::memory_order_release);
  im.teardownAudioSession("worker-start-reset");
  im.ringAbort.store(false, std::memory_order_release);
  logHeap("worker-start");
  if (!im.ensureAudioSession(*this, "prestart"))
    LOG_ERR("XZ", "audio session prestart failed: %s (retry at connect/TTS)", im.lastSpeakerError.c_str());
  uint32_t textGenTried = pendingTextGen_.load(std::memory_order_acquire);
  while (!shutdown_.load(std::memory_order_acquire)) {
    reconnect_.store(false, std::memory_order_release);
    if (im.connectFlow(*this)) {
      im.sessionLoop(*this);
      im.abortUtterance("session-end");
      im.closeSocket();
    }
    if (shutdown_.load(std::memory_order_acquire)) break;
    if (reconnect_.load(std::memory_order_acquire)) continue;
    // Error / NoWifi: wait for push-to-talk, an explicit reconnect, or
    // queued typed text. The talk key must be released first so a held
    // key does not spin reconnect attempts; the press that follows
    // starts a fresh flow and, if it connects, the still-held key
    // begins listening. Queued text gets one reconnect attempt per
    // submission (generation check), then waits like everything else;
    // it is sent by sessionLoop once connected.
    bool talkWasHeld = talkHeld_.load(std::memory_order_acquire);
    while (!shutdown_.load(std::memory_order_acquire) && !reconnect_.load(std::memory_order_acquire)) {
      const bool held = talkHeld_.load(std::memory_order_acquire);
      if (!held) talkWasHeld = false;
      if (held && !talkWasHeld) break;
      const uint32_t gen = pendingTextGen_.load(std::memory_order_acquire);
      if (gen != textGenTried && hasPendingText()) {
        textGenTried = gen;
        break;
      }
      delay(20);
    }
  }
  im.cleanupAudio();
  im.closeSocket();
  im.setPhase(*this, Phase::Idle);
  taskRunning_.store(false, std::memory_order_release);
}

}  // namespace sam::xiaozhi
#endif  // SAMOS_PRODUCT
