#ifdef SAMOS_PRODUCT
#include "SamAudio.h"
#include "SamRadio.h"

#include "SamBtAudio.h"

#include <AudioManager.h>
#include <HalClock.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Microphone.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "CrossPointSettings.h"

// No MINIMP3_ONLY_MP3 (v3.40): HLS MPEG-TS audio PIDs typed 0x03/0x04
// may carry MPEG Layer II, not only Layer III; the L1/L2 path shares
// the same scratch and frame guards.
#define MINIMP3_NO_SIMD
// minimp3's per-frame scratch is ~16.6 KB; upstream keeps it on the
// stack, which overflows the AudioManager playback task's 12 KB stack
// (its own buffers already take ~5 KB) and crashed the device on the
// first MP3 frame -- dictionary pronunciation, and MP3 music alike.
// The vendored header is patched to take the scratch from here: a
// preallocated PSRAM buffer owned by the single Decoder (decode runs
// only on the playback task, never concurrently). The size is checked
// at compile time inside minimp3.h (MINIMP3_SCRATCH_BYTES).
namespace sam {
void* mp3ScratchBuffer();
}  // namespace sam
#define MINIMP3_SCRATCH_BYTES 24576
#define MINIMP3_SCRATCH_ALLOC() (static_cast<mp3dec_scratch_t*>(sam::mp3ScratchBuffer()))
#define MINIMP3_SCRATCH_FREE(p) ((void)(p))
#define MINIMP3_IMPLEMENTATION
#include "third_party/minimp3/minimp3.h"

namespace sam {
namespace {

constexpr uint32_t kOutRate = 16000;
constexpr size_t kMaxEntries = 512;
constexpr const char* kMusicDir = "/music";
constexpr const char* kRecordDir = "/recordings";

// ---------------------------------------------------------------------------
// Linear resampler to 16 kHz (phase + previous sample survive blocks).
// Ported from SamReader's audio_pcm.c; linear interpolation has no
// anti-alias filter, the documented capacity trade-off on this path.
// ---------------------------------------------------------------------------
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

  // Consumes the whole input block; out must hold in*16000/inRate + 2.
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
    if (idx < inCount) {  // undersized out: drop the rest and resync
      prev = in[inCount - 1];
      phaseQ16 = 65536;
    }
    return written;
  }
};

uint16_t readLe16(const uint8_t* p) {
  uint16_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}
uint32_t readLe32(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
}
void writeLe16(uint8_t* p, uint16_t v) { memcpy(p, &v, sizeof(v)); }
void writeLe32(uint8_t* p, uint32_t v) { memcpy(p, &v, sizeof(v)); }

bool hasExtension(const std::string& name, const char* ext) {
  const size_t n = name.size();
  const size_t e = strlen(ext);
  if (n <= e) return false;
  for (size_t i = 0; i < e; ++i) {
    if (std::tolower(static_cast<unsigned char>(name[n - e + i])) != ext[i]) return false;
  }
  return true;
}

std::string baseNameNoExt(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  if (dot != std::string::npos && dot > 0) name.resize(dot);
  return name;
}

bool nameLess(const AudioEntry& a, const AudioEntry& b) {
  const size_t n = std::min(a.name.size(), b.name.size());
  for (size_t i = 0; i < n; ++i) {
    const int ca = std::tolower(static_cast<unsigned char>(a.name[i]));
    const int cb = std::tolower(static_cast<unsigned char>(b.name[i]));
    if (ca != cb) return ca < cb;
  }
  return a.name.size() < b.name.size();
}

// ---------------------------------------------------------------------------
// Streaming decoder: MP3 (minimp3) or WAV PCM -> 16 kHz mono int16.
// readPcm() runs on the AudioManager playback task; open()/close() run on
// the main task only while playback is stopped. SD access is serialized
// through HalStorage's lock, one bounded chunk at a time, so reader page
// turns interleave between chunks instead of waiting for a whole track.
// ---------------------------------------------------------------------------
struct Decoder {
  HalFile file;
  bool mp3 = false;
  bool open_ = false;
  uint32_t inRate = kOutRate;
  uint8_t channels = 1;
  uint32_t durationMs = 0;
  std::atomic<uint64_t> outSamples{0};

  // Decode buffers (~31 KB) live in PSRAM, allocated on first use and kept:
  // internal DRAM is the scarce resource on this board, PSRAM is not.
  struct Buffers {
    uint8_t wavRaw[4096];
    uint8_t mp3In[8192];
    int16_t mp3Pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    int16_t mono[1152];
    // Worst case: 1152 frames at 8 kHz upsampled to 16 kHz = 2304 samples.
    int16_t out[2600];
    mp3dec_t dec;
    // minimp3 frame scratch (see MINIMP3_SCRATCH_ALLOC above): PSRAM,
    // never the playback task's stack.
    alignas(16) uint8_t mp3Scratch[MINIMP3_SCRATCH_BYTES];
  };
  Buffers* buf = nullptr;

