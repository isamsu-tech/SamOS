#ifdef SAMOS_PRODUCT
#include "SamRadio.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>
#include <SecureHttpClient.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include "SamAudio.h"
#include "WifiCredentialStore.h"
#include "third_party/minimp3/minimp3.h"

extern "C" {
#include "third_party/helix-aac/aacdec.h"
}

namespace sam {
namespace {

constexpr uint32_t kOutRate = 16000;
constexpr const char* kStationPath = "/samos/radio.tsv";
constexpr size_t kMaxStations = 64;
// PCM ring: 6 s of 16 kHz mono int16 in PSRAM. The worker decodes
// ahead into it; the speaker task drains at exactly real time, so
// 6 s absorbs HLS segment fetch + TLS jitter without hiding a dead
// stream for long.
constexpr size_t kRingSamples = kOutRate * 6;
// Compressed input staging (ADTS frames are < 2 KB; HLS segments
// arrive in HTTP chunks and are demuxed before landing here).
constexpr size_t kInCap = 32 * 1024;
constexpr int kMaxReconnects = 3;
// Decode buffer sizes, from the decoders' own maxima (v3.40):
//  * pcm: Helix AAC core frame is AAC_MAX_NSAMPS (1024) samples per
//    channel; SBR doubles the rate (2048/ch) and stereo interleaves
//    two channels, so outputSamps reaches 4096 -- measured on the
//    中廣音樂/新聞 HE-AAC streams (host decode of captured bytes:
//    outputSamps=4096, 2 ch, 44100 Hz). The old AAC_MAX_NSAMPS*2
//    (2048) allocation overflowed by 4 KB on every such frame.
//    MP3 needs at most MINIMP3_MAX_SAMPLES_PER_FRAME (2304).
//  * mono: frames per decode after downmix -- AAC SBR 2048 frames
//    (mono or stereo), MP3 1152; AAC_MAX_NSAMPS*2 = 2048 covers both.
//  * out: resampled mono. Worst upsample is MP3 1152 frames at
//    8 kHz -> 2304 at 16 kHz (AAC: 1024 at 8 kHz -> 2048, or 2048
//    SBR frames at >=16 kHz -> <=2048), so 4096 holds every case.
constexpr size_t kPcmSamples = AAC_MAX_NSAMPS * 4;
constexpr size_t kMonoSamples = AAC_MAX_NSAMPS * 2;
constexpr size_t kOutSamples = AAC_MAX_NSAMPS * 4;
static_assert(kPcmSamples >= static_cast<size_t>(MINIMP3_MAX_SAMPLES_PER_FRAME), "pcm holds MP3 frame");
static_assert(kMonoSamples >= 1152, "mono holds MP3 frame");
// minimp3 scratch size, same value SamAudio compiles the decoder
// with (checked inside minimp3.h against mp3dec_scratch_t).
constexpr size_t kMp3ScratchBytes = 24576;

enum class AudioCodec : uint8_t { Unknown, Aac, Mp3 };
// How one HLS segment (or a direct stream body) is framed.
enum class FeedMode : uint8_t { Adts, Mp3, Ts, Auto };

const RadioStation kDefaults[] = {
    {"中廣音樂網FM96.3", "https://n03.rcs.revma.com/ndk05tyy2tzuv"},
    {"飛碟電台", "https://n10.rcs.revma.com/em90w4aeewzuv"},
    {"好事989", "http://202.39.43.67:1935/live/RA000013/chunklist.m3u8"},
    {"POP Radio", "http://202.39.43.67:1935/live/RA000080/chunklist.m3u8"},
    {"ICRT", "https://n27a-eu.rcs.revma.com/nkdfurztxp3vv"},
    {"中廣新聞網", "https://n03.rcs.revma.com/78fm9wyy2tzuv"},
    {"警廣", "https://stream.pbs.gov.tw/live/PBS/playlist.m3u8"},
};

std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

bool endsWithNoCase(const std::string& s, const char* suffix) {
  const size_t n = s.size(), m = strlen(suffix);
  if (n < m) return false;
  for (size_t i = 0; i < m; ++i) {
    if (std::tolower(static_cast<unsigned char>(s[n - m + i])) != suffix[i]) return false;
  }
  return true;
}

bool isHlsUrl(const std::string& url) {
  const size_t q = url.find('?');
  return endsWithNoCase(q == std::string::npos ? url : url.substr(0, q), ".m3u8");
}

// Resolve a possibly-relative playlist/segment reference.
std::string resolveUrl(const std::string& base, const std::string& ref) {
  if (ref.rfind("http://", 0) == 0 || ref.rfind("https://", 0) == 0) return ref;
  const size_t schemeEnd = base.find("://");
  if (schemeEnd == std::string::npos) return ref;
  const size_t hostEnd = base.find('/', schemeEnd + 3);
  if (!ref.empty() && ref[0] == '/') {
    return base.substr(0, hostEnd == std::string::npos ? base.size() : hostEnd) + ref;
  }
  const size_t slash = base.find_last_of('/');
  if (slash == std::string::npos || slash < schemeEnd + 3) return base + "/" + ref;
  return base.substr(0, slash + 1) + ref;
}

// Linear resampler to 16 kHz (same trade-off as SamAudio's: no
// anti-alias filter, documented capacity choice on this path).
struct Resampler {
  uint32_t inRate = kOutRate;
  uint32_t phaseQ16 = 0;
  int16_t prev = 0;
  bool started = false;
  void init(uint32_t rate) {
    inRate = rate ? rate : kOutRate;
    phaseQ16 = 0;
    prev = 0;
    started = false;
  }
  size_t process(const int16_t* in, size_t inCount, int16_t* out, size_t outCap) {
    if (!in || !out || inCount == 0 || outCap == 0) return 0;
    if (inRate == kOutRate) {
      const size_t n = std::min(inCount, outCap);
      memcpy(out, in, n * sizeof(int16_t));
      prev = in[inCount - 1];
      started = true;
      phaseQ16 = 65536;
      return n;
    }
    const uint32_t stepQ16 = static_cast<uint32_t>((static_cast<uint64_t>(inRate) << 16) / kOutRate);
    size_t idx = 0;
    if (!started) {
      prev = in[0];
      started = true;
      phaseQ16 = 0;
      idx = 1;
    }
    size_t written = 0;
    while (written < outCap) {
      if (phaseQ16 >= 65536) {
        if (idx >= inCount) break;
        prev = in[idx++];
        phaseQ16 -= 65536;
        continue;
      }
      if (phaseQ16 == 0) {
        out[written++] = prev;
        phaseQ16 += stepQ16;
        continue;
      }
      if (idx >= inCount) break;
      const int32_t next = in[idx];
      out[written++] = static_cast<int16_t>(prev + ((next - prev) * static_cast<int32_t>(phaseQ16) >> 16));
      phaseQ16 += stepQ16;
    }
    if (idx < inCount) {
      prev = in[inCount - 1];
      phaseQ16 = 65536;
    }
    return written;
  }
};

struct Engine {
  // Ring (PSRAM, allocated on first start and kept).
  int16_t* ring = nullptr;
  std::atomic<uint64_t> ringWrite{0};  // total samples produced
  std::atomic<uint64_t> ringRead{0};   // total samples consumed (incl. silence)
  std::atomic<uint64_t> played{0};     // real samples handed to speaker

  TaskHandle_t task = nullptr;
  std::atomic<bool> stopReq{false};
  std::atomic<bool> taskDone{true};
  // v3.43: each start is a generation. A worker that outlives stop()'s
  // bounded wait (wedged TLS, 15 s timeout) must not write state, ring
  // or decoder state for a newer station, and start() refuses while
  // the old worker is alive instead of sharing this Engine with it.
  std::atomic<uint32_t> generation{0};
  bool stackPsram = false;  // worker stack came from PSRAM (delete WithCaps)
  std::string name;
  std::string url;

  // Worker-only decode state.
  HAACDecoder decoder = nullptr;
  mp3dec_t* mp3Dec = nullptr;     // PSRAM, re-init per station
  uint8_t* mp3Scratch = nullptr;  // PSRAM, registered with SamAudio
  uint8_t* inBuf = nullptr;
  size_t inLen = 0;
  int16_t* pcm = nullptr;    // kPcmSamples (4096, see sizing note)
  int16_t* mono = nullptr;   // kMonoSamples (2048)
  int16_t* out = nullptr;    // kOutSamples (4096), resampled
  Resampler resampler;
  uint32_t decRate = 0;
  uint64_t framesDecoded = 0;
  int aacErrStreak = 0;  // consecutive AAC decode errors (flush at 10)
  AudioCodec codec = AudioCodec::Unknown;
  // TS demux state (v3.40): PAT -> PMT pid -> audio pid + codec.
  // Only the audio PID's PES payload reaches a decoder; PAT/PMT,
  // ID3/metadata, video and null packets are dropped, where before
  // every continuation payload was fed to the ADTS sync search.
  int pmtPid = -1;
  int audioPid = -1;
  uint8_t audioStreamType = 0;
  // TS demux carry (partial 188-byte packet across HTTP chunks).
  uint8_t tsCarry[188];
  size_t tsCarryLen = 0;

  bool ensureBuffers() {
    if (ring && inBuf && pcm && mono && out && mp3Dec && mp3Scratch) return true;
    // All-or-nothing (v3.43): allocate into locals and only publish on
    // complete success. The old code kept partial allocations and
    // early-returned on `ring` alone, so a retry after a partial OOM
    // dereferenced the null members.
    auto alloc = [](size_t bytes) {
      return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    };
    int16_t* newRing = static_cast<int16_t*>(alloc(kRingSamples * sizeof(int16_t)));
    uint8_t* newIn = static_cast<uint8_t*>(alloc(kInCap));
    int16_t* newPcm = static_cast<int16_t*>(alloc(kPcmSamples * sizeof(int16_t)));
    int16_t* newMono = static_cast<int16_t*>(alloc(kMonoSamples * sizeof(int16_t)));
    int16_t* newOut = static_cast<int16_t*>(alloc(kOutSamples * sizeof(int16_t)));
    mp3dec_t* newMp3 = static_cast<mp3dec_t*>(alloc(sizeof(mp3dec_t)));
    uint8_t* newScratch = static_cast<uint8_t*>(alloc(kMp3ScratchBytes));
    if (!newRing || !newIn || !newPcm || !newMono || !newOut || !newMp3 || !newScratch) {
      heap_caps_free(newRing);
      heap_caps_free(newIn);
      heap_caps_free(newPcm);
      heap_caps_free(newMono);
      heap_caps_free(newOut);
      heap_caps_free(newMp3);
      heap_caps_free(newScratch);
      LOG_ERR("RADIO", "buffer OOM (all-or-nothing, nothing kept)");
      return false;
    }
    // Publish, freeing any stale partial set first.
    heap_caps_free(ring);
    heap_caps_free(inBuf);
    heap_caps_free(pcm);
    heap_caps_free(mono);
    heap_caps_free(out);
    heap_caps_free(mp3Dec);
    heap_caps_free(mp3Scratch);
    ring = newRing;
    inBuf = newIn;
    pcm = newPcm;
    mono = newMono;
    out = newOut;
    mp3Dec = newMp3;
    mp3Scratch = newScratch;
    return true;
  }

  // Drop every piece of stream state before a reconnect / new station
  // (v3.43): staged bytes from the dead connection, TS demux claims,
  // and decoder history (SBR/IMDCT overlap) must not leak into the
  // next stream, where a mid-frame splice fed the decoder garbage.
  void resetStreamState() {
    inLen = 0;
    tsCarryLen = 0;
    decRate = 0;
    codec = AudioCodec::Unknown;
    pmtPid = -1;
    audioPid = -1;
    audioStreamType = 0;
    aacErrStreak = 0;
    if (decoder) AACFlushCodec(decoder);
    if (mp3Dec) mp3dec_init(mp3Dec);
  }