  bool ensureBuffers() {
    if (buf) return true;
    buf = static_cast<Buffers*>(heap_caps_malloc(sizeof(Buffers), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) buf = static_cast<Buffers*>(heap_caps_malloc(sizeof(Buffers), MALLOC_CAP_8BIT));
    if (!buf) LOG_ERR("AUDIO", "Decoder buffers OOM (%u bytes)", static_cast<unsigned>(sizeof(Buffers)));
    return buf != nullptr;
  }

  void* scratchBuffer() {
    if (!ensureBuffers()) return nullptr;
    return buf->mp3Scratch;
  }

  // WAV state
  uint16_t wavBits = 16;
  bool wavFloat = false;  // IEEE float samples (format 3 / extensible)
  uint64_t wavDataLeft = 0;
  uint64_t wavDataStart = 0;   // file offset of the data chunk body
  uint64_t wavDataBytes = 0;   // total data chunk bytes
  uint64_t mp3DataStart = 0;   // first frame offset (after ID3v2)
  uint64_t mp3FileSize = 0;

  // MP3 state
  size_t mp3InLen = 0;
  size_t mp3InPos = 0;
  bool mp3Eof = false;
  size_t mp3Frames = 0;
  size_t mp3FramePos = 0;
  uint8_t mp3Channels = 1;

  Resampler resampler;
  size_t outLen = 0;
  size_t outPos = 0;

  bool open(const std::string& path, bool isMp3) {
    close();
    if (path.empty() || !ensureBuffers()) return false;
    HalStorage::StorageLock lock;
    if (!Storage.openFileForRead("AUDIO", path, file)) return false;
    mp3 = isMp3;
    outSamples.store(0, std::memory_order_release);
    outLen = outPos = 0;
    const uint64_t fileSize = file.fileSize64();
    bool ok = mp3 ? openMp3(fileSize) : openWav(fileSize);
    if (!ok) {
      file.close();
      return false;
    }
    resampler.init(inRate);
    open_ = true;
    return true;
  }

  bool openMp3(uint64_t fileSize) {
    if (fileSize < 4) return false;  // empty/truncated clip: fail, don't decode
    mp3dec_init(&buf->dec);
    mp3InLen = mp3InPos = 0;
    mp3Eof = false;
    mp3Frames = mp3FramePos = 0;
    inRate = 44100;  // until the first frame reports its rate
    channels = 2;
    durationMs = 0;
    // Skip an ID3v2 tag so the decoder syncs on the first frame at once.
    uint8_t tag[10];
    if (file.read(tag, sizeof(tag)) == static_cast<int>(sizeof(tag)) && memcmp(tag, "ID3", 3) == 0) {
      const uint32_t tagSize = (static_cast<uint32_t>(tag[6] & 0x7F) << 21) |
                               (static_cast<uint32_t>(tag[7] & 0x7F) << 14) |
                               (static_cast<uint32_t>(tag[8] & 0x7F) << 7) | (tag[9] & 0x7F);
      file.seek(10 + tagSize);
    } else {
      file.seek(0);
    }
    mp3DataStart = file.position();
    mp3FileSize = fileSize;
    return true;
  }

  // PCM WAV as written by this firmware's recorder (16 kHz mono 16-bit),
  // other recorders and DAWs: format 1 (PCM) or 3 (IEEE float), including
  // WAVE_FORMAT_EXTENSIBLE wrappers, RF64/ds64 headers, 1-8 channels
  // (downmixed) and 4-192 kHz (resampled to 16 kHz). Compressed WAV
  // (ADPCM, MP3-in-WAV, ...) is rejected.
  bool openWav(uint64_t fileSize) {
    uint8_t hdr[12];
    if (file.read(hdr, sizeof(hdr)) != static_cast<int>(sizeof(hdr)) ||
        (memcmp(hdr, "RIFF", 4) != 0 && memcmp(hdr, "RF64", 4) != 0) || memcmp(hdr + 8, "WAVE", 4) != 0) {
      return false;
    }
    bool haveFmt = false;
    bool haveData = false;
    uint16_t format = 0;
    uint64_t rf64DataBytes = 0;  // from the ds64 chunk, when present
    wavFloat = false;
    for (int guard = 0; guard < 64 && !haveData; ++guard) {
      uint8_t chunk[8];
      if (file.read(chunk, sizeof(chunk)) != static_cast<int>(sizeof(chunk))) return false;
      const uint32_t size = readLe32(chunk + 4);
      const size_t bodyPos = file.position();
      if (memcmp(chunk, "fmt ", 4) == 0) {
        uint8_t fmt[40];
        const uint32_t want = std::min<uint32_t>(size, sizeof(fmt));
        if (size < 16 || file.read(fmt, want) != static_cast<int>(want)) return false;
        format = readLe16(fmt);
        const uint16_t channelCount = readLe16(fmt + 2);
        channels = static_cast<uint8_t>(std::min<uint16_t>(channelCount, 255));
        inRate = readLe32(fmt + 4);
        wavBits = readLe16(fmt + 14);
        // WAVE_FORMAT_EXTENSIBLE: the real format tag is the first two
        // bytes of the SubFormat GUID at fmt+24 (cbSize/channel mask and
        // valid-bits precede it). Many Windows recorders/DAWs write this
        // even for plain mono/stereo PCM.
        if (format == 0xFFFE && size >= 40) format = readLe16(fmt + 24);
        haveFmt = true;
        file.seek(bodyPos + size + (size & 1));
      } else if (memcmp(chunk, "ds64", 4) == 0) {
        // RF64: riffSize64, dataSize64, sampleCount64, tableLength32.
        uint8_t ds[28];
        const uint32_t want = std::min<uint32_t>(size, sizeof(ds));
        if (size >= 28 && file.read(ds, want) == static_cast<int>(want)) {
          rf64DataBytes = static_cast<uint64_t>(readLe32(ds + 8)) | (static_cast<uint64_t>(readLe32(ds + 12)) << 32);
        }
        file.seek(bodyPos + size + (size & 1));
      } else if (memcmp(chunk, "data", 4) == 0) {
        if (!haveFmt) return false;
        // A recording that lost power before finalizing carries a zero or
        // oversized data length; derive it from the file size instead.
        // RF64 carries 0xFFFFFFFF here and the real length in ds64.
        uint64_t dataBytes = size == 0xFFFFFFFFu && rf64DataBytes != 0 ? rf64DataBytes : size;
        const uint64_t available = fileSize > bodyPos ? fileSize - bodyPos : 0;
        if (dataBytes == 0 || dataBytes > available) dataBytes = available;
        wavDataLeft = dataBytes;
        wavDataStart = bodyPos;
        wavDataBytes = dataBytes;
        haveData = true;
      } else {
        file.seek(bodyPos + size + (size & 1));
      }
    }
    wavFloat = format == 3;
    if (!haveFmt || !haveData || (format != 1 && !wavFloat) || channels < 1 || channels > 8 || inRate < 4000 ||
        inRate > 192000 ||
        (wavFloat ? (wavBits != 32 && wavBits != 64)
                  : (wavBits != 8 && wavBits != 16 && wavBits != 24 && wavBits != 32))) {
      return false;
    }
    const uint32_t frameBytes = channels * (wavBits / 8);
    durationMs = static_cast<uint32_t>(wavDataLeft / frameBytes * 1000 / inRate);
    return true;
  }

  void close() {
    if (file.isOpen()) {
      HalStorage::StorageLock lock;
      file.close();
    }
    open_ = false;
    outLen = outPos = 0;
  }

  // Decode one block into mono[]; returns mono sample count (0 = EOF).
  size_t decodeMonoBlock() {
    return mp3 ? decodeMp3Block() : decodeWavBlock();
  }

  size_t decodeWavBlock() {
    const uint32_t frameBytes = channels * (wavBits / 8);
    size_t wantFrames = std::min<size_t>(sizeof(buf->mono) / sizeof(buf->mono[0]), sizeof(buf->wavRaw) / frameBytes);
    // Upsampling to 16 kHz must fit buf->out (2600 samples): a full mono
    // block at 4 kHz would expand past it and the resampler would drop
    // the tail. Cap the block so the expansion stays in bounds.
    if (inRate < kOutRate) {
      wantFrames = std::min(wantFrames, std::max<size_t>(64, 2400u * inRate / kOutRate));
    }
    uint64_t wantBytes = wantFrames * frameBytes;
    if (wantBytes > wavDataLeft) {
      wantBytes = wavDataLeft - (wavDataLeft % frameBytes);
      wantFrames = static_cast<size_t>(wantBytes / frameBytes);
    }
    if (wantFrames == 0) return 0;
    int got;
    {
      HalStorage::StorageLock lock;
      got = file.read(buf->wavRaw, static_cast<size_t>(wantBytes));
    }
    if (got <= 0) {
      wavDataLeft = 0;
      return 0;
    }
    const size_t frames = static_cast<size_t>(got) / frameBytes;
    wavDataLeft -= frames * frameBytes;
    const uint32_t bytesPerSample = wavBits / 8;
    for (size_t i = 0; i < frames; ++i) {
      int32_t sum = 0;
      for (uint8_t ch = 0; ch < channels; ++ch) {
        const uint8_t* p = buf->wavRaw + (i * channels + ch) * bytesPerSample;
        int32_t sample = 0;
        if (wavFloat) {
          float value = 0.0f;
          if (wavBits == 32) {
            const uint32_t bits = readLe32(p);
            memcpy(&value, &bits, sizeof(value));
          } else {
            double wide = 0.0;
            memcpy(&wide, p, sizeof(wide));
            value = static_cast<float>(wide);
          }
          if (!(value == value)) value = 0.0f;  // NaN guard
          value = std::max(-1.0f, std::min(1.0f, value));
          sample = static_cast<int32_t>(value * 32767.0f);
        } else {
          switch (wavBits) {
            case 8:
              sample = (static_cast<int32_t>(p[0]) - 128) << 8;
              break;
            case 16:
              sample = static_cast<int16_t>(readLe16(p));
              break;
            case 24:
              sample = (static_cast<int32_t>(p[0]) | (static_cast<int32_t>(p[1]) << 8) |
                        (static_cast<int32_t>(p[2]) << 16)) >>
                       8;
              if (sample & 0x8000) sample -= 0x10000;
              break;
            default:
              sample = static_cast<int32_t>(readLe32(p)) >> 16;
              break;
          }
        }
        sum += sample;
      }
      buf->mono[i] = static_cast<int16_t>(sum / channels);
    }
    return frames;
  }

  size_t decodeMp3Block() {
    // Bound the no-sync / skipped-frame churn per block: a corrupt or
    // non-MP3 file must end playback, not spin the audio task dropping
    // one byte (plus an SD read) at a time through megabytes of junk.
    int skipped = 0;
    for (;;) {
      if (++skipped > 4096) {
        LOG_ERR("AUDIO", "MP3: no valid frame, giving up");
        mp3Eof = true;
        return 0;
      }
      if (mp3FramePos < mp3Frames) {
        const size_t frames = std::min(mp3Frames - mp3FramePos, sizeof(buf->mono) / sizeof(buf->mono[0]));
        for (size_t i = 0; i < frames; ++i) {
          const size_t at = mp3FramePos + i;
          buf->mono[i] = mp3Channels == 2
                        ? static_cast<int16_t>((static_cast<int32_t>(buf->mp3Pcm[at * 2]) + buf->mp3Pcm[at * 2 + 1]) / 2)
                        : buf->mp3Pcm[at];
        }
        mp3FramePos += frames;
        return frames;
      }
      // Refill the compressed buffer, keeping the unconsumed tail.
      if (mp3InPos > 0) {
        memmove(buf->mp3In, buf->mp3In + mp3InPos, mp3InLen - mp3InPos);
        mp3InLen -= mp3InPos;
        mp3InPos = 0;
      }
      if (!mp3Eof && mp3InLen < sizeof(buf->mp3In)) {
        int got;
        {
          HalStorage::StorageLock lock;
          got = file.read(buf->mp3In + mp3InLen, sizeof(buf->mp3In) - mp3InLen);
        }
        if (got > 0) {
          mp3InLen += static_cast<size_t>(got);
        } else {
          mp3Eof = true;
        }
      }
      if (mp3InLen == 0) return 0;
      mp3dec_frame_info_t info{};
      const int samples = mp3dec_decode_frame(&buf->dec, buf->mp3In, static_cast<int>(mp3InLen), buf->mp3Pcm, &info);
      if (info.frame_bytes <= 0) {
        if (mp3Eof) return 0;
        // No sync in this buffer yet; drop a byte and refill.
        mp3InPos = 1;
        continue;
      }
      if (static_cast<size_t>(info.frame_bytes) > mp3InLen) {
        LOG_ERR("AUDIO", "MP3: frame overruns buffer, giving up");
        mp3Eof = true;
        return 0;
      }
      mp3InPos = static_cast<size_t>(info.frame_bytes);
      if (samples <= 0) continue;  // skipped junk / ID3 / Xing frame
      // Sanity-bound the frame before trusting it for buffer math:
      // samples/channel is at most 1152 (mp3Pcm/mono sizing) and MPEG
      // rates run 8-48 kHz. Anything else is a corrupt stream.
      if (samples > 1152 || (info.channels != 1 && info.channels != 2) || info.hz < 8000 || info.hz > 48000) {
        LOG_ERR("AUDIO", "MP3: implausible frame (samples=%d ch=%d hz=%d)", samples, info.channels, info.hz);
        mp3Eof = true;
        return 0;
      }
      mp3Frames = static_cast<size_t>(samples);
      mp3FramePos = 0;
      mp3Channels = static_cast<uint8_t>(info.channels == 2 ? 2 : 1);
      if (info.hz > 0 && static_cast<uint32_t>(info.hz) != inRate) {
        inRate = static_cast<uint32_t>(info.hz);
        resampler.init(inRate);
      }
      if (durationMs == 0 && info.bitrate_kbps > 0) {
        HalStorage::StorageLock lock;
        durationMs = static_cast<uint32_t>(file.fileSize64() * 8 / static_cast<uint64_t>(info.bitrate_kbps));
      }
    }
  }

  // AudioManager PCM source: 16 kHz mono int16 bytes.
  int readPcm(uint8_t* dst, size_t len) {
    if (!dst || !buf || !open_) return 0;
    size_t done = 0;
    while (done < len) {
      if (outPos >= outLen) {
        const size_t monoCount = decodeMonoBlock();
        if (monoCount == 0) break;
        outLen = resampler.process(buf->mono, monoCount, buf->out, sizeof(buf->out) / sizeof(buf->out[0]));
        outPos = 0;
        if (outLen == 0) continue;
      }
      const size_t take = std::min(len - done, (outLen - outPos) * sizeof(int16_t));
      memcpy(dst + done, reinterpret_cast<const uint8_t*>(buf->out + outPos), take);
      outPos += take / sizeof(int16_t);
      done += take;
      if (take % sizeof(int16_t) != 0) break;  // never split a sample
    }
    outSamples.fetch_add(done / sizeof(int16_t), std::memory_order_release);
    return static_cast<int>(done);
  }

  // Seek to targetMs. Caller guarantees playback is stopped (speaker
  // task not reading). MP3: byte-fraction seek + decoder reset; the
  // next decode syncs to the next frame (~26 ms granularity, CBR
  // accurate, VBR approximate because duration/bitrate are estimated
  // from the first frame). WAV: exact frame seek.
  bool seekToMs(uint32_t targetMs) {
    if (!open_ || !buf) return false;
    if (mp3 && durationMs == 0) decodeMonoBlock();  // populate bitrate/duration
    if (durationMs == 0) return false;
    if (targetMs > durationMs) targetMs = durationMs;
    HalStorage::StorageLock lock;
    if (mp3) {
      const uint64_t span = mp3FileSize > mp3DataStart ? mp3FileSize - mp3DataStart : 0;
      const uint64_t bytePos = mp3DataStart + span * targetMs / durationMs;
      if (!file.seek(static_cast<size_t>(bytePos))) return false;
      mp3dec_init(&buf->dec);
      mp3InLen = mp3InPos = 0;
      mp3Eof = false;
      mp3Frames = mp3FramePos = 0;
    } else {
      const uint32_t frameBytes = channels * (wavBits / 8);
      if (frameBytes == 0 || inRate == 0) return false;
      uint64_t byteOffset = static_cast<uint64_t>(targetMs) * inRate / 1000 * frameBytes;
      if (byteOffset > wavDataBytes) byteOffset = wavDataBytes;
      byteOffset -= byteOffset % frameBytes;
      if (!file.seek(static_cast<size_t>(wavDataStart + byteOffset))) return false;
      wavDataLeft = wavDataBytes - byteOffset;
    }
    outLen = outPos = 0;
    resampler.init(inRate);
    outSamples.store(static_cast<uint64_t>(targetMs) * kOutRate / 1000, std::memory_order_release);
    return true;
  }
};

// Alert-tone generator: short sine beeps with a raised-cosine-ish envelope
// (linear ramps are enough at this size and avoid clicks).
struct ToneGen {
  struct Beep {
    uint16_t freqHz;
    uint16_t ms;
    uint16_t gapAfterMs;
  };
  Beep beeps[6]{};
  int beepCount = 0;
  int beepIndex = 0;
  uint32_t sampleInBeep = 0;
  uint32_t gapLeft = 0;
  float phase = 0;

  void setup(ToneKind kind) {
    beepIndex = 0;
    sampleInBeep = 0;
    gapLeft = 0;
    phase = 0;
    switch (kind) {
      case ToneKind::FocusDone:
        beeps[0] = {880, 220, 140};
        beeps[1] = {880, 220, 140};
        beeps[2] = {1174, 380, 0};
        beepCount = 3;
        break;
      case ToneKind::BreakDone:
        beeps[0] = {659, 220, 140};
        beeps[1] = {880, 320, 0};
        beepCount = 2;
        break;
      case ToneKind::AllDone:
        beeps[0] = {659, 200, 110};
        beeps[1] = {880, 200, 110};
        beeps[2] = {1046, 200, 110};
        beeps[3] = {1318, 520, 0};
        beepCount = 4;
        break;
    }
  }

  int readPcm(uint8_t* dst, size_t len) {
    size_t done = 0;
    while (done + sizeof(int16_t) <= len && beepIndex < beepCount) {
      int16_t sample = 0;
      if (gapLeft > 0) {
        gapLeft--;
      } else {
        const Beep& beep = beeps[beepIndex];
        const uint32_t total = beep.ms * kOutRate / 1000;
        const uint32_t ramp = kOutRate / 100;  // 10 ms
        float gain = 0.55f;
        if (sampleInBeep < ramp) gain *= static_cast<float>(sampleInBeep) / ramp;
        if (total - sampleInBeep < ramp) gain *= static_cast<float>(total - sampleInBeep) / ramp;
        phase += 2.0f * 3.14159265f * beep.freqHz / kOutRate;
        if (phase > 2.0f * 3.14159265f) phase -= 2.0f * 3.14159265f;
        sample = static_cast<int16_t>(std::sin(phase) * gain * 32767.0f);
        if (++sampleInBeep >= total) {
          sampleInBeep = 0;
          gapLeft = beep.gapAfterMs * kOutRate / 1000;
          beepIndex++;
          phase = 0;
        }
      }
      memcpy(dst + done, &sample, sizeof(sample));
      done += sizeof(sample);
    }
    return static_cast<int>(done);
  }
};

struct Engine {
  AudioManager speaker;
  Microphone mic;
  Decoder decoder;
  ToneGen tone;
  bool toneActive = false;
  PlayKind tonePrevKind = PlayKind::None;
  bool toneWasPlaying = false;
  bool toneWasPaused = false;
  unsigned long volumeSaveAt = 0;

  // Recording task state
  HalFile recordFile;
  std::string recordPath;
  std::atomic<bool> recordStop{false};
  std::atomic<bool> recordPaused{false};  // v3.33 capture discards while paused
  std::atomic<bool> recordDone{true};
  std::atomic<bool> recordError{false};
  std::atomic<uint32_t> recordSamples{0};
  std::atomic<int> recordPeak{0};
  std::atomic<unsigned long> recordPeakAt{0};
  // Capture/writer decoupling: the capture task only pumps the mic into
  // this PSRAM ring (4 s at 16 kHz); the writer task drains it to SD.
  // v1.4 wrote SD inline in the capture loop, so SD latency/flush stalls
  // overran the small I2S DMA buffer and dropped sample chunks, which
  // played back as warped/robotic voice (music was unaffected).
  static constexpr size_t kRingSamples = 65536;
  int16_t* recordRing = nullptr;
  std::atomic<size_t> ringHead{0};  // capture writes
  std::atomic<size_t> ringTail{0};  // writer reads
  std::atomic<bool> captureDone{true};
  std::atomic<uint32_t> recordDropped{0};
  // Recorder-only signal conditioning (capture task owns these; the
  // writer reads the stats after captureDone). The mic path itself is
  // shared with Xiaozhi and unchanged: same begin(16000), same left
  // slot >> 12 as the vendor codec. Xiaozhi feeds Opus VOIP, which
  // masks the module mic's noise floor; the recorder wrote raw PCM,
  // so DC offset / low-frequency rumble and the stale first DMA ring
  // landed in the WAV untouched. No gain change: nothing in the code
  // shows the level is wrong, and gain would raise noise with voice.
  int32_t recordHpPrevIn = 0;
  int32_t recordHpPrevOut = 0;
  bool recordHpPrimed = false;
  uint32_t recordSettleLeft = 0;  // stale DMA samples to discard
  uint32_t recordFadeLeft = 0;    // fade-in samples remaining
  int64_t recordRawSum = 0;       // raw (pre-filter) stats of written
  int64_t recordRawSumSq = 0;     // samples, logged at finalize so a
  uint32_t recordRawCount = 0;    // noise report has DC/RMS evidence
};

Engine& engine() {
  static Engine e;
  return e;
}

void buildWavHeader(uint8_t header[44], uint32_t dataBytes) {
  memcpy(header, "RIFF", 4);
  writeLe32(header + 4, 36 + dataBytes);
  memcpy(header + 8, "WAVEfmt ", 8);
  writeLe32(header + 16, 16);
  writeLe16(header + 20, 1);                    // PCM
  writeLe16(header + 22, 1);                    // mono
  writeLe32(header + 24, kOutRate);
  writeLe32(header + 28, kOutRate * 2);         // byte rate
  writeLe16(header + 32, 2);                    // block align
  writeLe16(header + 34, 16);                   // bits
  memcpy(header + 36, "data", 4);
  writeLe32(header + 40, dataBytes);
}

void recordCaptureTaskEntry(void*) {
  Engine& e = engine();
  int16_t block[32];
  while (!e.recordStop.load(std::memory_order_acquire)) {
    const int got = e.mic.read(block, 32, 100);
    if (got < 0) {
      e.recordError.store(true, std::memory_order_release);
      break;
    }
    if (got == 0) continue;
    // Paused (v3.33): keep draining the mic so the I2S clock/DMA stay
    // healthy, but discard samples -- the WAV continues seamlessly on
    // resume and recordMs (written samples) stops advancing. The
    // high-pass below still tracks paused samples so resume does not
    // click on a stale filter state.
    const bool paused = e.recordPaused.load(std::memory_order_acquire);
    int peak = 0;
    size_t head = e.ringHead.load(std::memory_order_relaxed);
    const size_t tail = e.ringTail.load(std::memory_order_acquire);
    for (int i = 0; i < got; ++i) {
      const int32_t raw = block[i];
      // One-pole DC-blocking high-pass, R = 31611/32768 ~= 0.965
      // (fc ~= 90 Hz at 16 kHz): removes DC offset and handling /
      // room rumble, leaves voice untouched. Primed with the first
      // sample so a DC step at record start is not a thump.
      int32_t filtered;
      if (!e.recordHpPrimed) {
        e.recordHpPrevIn = raw;
        e.recordHpPrevOut = 0;
        e.recordHpPrimed = true;
        filtered = 0;
      } else {
        filtered = raw - e.recordHpPrevIn + ((31611 * e.recordHpPrevOut) >> 15);
        e.recordHpPrevIn = raw;
        if (filtered > 32767) filtered = 32767;
        if (filtered < -32768) filtered = -32768;
        e.recordHpPrevOut = filtered;
      }
      if (paused) continue;
      // Discard the first DMA ring (4 desc x 256 frames = 1024
      // samples, 64 ms): captured before the press / while the module
      // clocks settled, the same stale RX Xiaozhi drains before
      // listening. The recorder previously wrote it as the file head.
      if (e.recordSettleLeft > 0) {
        --e.recordSettleLeft;
        continue;
      }
      const size_t next = (head + 1) % Engine::kRingSamples;
      if (next == tail) {
        e.recordDropped.fetch_add(1, std::memory_order_relaxed);
        continue;
      }
      e.recordRawSum += raw;
      e.recordRawSumSq += static_cast<int64_t>(raw) * raw;
      ++e.recordRawCount;
      // 10 ms fade-in so the file does not start on a click.
      if (e.recordFadeLeft > 0) {
        constexpr uint32_t kFadeSamples = 160;
        filtered = filtered * static_cast<int32_t>(kFadeSamples - e.recordFadeLeft + 1) /
                   static_cast<int32_t>(kFadeSamples);
        --e.recordFadeLeft;
      }
      const int v = filtered < 0 ? -static_cast<int>(filtered) : static_cast<int>(filtered);
      if (v > peak) peak = v;
      e.recordRing[head] = static_cast<int16_t>(filtered);
      head = next;
    }
    e.ringHead.store(head, std::memory_order_release);
    if (!paused &&
        (peak > e.recordPeak.load(std::memory_order_acquire) ||
         millis() - e.recordPeakAt.load(std::memory_order_acquire) > 200)) {
      e.recordPeak.store(peak, std::memory_order_release);
      e.recordPeakAt.store(millis(), std::memory_order_release);
    }
  }
  e.mic.end();
  e.captureDone.store(true, std::memory_order_release);
  vTaskDelete(nullptr);
}

void recordWriterTaskEntry(void*) {
  Engine& e = engine();
  int16_t block[1024];
  uint32_t dataBytes = 0;
  unsigned blocksSinceFlush = 0;
  while (true) {
    const size_t head = e.ringHead.load(std::memory_order_acquire);
    size_t tail = e.ringTail.load(std::memory_order_relaxed);
    if (tail == head) {
      if (e.captureDone.load(std::memory_order_acquire)) break;
      delay(2);
      continue;
    }
    size_t n = 0;
    while (tail != head && n < sizeof(block) / sizeof(block[0])) {
      block[n++] = e.recordRing[tail];
      tail = (tail + 1) % Engine::kRingSamples;
    }
    e.ringTail.store(tail, std::memory_order_release);
    size_t written;
    {
      HalStorage::StorageLock lock;
      written = e.recordFile.write(reinterpret_cast<const uint8_t*>(block), n * sizeof(int16_t));
      if (++blocksSinceFlush >= 64) {
        e.recordFile.flush();
        blocksSinceFlush = 0;
      }
    }
    if (written != n * sizeof(int16_t)) {
      e.recordError.store(true, std::memory_order_release);
      e.recordStop.store(true, std::memory_order_release);
      // Drain-stop: wait for capture to finish before finalizing.
      while (!e.captureDone.load(std::memory_order_acquire)) delay(2);
      break;
    }
    dataBytes += static_cast<uint32_t>(written);
    e.recordSamples.store(dataBytes / sizeof(int16_t), std::memory_order_release);
  }
  {
    HalStorage::StorageLock lock;
    uint8_t header[44];
    buildWavHeader(header, dataBytes);
    e.recordFile.seek(0);
    e.recordFile.write(header, sizeof(header));
    e.recordFile.flush();
    e.recordFile.close();
  }
  if (e.recordDropped.load(std::memory_order_relaxed) > 0) {
    LOG_ERR("AUDIO", "Recording dropped %lu samples", static_cast<unsigned long>(e.recordDropped.load()));
  }
  if (e.recordRawCount > 0) {
    // Evidence for any remaining background-noise report: a large DC
    // mean points at module bias (now high-passed out of the file), a
    // high RMS in a quiet room is the mic noise floor itself, which
    // no recorder-side filter can remove without a noise gate tuned
    // to a measured floor.
    const int dcMean = static_cast<int>(e.recordRawSum / e.recordRawCount);
    const int rms = static_cast<int>(
        std::sqrt(static_cast<double>(e.recordRawSumSq) / e.recordRawCount));
    LOG_INF("AUDIO", "Recording stats: %u samples, raw DC mean %d, raw RMS %d",
            static_cast<unsigned>(e.recordRawCount), dcMean, rms);
  }
  e.recordDone.store(true, std::memory_order_release);
  vTaskDelete(nullptr);
}

bool equalsIgnoreCase(const std::string& a, const char* b) {
  const size_t n = strlen(b);
  if (a.size() != n) return false;
  for (size_t i = 0; i < n; ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  }
  return true;
}

bool pathEqualsIgnoreCase(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
  }
  return true;
}