  // Switch the staged elementary stream to codec c: drop staged
  // bytes (they belong to the old codec) and reset its decoder.
  void setCodec(AudioCodec c) {
    if (codec == c) return;
    codec = c;
    inLen = 0;
    decRate = 0;
    if (c == AudioCodec::Mp3 && mp3Dec) mp3dec_init(mp3Dec);
    if (c == AudioCodec::Aac && decoder) AACFlushCodec(decoder);
    LOG_INF("RADIO", "codec %s", c == AudioCodec::Mp3 ? "MP3" : c == AudioCodec::Aac ? "AAC" : "?");
  }

  size_t ringAvail() const {
    const uint64_t w = ringWrite.load(std::memory_order_acquire);
    const uint64_t r = ringRead.load(std::memory_order_acquire);
    return w > r ? static_cast<size_t>(std::min<uint64_t>(w - r, kRingSamples)) : 0;
  }

  // Worker: push samples, waiting (bounded by stop) when full.
  bool ringPush(const int16_t* samples, size_t count) {
    size_t done = 0;
    while (done < count) {
      if (stopReq.load(std::memory_order_acquire)) return false;
      const uint64_t w = ringWrite.load(std::memory_order_relaxed);
      const uint64_t r = ringRead.load(std::memory_order_acquire);
      const size_t used = static_cast<size_t>(std::min<uint64_t>(w - r, kRingSamples));
      const size_t space = kRingSamples - used;
      if (space == 0) {
        vTaskDelay(pdMS_TO_TICKS(20));
        continue;
      }
      const size_t take = std::min(space, count - done);
      const size_t at = static_cast<size_t>(w % kRingSamples);
      const size_t first = std::min(take, kRingSamples - at);
      memcpy(ring + at, samples + done, first * sizeof(int16_t));
      if (take > first) memcpy(ring, samples + done + first, (take - first) * sizeof(int16_t));
      ringWrite.store(w + take, std::memory_order_release);
      done += take;
    }
    return true;
  }

  // Decode every complete ADTS frame currently staged.
  bool decodeStagedAac() {
    for (;;) {
      if (stopReq.load(std::memory_order_acquire)) return false;
      // Skip an ID3v2 tag explicitly (HLS .aac segments carry one
      // with the transport-stream timestamp, e.g. 警廣): the sync
      // search below would also skip it, but tag payload bytes can
      // contain a false 0xFFF sync.
      if (inLen >= 10 && memcmp(inBuf, "ID3", 3) == 0) {
        const size_t tagLen = 10 + ((static_cast<size_t>(inBuf[6] & 0x7F) << 21) |
                                    (static_cast<size_t>(inBuf[7] & 0x7F) << 14) |
                                    (static_cast<size_t>(inBuf[8] & 0x7F) << 7) | (inBuf[9] & 0x7F));
        if (inLen < tagLen && tagLen <= kInCap) return true;  // wait for the whole tag
        const size_t drop = std::min(tagLen, inLen);
        memmove(inBuf, inBuf + drop, inLen - drop);
        inLen -= drop;
        continue;
      }
      // Find ADTS sync (0xFFF, layer bits 00).
      size_t sync = 0;
      while (sync + 1 < inLen &&
             !(inBuf[sync] == 0xFF && (inBuf[sync + 1] & 0xF6) == 0xF0)) {
        ++sync;
      }
      if (sync > 0) {
        memmove(inBuf, inBuf + sync, inLen - sync);
        inLen -= sync;
      }
      if (inLen < 7) return true;  // need a header
      // ADTS header validation (v3.43) before trusting frameLen: the
      // old sync+length check let false syncs inside payload/ID3 data
      // hand the decoder arbitrary slices. Profile must be AAC LC
      // (the only profile Helix decodes), sample-rate index in table,
      // channel config mono/stereo (0 = PCE-defined and >2 are not
      // radio streams this path can downmix), frame longer than its
      // header (7 bytes, 9 with CRC).
      const int profile = (inBuf[2] >> 6) & 0x03;
      const int sampRateIdx = (inBuf[2] >> 2) & 0x0F;
      const int channelConfig = ((inBuf[2] & 0x01) << 2) | (inBuf[3] >> 6);
      const size_t headerLen = (inBuf[1] & 0x01) ? 7 : 9;  // protection_absent
      const size_t frameLen = (static_cast<size_t>(inBuf[3] & 0x03) << 11) |
                              (static_cast<size_t>(inBuf[4]) << 3) | (inBuf[5] >> 5);
      if (profile != 1 || sampRateIdx >= 12 || (channelConfig != 1 && channelConfig != 2) ||
          frameLen < headerLen + 4 || frameLen > kInCap) {
        // False sync: drop one byte and resync.
        memmove(inBuf, inBuf + 1, --inLen);
        continue;
      }
      // Require the following frame's sync (or an ID3 tag at an HLS
      // segment boundary) to be visible before decoding: a header
      // that does not land exactly on the next sync was a false sync.
      // One frame of latency; the tail frame of a dead stream is
      // dropped with the stream, which is inaudible.
      if (inLen < frameLen + 2) return true;  // wait for frame + next sync
      const uint8_t* next = inBuf + frameLen;
      const bool nextSync = next[0] == 0xFF && (next[1] & 0xF6) == 0xF0;
      const bool nextId3 = inLen >= frameLen + 3 && memcmp(next, "ID3", 3) == 0;
      if (inLen == frameLen + 2 && next[0] == 'I' && next[1] == 'D') return true;  // ID3 tag arriving
      if (!nextSync && !nextId3) {
        memmove(inBuf, inBuf + 1, --inLen);
        continue;
      }
      unsigned char* inPtr = inBuf;
      int bytesLeft = static_cast<int>(frameLen);
      const int err = AACDecode(decoder, &inPtr, &bytesLeft, pcm);
      const size_t consumed = frameLen - static_cast<size_t>(std::max(bytesLeft, 0));
      memmove(inBuf, inBuf + frameLen, inLen - frameLen);
      inLen -= frameLen;
      if (err != ERR_AAC_NONE || consumed == 0) {
        if (err != ERR_AAC_NONE) LOG_DBG("RADIO", "AAC decode err %d", err);
        // A run of errors means decoder history (SBR/IMDCT) no longer
        // matches the stream; flush instead of decoding garbage on.
        if (++aacErrStreak >= 10) {
          aacErrStreak = 0;
          if (decoder) AACFlushCodec(decoder);
          LOG_ERR("RADIO", "AAC error streak, codec flushed");
        }
        continue;
      }
      aacErrStreak = 0;
      AACFrameInfo info{};
      AACGetLastFrameInfo(decoder, &info);
      // Upper-bound guard before the downmix touches pcm/mono:
      // outputSamps can never exceed kPcmSamples from this decoder
      // (1024 core x2 SBR x2 ch), and frames never kMonoSamples;
      // anything else is corrupt state, drop the frame.
      if (info.outputSamps <= 0 || static_cast<size_t>(info.outputSamps) > kPcmSamples ||
          info.nChans < 1 || info.nChans > 2 || info.sampRateOut <= 0 ||
          static_cast<size_t>(info.outputSamps) / static_cast<size_t>(info.nChans) > kMonoSamples) {
        LOG_ERR("RADIO", "AAC implausible frame samps=%d ch=%d rate=%d", info.outputSamps, info.nChans,
                info.sampRateOut);
        continue;
      }
      const size_t frames = static_cast<size_t>(info.outputSamps) / static_cast<size_t>(info.nChans);
      for (size_t i = 0; i < frames; ++i) {
        mono[i] = info.nChans == 2
                      ? static_cast<int16_t>((static_cast<int32_t>(pcm[i * 2]) + pcm[i * 2 + 1]) / 2)
                      : pcm[i];
      }
      if (static_cast<uint32_t>(info.sampRateOut) != decRate) {
        decRate = static_cast<uint32_t>(info.sampRateOut);
        resampler.init(decRate);
        LOG_INF("RADIO", "AAC %d Hz %d ch %d kbps", info.sampRateOut, info.nChans, info.bitRate / 1000);
      }
      const size_t outCount = resampler.process(mono, frames, out, kOutSamples);
      ++framesDecoded;
      if (outCount > 0 && !ringPush(out, outCount)) return false;
    }
  }