// Entries that never hold playable audio: AppleDouble sidecars (._song.wav
// is resource-fork metadata, not sound) and OS bookkeeping folders. A real
// dot-prefixed audio file is NOT skipped, and the FAT hidden attribute is
// ignored on purpose -- a file the user copied in should list even if
// Windows marked it hidden.
bool isSkippedEntry(const std::string& name) {
  if (name.empty() || name == "." || name == "..") return true;
  if (name.size() > 2 && name[0] == '.' && name[1] == '_') return true;
  return equalsIgnoreCase(name, "System Volume Information") || equalsIgnoreCase(name, "$RECYCLE.BIN") ||
         equalsIgnoreCase(name, "RECYCLER") || equalsIgnoreCase(name, ".Trashes") ||
         equalsIgnoreCase(name, ".Spotlight-V100") || equalsIgnoreCase(name, ".fseventsd");
}

void addAudioEntry(std::vector<AudioEntry>& out, const std::string& path, const std::string& name, bool mp3,
                   uint64_t sizeBytes) {
  if (out.size() >= kMaxEntries || sizeBytes == 0) return;
  for (const auto& existing : out) {
    if (pathEqualsIgnoreCase(existing.path, path)) return;  // same file via two aliases/cases
  }
  AudioEntry item;
  item.path = path;
  item.name = baseNameNoExt(name);
  item.mp3 = mp3;
  item.sizeBytes = static_cast<uint32_t>(std::min<uint64_t>(sizeBytes, UINT32_MAX));
  out.push_back(std::move(item));
}

// Recursive directory scan. Two-phase on purpose: collect this folder's
// files and subfolder paths, CLOSE the directory, then recurse. The old
// code recursed (opening and enumerating the subfolder) while the parent
// directory handle was mid-enumeration; LibraryBuilder's walk documents
// that nested opens disturb SdFat directory iteration on this stack, which
// can silently drop the entries after a subfolder. Returns false when the
// directory itself could not be opened.
bool scanDir(const std::string& dir, int depth, bool recordingsOnly, std::vector<AudioEntry>& out) {
  HalFile root = Storage.open(dir.c_str());
  if (!root || !root.isDirectory()) {
    if (root) root.close();
    return false;
  }
  root.rewindDirectory();
  std::vector<std::string> subdirs;
  char nameBuf[256];
  for (auto entry = root.openNextFile(); entry && out.size() < kMaxEntries; entry = root.openNextFile()) {
    nameBuf[0] = '\0';
    entry.getName(nameBuf, sizeof(nameBuf));
    const bool isDir = entry.isDirectory();
    const uint64_t size = isDir ? 0 : entry.fileSize64();
    entry.close();
    const std::string name(nameBuf);
    if (isSkippedEntry(name)) continue;
    const std::string path = dir == "/" ? "/" + name : dir + "/" + name;
    if (isDir) {
      if (depth > 0 && subdirs.size() < 128) subdirs.push_back(path);
      continue;
    }
    const bool mp3 = hasExtension(name, ".mp3");
    const bool wav = hasExtension(name, ".wav");
    if (recordingsOnly ? !wav : !(mp3 || wav)) continue;
    addAudioEntry(out, path, name, mp3, size);
  }
  root.close();
  for (const auto& sub : subdirs) {
    if (out.size() >= kMaxEntries) break;
    scanDir(sub, depth - 1, recordingsOnly, out);
  }
  return true;
}

// One pass over the SD root: collect the root folders whose on-card name
// matches an alias (case-insensitively, so Music/MUSIC/music all count and
// the stored paths keep the card's real spelling) and, for music, any
// MP3/WAV sitting in the root itself. Returns false when the root cannot
// be opened (card absent/unmounted) -- distinct from "root is empty".
bool scanRoot(const char* const* aliases, size_t aliasCount, bool collectRootFiles, bool recordingsOnly,
              std::vector<AudioEntry>& out, std::vector<std::string>& dirsOut) {
  HalFile root = Storage.open("/");
  if (!root || !root.isDirectory()) {
    if (root) root.close();
    return false;
  }
  root.rewindDirectory();
  char nameBuf[256];
  for (auto entry = root.openNextFile(); entry; entry = root.openNextFile()) {
    nameBuf[0] = '\0';
    entry.getName(nameBuf, sizeof(nameBuf));
    const bool isDir = entry.isDirectory();
    const uint64_t size = isDir ? 0 : entry.fileSize64();
    entry.close();
    const std::string name(nameBuf);
    if (isSkippedEntry(name)) continue;
    if (isDir) {
      for (size_t i = 0; i < aliasCount; ++i) {
        if (equalsIgnoreCase(name, aliases[i])) {
          dirsOut.push_back("/" + name);
          break;
        }
      }
    } else if (collectRootFiles) {
      const bool mp3 = hasExtension(name, ".mp3");
      const bool wav = hasExtension(name, ".wav");
      if (recordingsOnly ? wav : (mp3 || wav)) addAudioEntry(out, "/" + name, name, mp3, size);
    }
  }
  root.close();
  return true;
}

std::string sanitizeName(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (const char c : raw) {
    if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
        c == '|' || static_cast<unsigned char>(c) < 0x20) {
      continue;
    }
    out.push_back(c);
  }
  while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
  while (!out.empty() && out.front() == ' ') out.erase(out.begin());
  if (out.size() > 80) out.resize(80);
  return out;
}

void* radioMp3Scratch = nullptr;
TaskHandle_t radioMp3Task = nullptr;

}  // namespace

void registerRadioMp3Scratch(void* scratch, void* taskHandle) {
  radioMp3Scratch = scratch;
  radioMp3Task = static_cast<TaskHandle_t>(taskHandle);
}

void* mp3ScratchBuffer() {
  // Radio worker gets its own scratch (see SamAudio.h); every other
  // task (the playback task) uses the local decoder's.
  if (radioMp3Scratch && radioMp3Task && xTaskGetCurrentTaskHandle() == radioMp3Task) {
    return radioMp3Scratch;
  }
  return engine().decoder.scratchBuffer();
}

SamAudio& SamAudio::instance() {
  static SamAudio audio;
  return audio;
}

size_t SamAudio::scanMusic(bool force) {
  if (musicScanned_ && !force) return tracks_.size();
  if (!Storage.ready()) {
    // Card not mounted (yet): keep whatever we had and stay unscanned so
    // the next entry retries instead of caching an empty library.
    LOG_ERR("AUDIO", "music scan skipped: SD not ready");
    return tracks_.size();
  }
  static const char* const kMusicAliases[] = {"music", "音樂", "mp3", "audio"};
  std::vector<AudioEntry> found;
  found.reserve(64);
  std::vector<std::string> dirs;
  bool rootOk = false;
  {
    HalStorage::StorageLock lock;
    rootOk = scanRoot(kMusicAliases, sizeof(kMusicAliases) / sizeof(kMusicAliases[0]), /*collectRootFiles=*/true,
                      /*recordingsOnly=*/false, found, dirs);
    if (rootOk) {
      for (const auto& dir : dirs) scanDir(dir, 4, false, found);
      // Canonical drop folder, created on first visit so it is there to
      // copy files into over USB / the file browser even when the user
      // has not made one yet. No-op when a Music/MUSIC folder exists
      // (FAT names are case-insensitive).
      Storage.ensureDirectoryExists(kMusicDir);
    }
  }
  if (!rootOk) {
    LOG_ERR("AUDIO", "music scan failed: SD root unreadable, keeping %u tracks",
            static_cast<unsigned>(tracks_.size()));
    return tracks_.size();
  }
  std::sort(found.begin(), found.end(), nameLess);
  // A track opened from outside the scanned folders (file-browser tap)
  // must survive a rescan while it is playing/paused, or the music page
  // loses the current track. Keep its entry at the end of the list.
  if (kind_ == PlayKind::Music && state() != PlayState::Idle && !currentPath_.empty()) {
    bool listed = false;
    for (const auto& entry : found) listed = listed || pathEqualsIgnoreCase(entry.path, currentPath_);
    if (!listed) {
      for (const auto& entry : tracks_) {
        if (pathEqualsIgnoreCase(entry.path, currentPath_)) {
          found.push_back(entry);
          break;
        }
      }
    }
  }
  tracks_ = std::move(found);
  musicScanned_ = true;
  // Re-resolve the playing track by path: a rescan may reorder the list.
  currentIndex_ = kind_ == PlayKind::Music ? indexOfTrack(currentPath_) : currentIndex_;
  LOG_INF("AUDIO", "music scan: %u tracks (%u folder(s) + SD root)", static_cast<unsigned>(tracks_.size()),
          static_cast<unsigned>(dirs.size()));
  return tracks_.size();
}

int SamAudio::indexOfTrack(const std::string& path) const {
  if (path.empty()) return -1;
  for (size_t i = 0; i < tracks_.size(); ++i) {
    if (pathEqualsIgnoreCase(tracks_[i].path, path)) return static_cast<int>(i);
  }
  return -1;
}