  // Decode every complete MP3 (Layer I/II/III) frame staged, via
  // the same minimp3 the local music path uses (implementation in
  // SamAudio.cpp; scratch is this worker's own, registered there).
  bool decodeStagedMp3() {
    for (;;) {
      if (stopReq.load(std::memory_order_acquire)) return false;
      if (inLen < 4) return true;  // need a frame header
      mp3dec_frame_info_t info{};
      const int samples =
          mp3dec_decode_frame(mp3Dec, inBuf, static_cast<int>(inLen), pcm, &info);
      if (info.frame_bytes <= 0) {
        // No sync yet. A partial frame/ID3 tag at the staging tail
        // also reports 0, so only drop a byte once enough is staged
        // that a real frame would have synced (max frame ~1.5 KB).
        if (inLen < 4096) return true;
        memmove(inBuf, inBuf + 1, --inLen);
        continue;
      }
      if (static_cast<size_t>(info.frame_bytes) > inLen) return true;  // partial frame: wait
      memmove(inBuf, inBuf + info.frame_bytes, inLen - static_cast<size_t>(info.frame_bytes));
      inLen -= static_cast<size_t>(info.frame_bytes);
      if (samples <= 0) continue;  // skipped junk / ID3 / Xing frame
      // Same plausibility bounds as SamAudio's MP3 path.
      if (samples > 1152 || (info.channels != 1 && info.channels != 2) || info.hz < 8000 ||
          info.hz > 48000) {
        LOG_ERR("RADIO", "MP3 implausible frame samples=%d ch=%d hz=%d", samples, info.channels,
                info.hz);
        continue;
      }
      const size_t frames = static_cast<size_t>(samples);
      for (size_t i = 0; i < frames; ++i) {
        mono[i] = info.channels == 2
                      ? static_cast<int16_t>((static_cast<int32_t>(pcm[i * 2]) + pcm[i * 2 + 1]) / 2)
                      : pcm[i];
      }
      if (static_cast<uint32_t>(info.hz) != decRate) {
        decRate = static_cast<uint32_t>(info.hz);
        resampler.init(decRate);
        LOG_INF("RADIO", "MP3 %d Hz %d ch %d kbps layer %d", info.hz, info.channels,
                info.bitrate_kbps, info.layer);
      }
      const size_t outCount = resampler.process(mono, frames, out, kOutSamples);
      ++framesDecoded;
      if (outCount > 0 && !ringPush(out, outCount)) return false;
    }
  }

  bool decodeStaged() {
    return codec == AudioCodec::Mp3 ? decodeStagedMp3() : decodeStagedAac();
  }

  // Feed compressed bytes (ADTS or MP3, per codec) into staging.
  bool feedElementary(const uint8_t* data, size_t len) {
    size_t done = 0;
    while (done < len) {
      const size_t space = kInCap - inLen;
      if (space == 0) {
        // Staging full but no complete frame decoded: drop half.
        memmove(inBuf, inBuf + kInCap / 2, inLen - kInCap / 2);
        inLen -= kInCap / 2;
        continue;
      }
      const size_t take = std::min(space, len - done);
      memcpy(inBuf + inLen, data + done, take);
      inLen += take;
      done += take;
      if (!decodeStaged()) return false;
    }
    return true;
  }

  // PAT (PID 0): first program's PMT pid.
  void parsePat(const uint8_t* payload, size_t len, bool payloadStart) {
    size_t off = 0;
    if (payloadStart) {
      if (len < 1) return;
      off = 1 + payload[0];  // pointer_field
    }
    if (off + 8 > len || payload[off] != 0x00) return;  // table_id
    const size_t sectionLen = ((payload[off + 1] & 0x0F) << 8) | payload[off + 2];
    size_t end = std::min(len, off + 3 + sectionLen);
    if (end >= 4) end -= 4;  // CRC32
    for (size_t p = off + 8; p + 4 <= end; p += 4) {
      const int program = (payload[p] << 8) | payload[p + 1];
      const int pid = ((payload[p + 2] & 0x1F) << 8) | payload[p + 3];
      if (program != 0) {
        pmtPid = pid;
        return;
      }
    }
  }