size_t SamAudio::scanRecordings(bool force) {
  if (recordingsScanned_ && !force) return recordings_.size();
  if (!Storage.ready()) {
    LOG_ERR("AUDIO", "recordings scan skipped: SD not ready");
    return recordings_.size();
  }
  static const char* const kRecordAliases[] = {"recordings", "錄音"};
  std::vector<AudioEntry> found;
  found.reserve(32);
  std::vector<std::string> dirs;
  bool rootOk = false;
  {
    HalStorage::StorageLock lock;
    rootOk = scanRoot(kRecordAliases, sizeof(kRecordAliases) / sizeof(kRecordAliases[0]),
                      /*collectRootFiles=*/false, /*recordingsOnly=*/true, found, dirs);
    if (rootOk) {
      for (const auto& dir : dirs) scanDir(dir, 2, true, found);
      Storage.ensureDirectoryExists(kRecordDir);
    }
  }
  if (!rootOk) {
    LOG_ERR("AUDIO", "recordings scan failed: SD root unreadable, keeping %u",
            static_cast<unsigned>(recordings_.size()));
    return recordings_.size();
  }
  std::sort(found.begin(), found.end(), [](const AudioEntry& a, const AudioEntry& b) { return nameLess(b, a); });
  recordings_ = std::move(found);
  recordingsScanned_ = true;
  if (kind_ == PlayKind::Recording && !currentPath_.empty()) {
    currentIndex_ = -1;
    for (size_t i = 0; i < recordings_.size(); ++i) {
      if (pathEqualsIgnoreCase(recordings_[i].path, currentPath_)) currentIndex_ = static_cast<int>(i);
    }
  }
  LOG_INF("AUDIO", "recordings scan: %u files", static_cast<unsigned>(recordings_.size()));
  return recordings_.size();
}

uint8_t SamAudio::volume() const { return SETTINGS.samVolume; }

void SamAudio::setVolume(uint8_t percent) {
  if (percent > 100) percent = 100;
  SETTINGS.samVolume = percent;
  engine().speaker.setVolume(percent);
  engine().volumeSaveAt = millis() + 2000;  // debounce the settings write
}

void SamAudio::volumeStep(int delta) {
  const int next = std::clamp(static_cast<int>(volume()) + delta * 5, 0, 100);
  setVolume(static_cast<uint8_t>(next));
}

LoopMode SamAudio::loopMode() const {
  return SETTINGS.samMusicLoop <= 3 ? static_cast<LoopMode>(SETTINGS.samMusicLoop) : LoopMode::LoopAll;
}

void SamAudio::cycleLoopMode() {
  SETTINGS.samMusicLoop = static_cast<uint8_t>((SETTINGS.samMusicLoop + 1) % 4);
  SETTINGS.saveToFile();
}

bool SamAudio::playTrack(int index) {
  scanMusic();
  if (index < 0 || index >= static_cast<int>(tracks_.size())) return false;
  return playPath(tracks_[index].path, PlayKind::Music, index);
}

bool SamAudio::playFile(const std::string& path) {
  const bool mp3 = hasExtension(path, ".mp3");
  if (!mp3 && !hasExtension(path, ".wav")) return false;
  if (isRecording()) return false;
  // Re-tapping the current file must not restart it from zero.
  if (kind_ == PlayKind::Music && pathEqualsIgnoreCase(currentPath_, path)) {
    if (state() == PlayState::Playing) return true;
    if (state() == PlayState::Paused) return resume();
  }
  scanMusic();
  int index = indexOfTrack(path);
  if (index < 0) {
    // Outside the scanned folders (or added since the scan): list it so
    // the music page, next/previous and loop modes all see the track.
    uint64_t size = 0;
    {
      HalStorage::StorageLock lock;
      HalFile file = Storage.open(path.c_str());
      if (!file || file.isDirectory()) {
        if (file) file.close();
        lastError_ = path;
        return false;
      }
      size = file.fileSize64();
      file.close();
    }
    const size_t slash = path.find_last_of('/');
    addAudioEntry(tracks_, path, slash == std::string::npos ? path : path.substr(slash + 1), mp3, size);
    index = indexOfTrack(path);
    if (index < 0) return false;  // zero-byte or list full
  }
  return playPath(tracks_[index].path, PlayKind::Music, index);
}

bool SamAudio::playRecording(int index) {
  scanRecordings();
  if (index < 0 || index >= static_cast<int>(recordings_.size())) return false;
  return playPath(recordings_[index].path, PlayKind::Recording, index);
}


// v3.29: the I2S bus is a slave to module clocks, and its channels
// were created under whatever mode the module was in at first
// acquire (mode 1 speaker clocks, or a previous headphone session).
// After CONNECT SUCCESS the module switches to A2DP (BTSCO=0/PP=1)
// and its clock source changes; reusing the old bus then prime-
// writes into a channel whose DMA never drains -- playback ends
// instantly, decoder never reads, duration stays 0:00 (device
// video v3.28; speaker playback after manual disconnect worked
// because mode-1 restore + acquire rebuilt the route). Rebuild
// the bus once per connect generation, under headphone mode:
// powerDown releases the speaker claim (ownsMode keeps UART2 up
// and no MODE=1 is sent), playPcm/resume reacquires skipping
// MODE=1. Unconnected speaker playback never takes this path.
void SamAudio::rebuildBusForHeadphoneRoute(bool forceSameGeneration) {
  if (!SamBtAudio::connected()) return;
  const uint32_t gen = SamBtAudio::connectGeneration();
  if (gen == busConnectGeneration_ && !forceSameGeneration) return;
  busConnectGeneration_ = gen;
  LOG_INF("AUDIO", "rebuilding I2S bus under headphone route (generation %u)",
          static_cast<unsigned>(gen));
  engine().speaker.powerDown();
}