  // PMT: first audio elementary stream wins. Stream types:
  // 0x0F AAC (ADTS), 0x11 AAC (LATM -- not decodable here, still
  // claimed so its payload is not fed to the wrong decoder),
  // 0x03/0x04 MPEG audio (Layer I/II/III). Private (0x06, ID3 /
  // AC-3) and video types are never claimed.
  void parsePmt(const uint8_t* payload, size_t len, bool payloadStart) {
    size_t off = 0;
    if (payloadStart) {
      if (len < 1) return;
      off = 1 + payload[0];
    }
    if (off + 12 > len || payload[off] != 0x02) return;
    const size_t sectionLen = ((payload[off + 1] & 0x0F) << 8) | payload[off + 2];
    size_t end = std::min(len, off + 3 + sectionLen);
    if (end >= 4) end -= 4;
    const size_t progInfoLen = ((payload[off + 10] & 0x0F) << 8) | payload[off + 11];
    size_t p = off + 12 + progInfoLen;
    while (p + 5 <= end) {
      const uint8_t type = payload[p];
      const int pid = ((payload[p + 1] & 0x1F) << 8) | payload[p + 2];
      const size_t esInfoLen = ((payload[p + 3] & 0x0F) << 8) | payload[p + 4];
      const AudioCodec c = (type == 0x0F || type == 0x11)   ? AudioCodec::Aac
                           : (type == 0x03 || type == 0x04) ? AudioCodec::Mp3
                                                            : AudioCodec::Unknown;
      if (c != AudioCodec::Unknown) {
        if (pid != audioPid || type != audioStreamType) {
          LOG_INF("RADIO", "TS audio pid %d stream_type 0x%02x", pid, type);
        }
        audioPid = pid;
        audioStreamType = type;
        setCodec(c);
        return;
      }
      p += 5 + esInfoLen;
    }
  }

  // Feed one MPEG-TS packet: PAT/PMT are parsed, only the audio
  // PID's PES payload reaches the decoder for its PMT stream type.
  // Before any PMT is seen, an audio PES start (stream_id
  // 0xC0-0xDF) is adopted by sniffing its first sync -- ADTS layer
  // bits 00 vs MPEG-audio layer bits != 00 -- so a muxer whose PMT
  // we cannot parse still plays; a later PMT overrides the guess.
  bool feedTsPacket(const uint8_t* pkt) {
    if (pkt[0] != 0x47) return true;
    if (pkt[1] & 0x80) return true;  // transport_error_indicator
    const bool payloadStart = (pkt[1] & 0x40) != 0;
    const int pid = ((pkt[1] & 0x1F) << 8) | pkt[2];
    const uint8_t afc = (pkt[3] >> 4) & 0x03;
    size_t off = 4;
    if (afc == 0 || afc == 2) return true;  // no payload
    if (afc == 3) off += 1 + pkt[4];        // adaptation field
    if (off >= 188) return true;
    const uint8_t* payload = pkt + off;
    size_t payloadLen = 188 - off;
    if (pid == 0) {
      parsePat(payload, payloadLen, payloadStart);
      return true;
    }
    if (pid == pmtPid) {
      parsePmt(payload, payloadLen, payloadStart);
      return true;
    }
    if (pid == 0x1FFF) return true;  // null packet
    const bool isAudioPid = pid == audioPid;
    if (!isAudioPid && audioPid >= 0) return true;  // known audio pid: drop the rest
    if (payloadStart) {
      // PES header: 00 00 01 <id> <len16> ... header_data_len at +8.
      if (payloadLen < 9 || payload[0] != 0 || payload[1] != 0 || payload[2] != 1) return true;
      const uint8_t streamId = payload[3];
      const bool audioPes = streamId >= 0xC0 && streamId <= 0xDF;
      // On the PMT-claimed pid also accept private-stream-1 (0xBD,
      // some muxers wrap AAC there); unclaimed pids need an audio id.
      if (!audioPes && !(isAudioPid && streamId == 0xBD)) return true;
      const size_t pesHeader = 9 + payload[8];
      if (pesHeader >= payloadLen) return true;
      payload += pesHeader;
      payloadLen -= pesHeader;
      if (!isAudioPid) {
        // Adopt by sniffing the first elementary sync.
        AudioCodec sniffed = AudioCodec::Unknown;
        for (size_t i = 0; i + 1 < payloadLen; ++i) {
          if (payload[i] != 0xFF || (payload[i + 1] & 0xE0) != 0xE0) continue;
          sniffed = (payload[i + 1] & 0x06) == 0 ? AudioCodec::Aac : AudioCodec::Mp3;
          break;
        }
        if (sniffed == AudioCodec::Unknown) return true;  // wait for a clearer packet
        audioPid = pid;
        LOG_INF("RADIO", "TS audio pid %d adopted by PES sniff", pid);
        setCodec(sniffed);
      }
    } else if (!isAudioPid) {
      return true;  // continuation of an unclaimed pid
    }
    return feedElementary(payload, payloadLen);
  }