bool SamAudio::playPath(const std::string& path, PlayKind kind, int index, uint8_t minVolume) {
  SamRadio::instance().stop();  // a file play always ends any radio stream
  if (path.empty() || isRecording()) {
    lastError_ = path.empty() ? "empty path" : "recording";
    LOG_ERR("AUDIO", "playPath refused: %s", lastError_.c_str());
    return false;
  }
  // Route guard (v3.19/v3.20): after a headphone disconnect the
  // module may still hold headphone mode with the speaker PA off;
  // playing then ends instantly and skips track after track.
  // Restore the speaker route first (no-op while a headphone is
  // actually connected and the route is not suspect). force when
  // the last playback instant-ended on the headphone route: state
  // may still claim Connected (stale) or a previous restore may
  // never have echoed, and v3.19 trusted both forever.
  const bool forceRoute = routeSuspect_ || routeLostPaused_;
  // Fake-link candidate (v3.36): abnormal end, still Connected, user
  // pressed play. Rebuild the bus under the same generation once;
  // update() declares the link fake only if this attempt also ends
  // abnormally. A first attempt never restores over Connected.
  const bool suspectCandidate =
      forceRoute && kind == PlayKind::Music && SamBtAudio::connected();
  if (!SamBtAudio::ensureSpeakerRoute(forceRoute)) {
    lastError_ = "route:" + path;
    LOG_ERR("AUDIO", "playPath refused: speaker route not restored");
    return false;
  }
  rebuildBusForHeadphoneRoute(suspectCandidate);
  Engine& e = engine();
  e.speaker.stop();
  if (e.speaker.isPlaying()) {
    lastError_ = "audio busy";
    LOG_ERR("AUDIO", "playPath refused: previous playback task still running");
    return false;
  }
  e.toneActive = false;
  e.toneWasPlaying = e.toneWasPaused = false;
  const bool mp3 = hasExtension(path, ".mp3");
  if (!e.decoder.open(path, mp3)) {
    // File-side failure (missing/corrupt/unsupported), distinct from the
    // speaker-side failure below: callers and logs must not conflate a
    // bad file with a dead audio bus.
    lastError_ = "open:" + path;
    state_.store(PlayState::Idle, std::memory_order_release);
    kind_ = PlayKind::None;
    LOG_ERR("AUDIO", "Cannot open %s", path.c_str());
    return false;
  }
  e.speaker.setVolume(std::max(volume(), minVolume));
  AudioManager::PcmSource source;
  source.read = [](uint8_t* dst, size_t len) { return engine().decoder.readPcm(dst, len); };
  source.seek = nullptr;
  if (!e.speaker.playPcm(source, kOutRate, 1)) {
    e.decoder.close();
    // Release any partial speaker claim so the next attempt (or Xiaozhi)
    // starts from a clean bus instead of inheriting a half-begun owner.
    e.speaker.powerDown();
    lastError_ = "start:" + path;
    state_.store(PlayState::Idle, std::memory_order_release);
    kind_ = PlayKind::None;
    LOG_ERR("AUDIO", "Playback start failed for %s (free internal heap %u)", path.c_str(),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    return false;
  }
  currentPath_ = path;
  currentIndex_ = index;
  kind_ = kind;
  state_.store(PlayState::Playing, std::memory_order_release);
  playStartedMs_ = millis();
  playbackOkNoted_ = false;
  lastError_.clear();
  if (forceRoute) {
    routeSuspect_ = false;
    routeLostPaused_ = false;
    consecutiveInstantEnds_ = 0;  // user route recovery gets a fresh budget
  }
  suspectRecoveryPending_ = suspectCandidate;
  suspectRecoveryGeneration_ = SamBtAudio::connectGeneration();
  return true;
}

bool SamAudio::playRadio(const std::string& name, const std::string& url, int index) {
  if (url.empty() || isRecording()) {
    lastError_ = url.empty() ? "empty url" : "recording";
    return false;
  }
  // Same route guard / bus rebuild as music: radio must follow the
  // headphone when connected and the speaker when not.
  const bool forceRoute = routeSuspect_ || routeLostPaused_;
  const bool suspectCandidate = forceRoute && SamBtAudio::connected();
  if (!SamBtAudio::ensureSpeakerRoute(forceRoute)) {
    lastError_ = "route:radio";
    return false;
  }
  rebuildBusForHeadphoneRoute(suspectCandidate);
  Engine& e = engine();
  e.speaker.stop();
  if (e.speaker.isPlaying()) {
    lastError_ = "audio busy";
    return false;
  }
  e.toneActive = false;
  e.toneWasPlaying = e.toneWasPaused = false;
  e.decoder.close();
  if (!SamRadio::instance().start(name, url)) {
    lastError_ = "radio:" + name;
    state_.store(PlayState::Paused, std::memory_order_release);
    kind_ = PlayKind::Radio;
    radioName_ = name;
    radioUrl_ = url;
    currentIndex_ = index;
    return false;
  }
  e.speaker.setVolume(volume());
  AudioManager::PcmSource source;
  source.read = [](uint8_t* dst, size_t len) { return SamRadio::instance().readPcm(dst, len); };
  source.seek = nullptr;
  if (!e.speaker.playPcm(source, kOutRate, 1)) {
    SamRadio::instance().stop();
    e.speaker.powerDown();
    lastError_ = "start:radio";
    state_.store(PlayState::Paused, std::memory_order_release);
    kind_ = PlayKind::Radio;
    radioName_ = name;
    radioUrl_ = url;
    currentIndex_ = index;
    return false;
  }
  radioName_ = name;
  radioUrl_ = url;
  currentPath_.clear();
  currentIndex_ = index;
  kind_ = PlayKind::Radio;
  state_.store(PlayState::Playing, std::memory_order_release);
  playStartedMs_ = millis();
  playbackOkNoted_ = false;
  lastError_.clear();
  routeSuspect_ = false;
  routeLostPaused_ = false;
  consecutiveInstantEnds_ = 0;
  suspectRecoveryPending_ = suspectCandidate;
  suspectRecoveryGeneration_ = SamBtAudio::connectGeneration();
  return true;
}

const char* SamAudio::pauseReasonText() const {
  switch (lastPauseReason_) {
    case PauseReason::User: return "使用者";
    case PauseReason::Avrcp: return "耳機按鍵";
    case PauseReason::I2sTimeout: return "I2S逾時";
    case PauseReason::PrimeTimeout: return "prime逾時";
    case PauseReason::Disconnect: return "斷線";
    case PauseReason::Other: return "播放錯誤";
    case PauseReason::None: return "";
  }
  return "";
}

void SamAudio::pause(PauseReason reason) {
  if (state() != PlayState::Playing || kind_ == PlayKind::Tone) return;
  lastPauseReason_ = reason;
  suspectRecoveryPending_ = false;  // explicit pause ends the recovery episode
  if (kind_ == PlayKind::Radio) SamRadio::instance().stop();  // live: pause = disconnect
  engine().speaker.stop();
  state_.store(PlayState::Paused, std::memory_order_release);
}

bool SamAudio::resume() {
  if (state() != PlayState::Paused || isRecording()) return false;
  if (kind_ == PlayKind::Radio) return playRadio(radioName_, radioUrl_, currentIndex_);
  const bool forceRoute = routeSuspect_ || routeLostPaused_;
  const bool suspectCandidate =
      forceRoute && kind_ == PlayKind::Music && SamBtAudio::connected();
  if (!SamBtAudio::ensureSpeakerRoute(forceRoute)) {
    lastError_ = "route:" + currentPath_;
    LOG_ERR("AUDIO", "Resume refused: speaker route not restored");
    return false;
  }
  rebuildBusForHeadphoneRoute(suspectCandidate);
  Engine& e = engine();
  e.speaker.setVolume(volume());
  AudioManager::PcmSource source;
  source.read = [](uint8_t* dst, size_t len) { return engine().decoder.readPcm(dst, len); };
  source.seek = nullptr;
  if (!e.speaker.playPcm(source, kOutRate, 1)) {
    lastError_ = "start:" + currentPath_;
    LOG_ERR("AUDIO", "Resume failed for %s (free internal heap %u)", currentPath_.c_str(),
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    return false;
  }
  state_.store(PlayState::Playing, std::memory_order_release);
  playStartedMs_ = millis();
  playbackOkNoted_ = false;
  routeSuspect_ = false;
  routeLostPaused_ = false;
  consecutiveInstantEnds_ = 0;  // explicit resume: fresh instant-end budget
  suspectRecoveryPending_ = suspectCandidate;
  suspectRecoveryGeneration_ = SamBtAudio::connectGeneration();
  return true;
}

void SamAudio::togglePlayPause(PauseReason origin) {
  if (state() == PlayState::Playing) {
    routeSuspect_ = false;  // user pause: no auto-resume, no forced route
    routeLostPaused_ = false;
    pause(origin);
  } else if (state() == PlayState::Paused) {
    resume();
  } else if (kind_ == PlayKind::Radio && !radioUrl_.empty()) {
    playRadio(radioName_, radioUrl_, currentIndex_);
  } else if (kind_ == PlayKind::Music && currentIndex_ >= 0) {
    playTrack(currentIndex_);
  } else if (!tracks_.empty()) {
    playTrack(0);
  }
}

void SamAudio::stopPlayback() {
  SamRadio::instance().stop();
  routeSuspect_ = false;
  routeLostPaused_ = false;
  suspectRecoveryPending_ = false;
  Engine& e = engine();
  e.speaker.stop();
  e.toneActive = false;
  e.toneWasPlaying = e.toneWasPaused = false;
  e.decoder.close();
  e.speaker.powerDown();
  state_.store(PlayState::Idle, std::memory_order_release);
  kind_ = PlayKind::None;
}

bool SamAudio::seekToFraction(int fractionX10000) {
  if (kind_ != PlayKind::Music || currentIndex_ < 0 || isRecording()) return false;
  if (state() != PlayState::Playing && state() != PlayState::Paused) return false;
  if (fractionX10000 < 0) fractionX10000 = 0;
  if (fractionX10000 > 10000) fractionX10000 = 10000;
  Engine& e = engine();
  const bool wasPlaying = state() == PlayState::Playing;
  if (wasPlaying) {
    e.speaker.stop();
    if (e.speaker.isPlaying()) {
      lastError_ = "audio busy";
      return false;
    }
  }
  // Duration may be unknown for a cued MP3; seekToMs decodes one block
  // to learn it, so compute the target from the decoder afterwards by
  // seeking in two steps when needed.
  if (e.decoder.durationMs == 0 && !e.decoder.seekToMs(0)) return false;
  const uint32_t targetMs =
      static_cast<uint32_t>(static_cast<uint64_t>(e.decoder.durationMs) * fractionX10000 / 10000);
  if (!e.decoder.seekToMs(targetMs)) return false;
  if (!wasPlaying) return true;  // stays paused at the new position
  e.speaker.setVolume(volume());
  AudioManager::PcmSource source;
  source.read = [](uint8_t* dst, size_t len) { return engine().decoder.readPcm(dst, len); };
  source.seek = nullptr;
  if (!e.speaker.playPcm(source, kOutRate, 1)) {
    lastError_ = "start:" + currentPath_;
    state_.store(PlayState::Paused, std::memory_order_release);
    LOG_ERR("AUDIO", "Seek resume failed for %s", currentPath_.c_str());
    return false;
  }
  state_.store(PlayState::Playing, std::memory_order_release);
  return true;
}

bool SamAudio::cueTrack(int index) {
  routeSuspect_ = false;  // user cued another track; play press is a fresh choice
  routeLostPaused_ = false;
  suspectRecoveryPending_ = false;
  scanMusic();
  if (index < 0 || index >= static_cast<int>(tracks_.size()) || isRecording()) return false;
  Engine& e = engine();
  e.speaker.stop();
  if (e.speaker.isPlaying()) {
    lastError_ = "audio busy";
    return false;
  }
  e.toneActive = false;
  e.toneWasPlaying = e.toneWasPaused = false;
  const std::string& path = tracks_[index].path;
  if (!e.decoder.open(path, hasExtension(path, ".mp3"))) {
    lastError_ = "open:" + path;
    state_.store(PlayState::Idle, std::memory_order_release);
    kind_ = PlayKind::None;
    LOG_ERR("AUDIO", "Cannot cue %s", path.c_str());
    return false;
  }
  currentPath_ = path;
  currentIndex_ = index;
  kind_ = PlayKind::Music;
  state_.store(PlayState::Paused, std::memory_order_release);
  lastError_.clear();
  return true;
}

bool SamAudio::nextTrack(bool userInitiated) {
  if (kind_ == PlayKind::Radio) {
    auto& radio = SamRadio::instance();
    radio.loadStations();
    const int n = static_cast<int>(radio.stations().size());
    if (n == 0) return false;
    const int next = (currentIndex_ + 1) % n;
    if (userInitiated && state() != PlayState::Playing) {
      currentIndex_ = next;
      radioName_ = radio.stations()[next].name;
      radioUrl_ = radio.stations()[next].url;
      return true;
    }
    return playRadio(radio.stations()[next].name, radio.stations()[next].url, next);
  }
  if (tracks_.empty()) return false;
  const LoopMode mode = loopMode();
  int next = currentIndex_;
  if (mode == LoopMode::Shuffle && tracks_.size() > 1) {
    do {
      next = static_cast<int>(esp_random() % tracks_.size());
    } while (next == currentIndex_);
  } else if (mode == LoopMode::LoopOne && !userInitiated && currentIndex_ >= 0) {
    next = currentIndex_;
  } else {
    next = currentIndex_ + 1;
    if (next >= static_cast<int>(tracks_.size())) {
      if (mode == LoopMode::Sequential && !userInitiated) return false;
      next = 0;
    }
  }
  if (userInitiated && state() != PlayState::Playing) return cueTrack(next);
  return playTrack(next);
}

bool SamAudio::previousTrack() {
  if (kind_ == PlayKind::Radio) {
    auto& radio = SamRadio::instance();
    radio.loadStations();
    const int n = static_cast<int>(radio.stations().size());
    if (n == 0) return false;
    const int prev = (currentIndex_ - 1 + n) % n;
    if (state() != PlayState::Playing) {
      currentIndex_ = prev;
      radioName_ = radio.stations()[prev].name;
      radioUrl_ = radio.stations()[prev].url;
      return true;
    }
    return playRadio(radio.stations()[prev].name, radio.stations()[prev].url, prev);
  }
  if (tracks_.empty()) return false;
  const bool wasPlaying = state() == PlayState::Playing;
  // Restart the current track when well into it, like most players.
  if (positionMs() > 3000 && currentIndex_ >= 0) {
    return wasPlaying ? playTrack(currentIndex_) : cueTrack(currentIndex_);
  }
  int prev = currentIndex_ - 1;
  if (prev < 0) prev = static_cast<int>(tracks_.size()) - 1;
  return wasPlaying ? playTrack(prev) : cueTrack(prev);
}

std::string SamAudio::currentName() const {
  if (kind_ == PlayKind::Tone) return "";
  if (kind_ == PlayKind::Radio) return radioName_;
  return baseNameNoExt(currentPath_);
}

uint32_t SamAudio::positionMs() const {
  if (kind_ == PlayKind::Tone || kind_ == PlayKind::None) return 0;
  if (kind_ == PlayKind::Radio) return SamRadio::instance().playedMs();
  return static_cast<uint32_t>(engine().decoder.outSamples.load(std::memory_order_acquire) * 1000 / kOutRate);
}

uint32_t SamAudio::durationMs() const {
  if (kind_ == PlayKind::Tone || kind_ == PlayKind::None || kind_ == PlayKind::Radio) return 0;
  return engine().decoder.durationMs;
}

bool SamAudio::playTone(ToneKind tone) {
  if (isRecording()) return false;
  Engine& e = engine();
  const bool wasPlaying = state() == PlayState::Playing && kind_ != PlayKind::Tone;
  const bool wasPaused = state() == PlayState::Paused;
  e.speaker.stop();
  if (e.speaker.isPlaying()) return false;
  e.tone.setup(tone);
  e.toneActive = true;
  e.tonePrevKind = kind_;
  e.toneWasPlaying = wasPlaying;
  e.toneWasPaused = wasPaused;
  // An alert the user asked to hear stays audible even at low music volume.
  e.speaker.setVolume(std::max<uint8_t>(volume(), 40));
  AudioManager::PcmSource source;
  source.read = [](uint8_t* dst, size_t len) { return engine().tone.readPcm(dst, len); };
  source.seek = nullptr;
  if (!e.speaker.playPcm(source, kOutRate, 1)) {
    LOG_ERR("AUDIO", "Tone start failed (free internal heap %u)",
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    e.toneActive = false;
    e.toneWasPlaying = e.toneWasPaused = false;
    kind_ = e.tonePrevKind;
    if (wasPlaying || wasPaused) {
      state_.store(PlayState::Paused, std::memory_order_release);
      if (wasPlaying) resume();
    }
    return false;
  }
  kind_ = PlayKind::Tone;
  state_.store(PlayState::Playing, std::memory_order_release);
  return true;
}

bool SamAudio::startRecording() {
  if (isRecording()) return false;
  Engine& e = engine();
  if (!e.recordDone.load(std::memory_order_acquire)) {
    // A previous recording's writer is still finalizing; reusing
    // recordFile/the ring now would corrupt both recordings.
    lastError_ = "record busy";
    LOG_ERR("AUDIO", "startRecording refused: previous writer still running");
    return false;
  }
  if (state() == PlayState::Playing) pause();
  {
    HalStorage::StorageLock lock;
    if (!Storage.ensureDirectoryExists(kRecordDir)) {
      lastError_ = kRecordDir;
      return false;
    }
  }
  // Timestamped name when the RTC is set, else the next sequence number.
  std::string base;
  std::tm local{};
  if (halClock.localTime(local) && local.tm_year >= 124) {
    char buf[32];
    snprintf(buf, sizeof(buf), "REC_%04d%02d%02d_%02d%02d%02d", local.tm_year + 1900, local.tm_mon + 1,
             local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
    base = buf;
  } else {
    scanRecordings(true);
    char buf[32];
    snprintf(buf, sizeof(buf), "REC_%04u", static_cast<unsigned>(recordings_.size() + 1));
    base = buf;
  }
  std::string path;
  {
    HalStorage::StorageLock lock;
    for (int suffix = 0;; ++suffix) {
      path = std::string(kRecordDir) + "/" + base + (suffix ? "_" + std::to_string(suffix + 1) : "") + ".wav";
      if (!Storage.exists(path.c_str())) break;
    }
    if (!Storage.openFileForWrite("AUDIO", path, e.recordFile)) {
      lastError_ = path;
      return false;
    }
    uint8_t header[44];
    buildWavHeader(header, 0);
    if (e.recordFile.write(header, sizeof(header)) != sizeof(header)) {
      e.recordFile.close();
      Storage.remove(path.c_str());
      lastError_ = path;
      return false;
    }
    e.recordFile.flush();
  }
  e.recordPath = path;
  recordName_ = baseNameNoExt(path);
  e.recordStop.store(false, std::memory_order_release);
  e.recordPaused.store(false, std::memory_order_release);
  recordingPaused_.store(false, std::memory_order_release);
  e.recordError.store(false, std::memory_order_release);
  e.recordSamples.store(0, std::memory_order_release);
  e.recordPeak.store(0, std::memory_order_release);
  e.recordHpPrevIn = 0;
  e.recordHpPrevOut = 0;
  e.recordHpPrimed = false;
  e.recordSettleLeft = 1024;  // one DMA ring (4 x 256 frames)
  e.recordFadeLeft = 160;     // 10 ms at 16 kHz
  e.recordRawSum = 0;
  e.recordRawSumSq = 0;
  e.recordRawCount = 0;
  if (!e.mic.begin(kOutRate)) {
    HalStorage::StorageLock lock;
    e.recordFile.close();
    Storage.remove(path.c_str());
    lastError_ = "microphone";
    LOG_ERR("AUDIO", "Microphone begin failed (free internal heap %u)",
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    return false;
  }
  if (!e.recordRing) {
    e.recordRing = static_cast<int16_t*>(
        heap_caps_malloc(Engine::kRingSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  }
  if (!e.recordRing) {
    e.mic.end();
    HalStorage::StorageLock lock;
    e.recordFile.close();
    Storage.remove(path.c_str());
    lastError_ = "record buffer";
    return false;
  }
  e.ringHead.store(0, std::memory_order_relaxed);
  e.ringTail.store(0, std::memory_order_relaxed);
  e.recordDropped.store(0, std::memory_order_relaxed);
  e.captureDone.store(false, std::memory_order_release);
  e.recordDone.store(false, std::memory_order_release);
  // Capture outranks the writer so SD stalls can never starve the mic.
  if (xTaskCreatePinnedToCore(recordWriterTaskEntry, "sam_rec_wr", 6144, nullptr, 8, nullptr, 0) != pdPASS) {
    LOG_ERR("AUDIO", "Record writer task create failed (free internal heap %u)",
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    e.mic.end();
    HalStorage::StorageLock lock;
    e.recordFile.close();
    Storage.remove(path.c_str());
    e.captureDone.store(true, std::memory_order_release);
    e.recordDone.store(true, std::memory_order_release);
    lastError_ = "record task";
    return false;
  }
  if (xTaskCreatePinnedToCore(recordCaptureTaskEntry, "sam_rec_cap", 4096, nullptr, 10, nullptr, 0) != pdPASS) {
    LOG_ERR("AUDIO", "Record capture task create failed (free internal heap %u)",
            static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    // The writer owns recordFile now: signal drain-stop and let it
    // finalize/close the file itself, then remove it. Closing the file
    // here as well would double-close under the writer.
    e.recordStop.store(true, std::memory_order_release);
    e.captureDone.store(true, std::memory_order_release);
    for (int i = 0; i < 300 && !e.recordDone.load(std::memory_order_acquire); ++i) delay(10);
    e.mic.end();
    if (e.recordDone.load(std::memory_order_acquire)) {
      HalStorage::StorageLock lock;
      Storage.remove(path.c_str());
    }
    lastError_ = "record task";
    return false;
  }
  recording_.store(true, std::memory_order_release);
  recordingsScanned_ = false;
  lastError_.clear();
  return true;
}

void SamAudio::toggleRecordingPause() {
  if (!isRecording()) return;
  const bool paused = !recordingPaused_.load(std::memory_order_acquire);
  recordingPaused_.store(paused, std::memory_order_release);
  engine().recordPaused.store(paused, std::memory_order_release);
}

bool SamAudio::stopRecording(std::string& savedPath) {
  if (!isRecording()) return false;
  Engine& e = engine();
  e.recordStop.store(true, std::memory_order_release);
  for (int i = 0; i < 300 && !e.recordDone.load(std::memory_order_acquire); ++i) delay(10);
  if (!e.recordDone.load(std::memory_order_acquire)) {
    // Writer still draining/finalizing (SD stall): stay in the recording
    // state so the caller can retry the stop, instead of reporting
    // "stopped" while the tasks still own the mic, ring and file.
    lastError_ = "record stop timeout";
    LOG_ERR("AUDIO", "stopRecording timed out waiting for writer");
    return false;
  }
  recording_.store(false, std::memory_order_release);
  recordingPaused_.store(false, std::memory_order_release);
  e.recordPaused.store(false, std::memory_order_release);
  savedPath = e.recordPath;
  recordingsScanned_ = false;
  if (e.recordError.load(std::memory_order_acquire)) {
    lastError_ = e.recordPath;
    return false;
  }
  return true;
}

uint32_t SamAudio::recordMs() const {
  return engine().recordSamples.load(std::memory_order_acquire) * 1000 / kOutRate;
}

int SamAudio::recordLevel() const {
  Engine& e = engine();
  const int peak = e.recordPeak.load(std::memory_order_acquire);
  const unsigned long age = millis() - e.recordPeakAt.load(std::memory_order_acquire);
  if (age > 600) return 0;
  return std::min(100, peak * 100 / 32767);
}

bool SamAudio::deleteRecording(int index) {
  scanRecordings();
  if (index < 0 || index >= static_cast<int>(recordings_.size()) || isRecording()) return false;
  const std::string path = recordings_[index].path;
  if (kind_ == PlayKind::Recording && currentPath_ == path) stopPlayback();
  bool ok;
  {
    HalStorage::StorageLock lock;
    ok = Storage.remove(path.c_str());
  }
  if (ok) recordingsScanned_ = false;
  return ok;
}

bool SamAudio::renameRecording(int index, const std::string& newName) {
  scanRecordings();
  if (index < 0 || index >= static_cast<int>(recordings_.size()) || isRecording()) return false;
  const std::string clean = sanitizeName(newName);
  if (clean.empty()) return false;
  const std::string oldPath = recordings_[index].path;
  if (kind_ == PlayKind::Recording && currentPath_ == oldPath) stopPlayback();
  std::string newPath;
  bool ok = false;
  {
    HalStorage::StorageLock lock;
    // Stay in the folder the recording already lives in (/recordings, a
    // 錄音 folder, or a subfolder): renaming must not move the file.
    const size_t slash = oldPath.find_last_of('/');
    const std::string dir = slash == std::string::npos ? std::string(kRecordDir) : oldPath.substr(0, slash);
    for (int suffix = 0;; ++suffix) {
      newPath = dir + "/" + clean + (suffix ? "_" + std::to_string(suffix + 1) : "") + ".wav";
      if (newPath == oldPath) return true;
      if (!Storage.exists(newPath.c_str())) break;
    }
    ok = Storage.rename(oldPath.c_str(), newPath.c_str());
  }
  if (ok) {
    recordingsScanned_ = false;
    if (currentPath_ == oldPath) currentPath_ = newPath;
  }
  return ok;
}

void SamAudio::update() {
  Engine& e = engine();
  if (e.volumeSaveAt != 0 && static_cast<long>(millis() - e.volumeSaveAt) >= 0) {
    e.volumeSaveAt = 0;
    SETTINGS.saveToFile();
  }
  if (state() == PlayState::Playing && e.speaker.isPlaying()) {
    // A track that actually plays for a while clears the instant-end
    // failure budget (v3.19) and the BT force-restore escalation.
    if (millis() - playStartedMs_ > 5000 && !playbackOkNoted_) {
      playbackOkNoted_ = true;
      consecutiveInstantEnds_ = 0;
      suspectRecoveryPending_ = false;  // rebuilt bus proved healthy
      SamBtAudio::notePlaybackOk();
    }
    return;
  }
  // v3.35: no auto-resume after a route-loss pause / reconnect.
  // Playback stays paused until the user presses play manually;
  // resume()/playPath() then force the speaker route (not
  // connected) or rebuild the bus for the new connect generation
  // (connected).
  if (state() != PlayState::Playing) return;
  // Playback task finished on its own (EOF or source error).
  if (e.toneActive) {
    e.toneActive = false;
    e.speaker.setVolume(volume());
    kind_ = e.tonePrevKind;
    const bool wasPlaying = e.toneWasPlaying;
    const bool wasPaused = e.toneWasPaused;
    e.toneWasPlaying = e.toneWasPaused = false;
    if (wasPlaying || wasPaused) {
      state_.store(PlayState::Paused, std::memory_order_release);
      if (wasPaused || resume()) return;
    }
    state_.store(PlayState::Idle, std::memory_order_release);
    kind_ = PlayKind::None;
    e.decoder.close();
    e.speaker.powerDown();
    return;
  }
  if (kind_ == PlayKind::Radio) {
    // Stream error or I2S clock loss ended the speaker task. Keep
    // the station cued and paused; never auto-advance stations.
    SamRadio::instance().stop();
    const AudioManager::EndReason endReason = e.speaker.lastEndReason();
    lastPauseReason_ = endReason == AudioManager::EndReason::WriteTimeout
                           ? PauseReason::I2sTimeout
                           : endReason == AudioManager::EndReason::PrimeTimeout
                                 ? PauseReason::PrimeTimeout
                                 : PauseReason::Other;
    // v3.39: a clock end (prime/write timeout, source error) marks
    // the route suspect unconditionally, like music. v3.38 only did
    // this while a headphone was Connected, so an unconnected
    // speaker prime timeout (module not supplying mode-1 clocks,
    // e.g. left in a stale state after the first radio crash)
    // left both flags clear: every later play press trusted the
    // stale route, prime failed again in under a second, and no
    // press ever forced the mode-1 restore (device report
    // 2026-12-23, all stations). Now the next manual press runs
    // ensureSpeakerRoute(force) and re-sends AT+RX=2/AT+MODE=1.
    const bool clockEnd = endReason == AudioManager::EndReason::PrimeTimeout ||
                          endReason == AudioManager::EndReason::WriteTimeout ||
                          endReason == AudioManager::EndReason::SourceError;
    if (clockEnd) {
      routeSuspect_ = true;
      routeLostPaused_ = true;
      routeLostGeneration_ = SamBtAudio::connectGeneration();
    }
    // Prime failure additionally tears the bus down: the channel
    // was created under whatever clock state the module was in,
    // and a ready/begun bus makes acquireAudio skip its own
    // AT+RX=2/AT+MODE=1 on the next attempt. powerDown releases
    // the speaker claim (headphone mode keeps UART2/mode 2 via
    // ownsMode, so a connected link is not disturbed); the next
    // manual press rebuilds the bus after the forced mode-1
    // restore above. Bounded: one rebuild per manual press, no
    // auto-retry, station stays cued and paused.
    if (endReason == AudioManager::EndReason::PrimeTimeout) {
      e.speaker.powerDown();
    }
    state_.store(PlayState::Paused, std::memory_order_release);
    lastError_ = "radio-end:" + radioName_;
    LOG_ERR("AUDIO", "radio playback ended (%u); station kept paused",
            static_cast<unsigned>(endReason));
    return;
  }
  if (kind_ == PlayKind::Music) {
    // Instant end = playback failure, not EOF (v3.19 device report:
    // headphone dropped, module stayed in headphone mode with the
    // speaker PA off, every track "finished" immediately and update()
    // skipped to the next forever). Allow a bounded number of skips
    // (a genuinely corrupt file), then pause on the current track
    // instead of cycling the playlist; SamBtAudio restores speaker
    // mode on disconnect, so pressing play then continues on speaker.
    const uint32_t elapsedMs = millis() - playStartedMs_;
    const uint32_t posMs = positionMs();
    const uint32_t durMs = durationMs();
    const bool instantEnd = elapsedMs < 2000 && (durMs == 0 || posMs + 2000 < durMs);
    // Premature end (v3.25): the task stopped well before the
    // track's end, whatever the elapsed time. After a headphone
    // drop the speaker route takes seconds to come back, so each
    // track played a few seconds, stopped, and was treated as
    // EOF -- skipping track after track until the route settled.
    // A real EOF ends near the duration; anything else pauses on
    // the current track and never auto-advances.
    const bool prematureEnd = durMs > 0 && posMs + 5000 < durMs;
    // v3.26: an instant/premature end NEVER auto-skips, connected
    // or not. On device, unconnected speaker playback instant-ended
    // track after track (duration 0:00, continuous skipping); a
    // corrupt file pauses here too and the user taps next manually.
    // v3.36: an explicit prime/write timeout is abnormal even when
    // duration is still unknown (prime fails before the decoder
    // reads, so durMs==0 and elapsed is the 3 s prime wait -- the
    // instant/premature tests alone would call that EOF and skip).
    const AudioManager::EndReason endReason = e.speaker.lastEndReason();
    const bool clockEnd = endReason == AudioManager::EndReason::PrimeTimeout ||
                          endReason == AudioManager::EndReason::WriteTimeout ||
                          endReason == AudioManager::EndReason::SourceError;
    if (instantEnd || prematureEnd || clockEnd) {
      // Pause reason for the music page (v3.36): a DISCONNECT line
      // during this play start outranks the clock timeout it caused.
      const uint32_t disconnectMs = SamBtAudio::lastDisconnectMs();
      PauseReason reason = PauseReason::Other;
      if (disconnectMs != 0 && static_cast<int32_t>(disconnectMs - playStartedMs_) >= 0) {
        reason = PauseReason::Disconnect;
      } else if (endReason == AudioManager::EndReason::PrimeTimeout) {
        reason = PauseReason::PrimeTimeout;
      } else if (endReason == AudioManager::EndReason::WriteTimeout) {
        reason = PauseReason::I2sTimeout;
      }
      // Fake link proven (v3.36): this was the manual-press retry
      // after an abnormal end, bus rebuilt under the same generation,
      // and it ended abnormally again while still claiming
      // Connected with no DISCONNECT line. Declare it fake, restore
      // speaker mode over Connected, and resume on speaker -- the
      // manual press that started this episode is the user action;
      // no headphone auto-reconnect is involved.
      // v3.39: prime failure tears the bus down, same as radio.
      // Music already marked routeSuspect unconditionally, but the
      // ready/begun bus survived: acquireAudio then skipped its
      // own AT+RX=2/AT+MODE=1, and the channel created under the
      // stale clock state prime-timed-out again on the next press
      // (device report 2026-12-23: songs prime-timeout too after
      // the radio failure). powerDown releases the speaker claim
      // (ownsMode keeps a live headphone link's UART2/mode 2), so
      // the next manual press -- or the fake-link speaker resume
      // immediately below, whose bus was built under headphone
      // clocks -- rebuilds the channel after the forced mode-1
      // restore and acquire re-sends the mode-1 sequence itself.
      if (endReason == AudioManager::EndReason::PrimeTimeout) {
        e.speaker.powerDown();
      }
      const bool fakeProven = suspectRecoveryPending_ && SamBtAudio::connected() &&
                              SamBtAudio::connectGeneration() == suspectRecoveryGeneration_;
      suspectRecoveryPending_ = false;
      if (fakeProven) {
        lastPauseReason_ = PauseReason::Disconnect;
        state_.store(PlayState::Paused, std::memory_order_release);
        LOG_ERR("AUDIO", "fake Connected proven (end %u); restoring speaker route",
                static_cast<unsigned>(endReason));
        if (SamBtAudio::ensureSpeakerRoute(true, true)) {
          routeSuspect_ = false;
          routeLostPaused_ = false;
          if (resume()) return;  // speaker playback, same manual episode
        }
        routeLostPaused_ = true;
        routeSuspect_ = true;
        routeLostGeneration_ = SamBtAudio::connectGeneration();
        lastError_ = "route-lost:" + currentPath_;
        return;
      }
      lastPauseReason_ = reason;
      // Route loss, not a bad file: the module stopped supplying
      // I2S clocks (headphone dropped / reconnecting / stale
      // Connected). Pause on the current track -- do NOT skip, and
      // do NOT let nextTrack->playPath->ensureSpeakerRoute cancel
      // the auto-recovery episode, which is how v3.19 sabotaged its
      // own reconnect and then wedged paused. v3.35: no
      // auto-resume; the user's play press forces speaker restore
      // via routeSuspect_ (or rebuilds the bus if reconnected).
      routeLostPaused_ = true;
      routeSuspect_ = true;
      routeLostGeneration_ = SamBtAudio::connectGeneration();
        state_.store(PlayState::Paused, std::memory_order_release);
      lastError_ = "route-lost:" + currentPath_;
      LOG_ERR("AUDIO", "track instant-ended on headphone route (%u ms, pos %u/%u); paused for reconnect/speaker",
              static_cast<unsigned>(elapsedMs), static_cast<unsigned>(posMs),
              static_cast<unsigned>(durMs));
      return;
    }
    if (instantEnd) {
      consecutiveInstantEnds_++;
      LOG_ERR("AUDIO", "track ended instantly (%u ms, pos %u/%u) failure %d/3: %s",
              static_cast<unsigned>(elapsedMs), static_cast<unsigned>(posMs),
              static_cast<unsigned>(durMs), consecutiveInstantEnds_, currentPath_.c_str());
      if (consecutiveInstantEnds_ >= 3) {
        state_.store(PlayState::Paused, std::memory_order_release);
        lastError_ = "instant-end:" + currentPath_;
        LOG_ERR("AUDIO", "stopping auto-advance after 3 instant ends; paused on current track");
        return;
      }
    }
    suspectRecoveryPending_ = false;
    state_.store(PlayState::Idle, std::memory_order_release);
    if (nextTrack(false)) return;
    kind_ = PlayKind::None;
    e.decoder.close();
    e.speaker.powerDown();
    return;
  }
  state_.store(PlayState::Idle, std::memory_order_release);
  kind_ = PlayKind::None;
  e.decoder.close();
  e.speaker.powerDown();
}

void SamAudio::shutdownForSleep() {
  if (isRecording()) {
    std::string saved;
    stopRecording(saved);
  }
  stopPlayback();
  engine().speaker.powerDown();  // sleep: release even if headphone connected
  // Only release the mic once the capture task is done with it; if the
  // stop above timed out, mic.end() would race the capture task's read.
  if (!isRecording()) engine().mic.end();
}

}  // namespace sam
#endif  // SAMOS_PRODUCT