  bool feedTs(const uint8_t* data, size_t len) {
    size_t done = 0;
    if (tsCarryLen > 0) {
      const size_t take = std::min(len, 188 - tsCarryLen);
      memcpy(tsCarry + tsCarryLen, data, take);
      tsCarryLen += take;
      done += take;
      if (tsCarryLen == 188) {
        tsCarryLen = 0;
        if (!feedTsPacket(tsCarry)) return false;
      }
    }
    while (done + 188 <= len) {
      // Resync if the packet boundary was lost.
      if (data[done] != 0x47) {
        ++done;
        continue;
      }
      if (!feedTsPacket(data + done)) return false;
      done += 188;
    }
    if (done < len) {
      memcpy(tsCarry, data + done, len - done);
      tsCarryLen = len - done;
    }
    return true;
  }
};

Engine& engine() {
  static Engine e;
  return e;
}

bool wifiConnected() {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

// Join the last saved network when WiFi is down (radio play press
// is the user action that authorizes this; no background joining).
bool ensureWifi(Engine& e) {
  if (wifiConnected()) return true;
  WIFI_STORE.ensureLoaded();
  const std::string ssid = WIFI_STORE.getLastConnectedSsid();
  if (ssid.empty()) return false;
  const auto cred = WIFI_STORE.findCredential(ssid);
  if (!cred) return false;
  WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  if (cred->hasApInfo()) {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str(), cred->channel, cred->bssid.data());
  } else if (cred->password.empty()) {
    WiFi.begin(cred->ssid.c_str());
  } else {
    WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  }
  LOG_INF("RADIO", "joining saved WiFi %s", ssid.c_str());
  for (int i = 0; i < 200 && !wifiConnected(); ++i) {
    if (e.stopReq.load(std::memory_order_acquire)) return false;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  return wifiConnected();
}

// One HTTP GET streaming into sink; returns HTTP status or <0.
// FeedMode::Auto sniffs the first chunk (TS sync 0x47, MPEG-audio
// sync layer bits, ID3/ADTS otherwise) for segment URLs whose
// extension does not say, and for direct streams.
int httpGetStream(const std::string& url, Engine& e, FeedMode mode, std::string* bodyOut) {
  freeink::SecureHttpClient http;
  http.setInsecure();  // same TLS posture as sync/download clients
  http.setTimeout(15000);
  http.setUserAgent("SamOS Radio");
  http.setFollowRedirects(5);
  http.setAllowRedirectDowngrade(true);  // radio CDNs redirect https->http
  if (!http.begin(url)) return -1;
  bool sinkOk = true;
  const int status = http.sendRequest(
      "GET", nullptr, 0,
      [&e, mode, bodyOut, &sinkOk](const uint8_t* data, size_t len) mutable {
        if (bodyOut) {
          if (bodyOut->size() + len > 128 * 1024) return false;
          bodyOut->append(reinterpret_cast<const char*>(data), len);
          return true;
        }
        if (mode == FeedMode::Auto && len > 0) {
          if (data[0] == 0x47) {
            mode = FeedMode::Ts;
          } else if (len >= 2 && data[0] == 0xFF && (data[1] & 0xE0) == 0xE0 &&
                     (data[1] & 0x06) != 0) {
            mode = FeedMode::Mp3;
          } else {
            mode = FeedMode::Adts;  // ADTS sync, or ID3 before ADTS
          }
          LOG_INF("RADIO", "stream sniffed mode %d", static_cast<int>(mode));
        }
        if (mode == FeedMode::Ts) {
          sinkOk = e.feedTs(data, len);
        } else {
          e.setCodec(mode == FeedMode::Mp3 ? AudioCodec::Mp3 : AudioCodec::Aac);
          sinkOk = e.feedElementary(data, len);
        }
        return sinkOk;
      },
      [&e] { return e.stopReq.load(std::memory_order_acquire); });
  http.end();
  return sinkOk ? status : -2;
}

FeedMode segmentMode(const std::string& uri) {
  const size_t q = uri.find('?');
  const std::string path = q == std::string::npos ? uri : uri.substr(0, q);
  if (endsWithNoCase(path, ".aac") || endsWithNoCase(path, ".adts")) return FeedMode::Adts;
  if (endsWithNoCase(path, ".mp3")) return FeedMode::Mp3;
  if (endsWithNoCase(path, ".ts") || endsWithNoCase(path, ".m2ts") || endsWithNoCase(path, ".mts")) {
    return FeedMode::Ts;
  }
  return FeedMode::Auto;
}

struct HlsSegment {
  int64_t sequence = -1;
  std::string uri;
};

// Parse a media playlist; returns segments and target duration.
bool parseMediaPlaylist(const std::string& text, const std::string& baseUrl,
                        std::vector<HlsSegment>& segments, int& targetDurSec) {
  segments.clear();
  targetDurSec = 6;
  int64_t sequence = 0;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    const std::string line = trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (line.rfind("#EXT-X-TARGETDURATION:", 0) == 0) {
      targetDurSec = std::max(1, atoi(line.c_str() + 22));
    } else if (line.rfind("#EXT-X-MEDIA-SEQUENCE:", 0) == 0) {
      sequence = atoll(line.c_str() + 22);
    } else if (!line.empty() && line[0] != '#') {
      segments.push_back({sequence++, resolveUrl(baseUrl, line)});
    }
  }
  return !segments.empty();
}

bool runHls(Engine& e, const std::string& playlistUrl) {
  auto& radio = SamRadio::instance();
  std::string mediaUrl = playlistUrl;
  // Master playlist: pick the first variant. Bounded retries; the
  // HTTP status lands in the error text so a photo of the music
  // page separates a dead station URL (404) from a decode failure.
  {
    std::string body;
    int status = 0;
    for (int attempt = 0;; ++attempt) {
      body.clear();
      status = httpGetStream(mediaUrl, e, FeedMode::Adts, &body);
      if (status == 200 || e.stopReq.load(std::memory_order_acquire)) break;
      if (attempt >= kMaxReconnects) {
        char err[48];
        snprintf(err, sizeof(err), "電台連線失敗(%d)", status);
        radio.setError(err);
        return false;
      }
      vTaskDelay(pdMS_TO_TICKS(2000));
    }
    if (e.stopReq.load(std::memory_order_acquire)) return true;
    if (body.find("#EXT-X-STREAM-INF") != std::string::npos) {
      size_t pos = 0;
      bool found = false;
      while (pos < body.size() && !found) {
        const size_t nl = body.find('\n', pos);
        const std::string line =
            trim(body.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? body.size() : nl + 1;
        if (!line.empty() && line[0] != '#') {
          mediaUrl = resolveUrl(playlistUrl, line);
          found = true;
        }
      }
      if (!found) return false;
    }
  }
  int64_t nextSequence = -1;  // first playlist: start near live edge
  int failures = 0;
  int badSegments = 0;  // consecutive segments with no decoded frame
  while (!e.stopReq.load(std::memory_order_acquire)) {
    std::string body;
    const int status = httpGetStream(mediaUrl, e, FeedMode::Adts, &body);
    std::vector<HlsSegment> segments;
    int targetDur = 6;
    if (status != 200 || !parseMediaPlaylist(body, mediaUrl, segments, targetDur)) {
      e.resetStreamState();  // reconnect must not splice staged bytes
      if (++failures > kMaxReconnects) {
        char err[48];
        snprintf(err, sizeof(err), "電台連線失敗(%d)", status);
        radio.setError(err);
        return false;
      }
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    failures = 0;
    if (nextSequence < 0) {
      // Start two segments back from the live edge for headroom.
      const size_t back = segments.size() > 2 ? segments.size() - 2 : 0;
      nextSequence = segments[back].sequence;
    }
    bool playedAny = false;
    for (const auto& seg : segments) {
      if (seg.sequence < nextSequence) continue;
      if (e.stopReq.load(std::memory_order_acquire)) return true;
      const uint64_t framesBefore = e.framesDecoded;
      const int segStatus = httpGetStream(seg.uri, e, segmentMode(seg.uri), nullptr);
      if (segStatus == -2) return true;  // stopped by user
      if (segStatus != 200) LOG_ERR("RADIO", "segment %lld -> %d", static_cast<long long>(seg.sequence),
                                    segStatus);
      nextSequence = seg.sequence + 1;
      playedAny = true;
      if (segStatus != 200) e.resetStreamState();  // no splice across a failed segment
      // Bounded truthfulness (v3.40): segments that keep failing,
      // or download fine but never decode a frame (unsupported
      // codec/container), end in Error instead of buffering
      // forever. One good segment resets the count.
      if (segStatus == 200 && e.framesDecoded > framesBefore) {
        badSegments = 0;
      } else if (++badSegments > kMaxReconnects) {
        if (segStatus != 200) {
          char err[48];
          snprintf(err, sizeof(err), "電台播放錯誤(%d)", segStatus);
          radio.setError(err);
        } else {
          radio.setError("電台格式不支援");
        }
        return false;
      }
    }
    if (!playedAny) {
      // Caught up with live edge: wait half a segment, then re-poll.
      for (int i = 0; i < targetDur * 5 && !e.stopReq.load(std::memory_order_acquire); ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
      }
    }
  }
  return true;
}

void workerMain(void* arg) {
  Engine& e = engine();
  auto& radio = SamRadio::instance();
  const uint32_t myGen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
  e.taskDone.store(false, std::memory_order_release);
  radio.setState(RadioState::Connecting);

  bool ok = false;
  if (!e.ensureBuffers()) {
    radio.setError("記憶體不足");
  } else if (!ensureWifi(e)) {
    radio.setError(e.stopReq.load() ? "" : "WiFi連線失敗");
  } else {
    e.decoder = AACInitDecoder();
    if (!e.decoder) {
      radio.setError("解碼器啟動失敗");
    } else {
      e.framesDecoded = 0;
      e.resetStreamState();
      // This task's own minimp3 scratch (see SamAudio.h).
      registerRadioMp3Scratch(e.mp3Scratch, xTaskGetCurrentTaskHandle());
      radio.setState(RadioState::Buffering);
      if (isHlsUrl(e.url)) {
        ok = runHls(e, e.url);
        if (!ok && radio.lastError().empty()) radio.setError("電台連線失敗");
      } else {
        int failures = 0;
        while (!e.stopReq.load(std::memory_order_acquire)) {
          e.resetStreamState();  // every (re)connect starts clean
          const uint64_t framesBefore = e.framesDecoded;
          const int status = httpGetStream(e.url, e, FeedMode::Auto, nullptr);
          if (e.stopReq.load(std::memory_order_acquire)) {
            ok = true;
            break;
          }
          if (status == 200 && e.framesDecoded > framesBefore) {
            failures = 0;  // a healthy run that dropped: reconnect
          } else if (++failures > kMaxReconnects) {
            char err[48];
            snprintf(err, sizeof(err), "電台連線失敗(%d)", status);
            radio.setError(err);
            break;
          }
          LOG_ERR("RADIO", "stream ended status %d, reconnect %d", status, failures);
          radio.setState(RadioState::Buffering);
          vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (e.stopReq.load(std::memory_order_acquire)) ok = true;
      }
      AACFreeDecoder(e.decoder);
      e.decoder = nullptr;
    }
  }

  (void)ok;
  LOG_INF("RADIO", "worker exit gen=%u stack highwater=%u bytes", static_cast<unsigned>(myGen),
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  // Only the current generation may publish state; a superseded
  // worker exits silently (start() refuses overlap, this is the belt
  // to that brace).
  if (e.generation.load(std::memory_order_acquire) == myGen) {
    if (e.stopReq.load(std::memory_order_acquire)) {
      radio.setState(RadioState::Idle);
    } else {
      radio.setState(RadioState::Error);
      LOG_ERR("RADIO", "station failed: %s", radio.lastError().c_str());
    }
  }
  e.taskDone.store(true, std::memory_order_release);
  // PSRAM stack must be freed WithCaps; plain vTaskDelete leaks /
  // corrupts the heap bookkeeping for caps-allocated stacks.
  if (e.stackPsram) {
    vTaskDeleteWithCaps(nullptr);
  } else {
    vTaskDelete(nullptr);
  }
}

}  // namespace

SamRadio& SamRadio::instance() {
  static SamRadio radio;
  return radio;
}

size_t SamRadio::loadStations(bool force) {
  if (loaded_ && !force) return stations_.size();
  loaded_ = true;
  stations_.clear();
  fromSd_ = false;
  HalFile file;
  {
    HalStorage::StorageLock lock;
    if (Storage.openFileForRead("RADIO", kStationPath, file)) {
      std::string text;
      char buf[512];
      int got;
      while ((got = file.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf))) > 0 &&
             text.size() < 64 * 1024) {
        text.append(buf, static_cast<size_t>(got));
      }
      file.close();
      size_t pos = 0;
      while (pos < text.size() && stations_.size() < kMaxStations) {
        const size_t nl = text.find('\n', pos);
        const std::string line =
            trim(text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.empty() || line[0] == '#') continue;
        const size_t tab = line.find('\t');
        const size_t sp = line.rfind(' ');
        const size_t sep = tab != std::string::npos ? tab : sp;
        if (sep == std::string::npos) continue;
        RadioStation st{trim(line.substr(0, sep)), trim(line.substr(sep + 1))};
        if (!st.name.empty() &&
            (st.url.rfind("http://", 0) == 0 || st.url.rfind("https://", 0) == 0)) {
          stations_.push_back(std::move(st));
        }
      }
      fromSd_ = !stations_.empty();
    }
  }
  if (stations_.empty()) {
    for (const auto& st : kDefaults) stations_.push_back(st);
  }
  LOG_INF("RADIO", "%u stations (%s)", static_cast<unsigned>(stations_.size()),
          fromSd_ ? "SD radio.tsv" : "built-in defaults");
  return stations_.size();
}

bool SamRadio::start(const std::string& name, const std::string& url) {
  stop();
  Engine& e = engine();
  // v3.43: never share the Engine (ring, staging, decoder, name/url)
  // with a previous worker that is still alive after stop()'s bounded
  // wait -- a wedged TLS handshake can hold it for the 15 s HTTP
  // timeout, and the old code then had two workers decoding into the
  // same buffers (use-after-free class crash on station switching).
  // Refuse truthfully; the user can tap again once it has exited.
  if (!e.taskDone.load(std::memory_order_acquire)) {
    lastError_ = "電台停止中，請稍後再播";
    state_.store(RadioState::Error, std::memory_order_release);
    LOG_ERR("RADIO", "start refused: previous worker still exiting");
    return false;
  }
  if (!e.ensureBuffers()) {
    lastError_ = "記憶體不足";
    state_.store(RadioState::Error, std::memory_order_release);
    return false;
  }
  name_ = name;
  url_ = url;
  lastError_.clear();
  e.name = name;
  e.url = url;
  e.ringWrite.store(0, std::memory_order_release);
  e.ringRead.store(0, std::memory_order_release);
  e.played.store(0, std::memory_order_release);
  e.stopReq.store(false, std::memory_order_release);
  e.taskDone.store(false, std::memory_order_release);
  const uint32_t gen = e.generation.fetch_add(1, std::memory_order_acq_rel) + 1;
  state_.store(RadioState::Connecting, std::memory_order_release);
  // Worker stack in PSRAM like the Xiaozhi worker (TLS + AAC decode
  // do not fit a small internal stack). 32 KB (was 24 KB): TLS
  // handshake + Helix SBR call depth share this stack; the exit
  // high-water log proves the margin on device.
  e.stackPsram = true;
  void* arg = reinterpret_cast<void*>(static_cast<uintptr_t>(gen));
  const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
      workerMain, "sam_radio", 32768, arg, 7, &e.task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (created != pdPASS) {
    e.stackPsram = false;
    if (xTaskCreatePinnedToCore(workerMain, "sam_radio", 32768, arg, 7, &e.task, 0) != pdPASS) {
      e.taskDone.store(true, std::memory_order_release);
      state_.store(RadioState::Error, std::memory_order_release);
      lastError_ = "工作啟動失敗";
      return false;
    }
  }
  return true;
}

void SamRadio::stop() {
  Engine& e = engine();
  if (e.taskDone.load(std::memory_order_acquire)) {
    if (state() != RadioState::Error) state_.store(RadioState::Idle, std::memory_order_release);
    return;
  }
  e.stopReq.store(true, std::memory_order_release);
  // Bounded wait: HTTP abort callback + ring-push stop checks end
  // the worker promptly; a wedged TLS read gets 5 s before we give
  // up waiting (the task still exits on its own via stopReq, and
  // start() refuses to overlap it -- see above).
  for (int i = 0; i < 500 && !e.taskDone.load(std::memory_order_acquire); ++i) {
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  if (!e.taskDone.load(std::memory_order_acquire)) {
    LOG_ERR("RADIO", "worker still exiting after 5 s (TLS timeout bound 15 s)");
  }
  if (state() != RadioState::Error) state_.store(RadioState::Idle, std::memory_order_release);
}

const char* SamRadio::stateText() const {
  switch (state()) {
    case RadioState::Connecting: return "連線中";
    case RadioState::Buffering: return "緩衝中";
    case RadioState::Playing: return "播放中";
    case RadioState::Error: return lastError_.empty() ? "連線失敗" : lastError_.c_str();
    case RadioState::Idle: return "已停止";
  }
  return "";
}

uint32_t SamRadio::playedMs() const {
  return static_cast<uint32_t>(engine().played.load(std::memory_order_acquire) * 1000 / kOutRate);
}

int SamRadio::readPcm(uint8_t* dst, size_t len) {
  if (!dst || len < sizeof(int16_t)) return 0;
  Engine& e = engine();
  if (!e.ring) return 0;
  const size_t want = len / sizeof(int16_t);
  const size_t avail = e.ringAvail();
  const RadioState st = state();
  if (avail == 0 && (st == RadioState::Idle || st == RadioState::Error)) return 0;
  // Buffering -> Playing once a second of audio is queued.
  if (st == RadioState::Buffering && avail >= kOutRate) {
    state_.store(RadioState::Playing, std::memory_order_release);
  }
  const size_t take = std::min(want, avail);
  if (take > 0) {
    const uint64_t r = e.ringRead.load(std::memory_order_relaxed);
    const size_t at = static_cast<size_t>(r % kRingSamples);
    const size_t first = std::min(take, kRingSamples - at);
    memcpy(dst, e.ring + at, first * sizeof(int16_t));
    if (take > first) {
      memcpy(dst + first * sizeof(int16_t), e.ring, (take - first) * sizeof(int16_t));
    }
    e.ringRead.store(r + take, std::memory_order_release);
    e.played.fetch_add(take, std::memory_order_release);
  }
  if (take < want) {
    // Underrun on a live stream: silence, keep the speaker task
    // alive; the worker refills or errors out on its own bound.
    memset(dst + take * sizeof(int16_t), 0, (want - take) * sizeof(int16_t));
  }
  return static_cast<int>(want * sizeof(int16_t));
}

}  // namespace sam
#endif  // SAMOS_PRODUCT
