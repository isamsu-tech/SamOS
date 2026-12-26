#include "SamData.h"

#include <Arduino.h>
#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "ZhConvert.h"
#include "ZhuyinIme.h"
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

namespace sam {
namespace {

constexpr size_t kZhuyinMaxBytes = 4u * 1024 * 1024;
constexpr size_t kZhTableMaxBytes = 8u * 1024 * 1024;

void* psramAlloc(size_t bytes) {
#ifdef ESP_PLATFORM
  void* p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (p) return p;
#endif
  return malloc(bytes);
}

}  // namespace

const char* const kZhuyinPaths[] = {"/samos/zhuyin.tsv", "/.kiikoread/zhuyin.tsv", "/zhuyin.tsv"};
const size_t kZhuyinPathCount = sizeof(kZhuyinPaths) / sizeof(kZhuyinPaths[0]);
const char* const kMoeDictPaths[] = {"/samos/dict/dictionary.bin", "/dict/dictionary.bin"};
const size_t kMoeDictPathCount = sizeof(kMoeDictPaths) / sizeof(kMoeDictPaths[0]);
const char* const kEcdictPaths[] = {"/samos/dict/ecdict.bin", "/dict/ecdict.bin"};
const size_t kEcdictPathCount = sizeof(kEcdictPaths) / sizeof(kEcdictPaths[0]);

char* loadSdFile(const char* path, size_t maxBytes, size_t& sizeOut) {
  sizeOut = 0;
  HalFile file;
  if (!Storage.openFileForRead("SAM", path, file)) return nullptr;
  const uint64_t size = file.fileSize64();
  if (size == 0 || size > maxBytes) return nullptr;
  char* buffer = static_cast<char*>(psramAlloc(static_cast<size_t>(size) + 1));
  if (!buffer) return nullptr;
  size_t readTotal = 0;
  while (readTotal < size) {
    // v3.30: chunked reads -- a single 1.5 MB read of zhuyin.tsv could
    // fail/short-read on SD, leaving the lexicon "not installed".
    const size_t want = std::min<size_t>(16384, static_cast<size_t>(size) - readTotal);
    const int chunk = file.read(buffer + readTotal, want);
    if (chunk <= 0) {
      free(buffer);
      return nullptr;
    }
    readTotal += static_cast<size_t>(chunk);
  }
  buffer[size] = '\0';
  sizeOut = static_cast<size_t>(size);
  return buffer;
}

char* loadFirstSdFile(const char* const* paths, size_t pathCount, size_t maxBytes, size_t& sizeOut) {
  for (size_t i = 0; i < pathCount; ++i) {
    if (char* buffer = loadSdFile(paths[i], maxBytes, sizeOut)) return buffer;
  }
  return nullptr;
}

bool sdFileExists(const char* const* paths, size_t pathCount) {
  for (size_t i = 0; i < pathCount; ++i) {
    if (Storage.exists(paths[i])) return true;
  }
  return false;
}

size_t loadZhuyinLexicon() {
  if (zhuyin_dictionary_loaded()) return zhuyin_dictionary_entries();
  size_t size = 0;
  char* buffer = loadFirstSdFile(kZhuyinPaths, kZhuyinPathCount, kZhuyinMaxBytes, size);
  if (!buffer) {
    LOG_ERR("SAM", "Zhuyin lexicon not loaded from /samos/zhuyin.tsv (compat paths tried)");
    return 0;
  }
  if (!zhuyin_load_dictionary_buffer(buffer, size)) return 0;  // buffer freed by engine on failure
  LOG_INF("SAM", "Zhuyin lexicon: %u entries", static_cast<unsigned>(zhuyin_dictionary_entries()));
  return zhuyin_dictionary_entries();
}

int loadZhConvertTables() {
  static bool attempted = false;
  if (attempted) return -1;  // already loaded (or absent); keep current tables
  attempted = true;
  struct TableFile {
    zh_convert_table_t table;
    const char* samosPath;
    const char* compatPath;
  };
  static const TableFile kTables[] = {
      {ZH_TABLE_S2T_CHARS, "/samos/zhconvert/s2t_chars.txt", "/zhconvert/s2t_chars.txt"},
      {ZH_TABLE_S2T_PHRASES, "/samos/zhconvert/s2t_phrases.txt", "/zhconvert/s2t_phrases.txt"},
      {ZH_TABLE_T2S_CHARS, "/samos/zhconvert/t2s_chars.txt", "/zhconvert/t2s_chars.txt"},
      {ZH_TABLE_T2S_PHRASES, "/samos/zhconvert/t2s_phrases.txt", "/zhconvert/t2s_phrases.txt"},
  };
  int loaded = 0;
  for (const auto& entry : kTables) {
    const char* paths[] = {entry.samosPath, entry.compatPath};
    size_t size = 0;
    char* buffer = loadFirstSdFile(paths, 2, kZhTableMaxBytes, size);
    if (buffer && zh_convert_load_table(entry.table, buffer, size)) ++loaded;
  }
  if (loaded) LOG_INF("SAM", "ZhConvert SD tables: %d/4", loaded);
  return loaded;
}

std::string convertForDisplay(std::string text, const uint8_t mode) {
  if (mode == 0 || text.empty()) return text;
  loadZhConvertTables();
  // In-place conversion only applies equal-byte-length replacements
  // (Han -> Han is 3 -> 3 bytes), which covers chapter titles.
  zh_convert_utf8_inplace(text.data(), text.size(), static_cast<zh_convert_mode_t>(mode % 3));
  return text;
}

uint32_t nowUnix() {
  const time_t now = time(nullptr);
  return now > 0 ? static_cast<uint32_t>(now) : 0;
}

// ---- Dictionary (KDICT) -------------------------------------------------
namespace {

// KDICT001: 32-byte header (magic, version, count, indexOffset,
// dataOffset), index of {u32 recordOffset, u16 headLen, u16 pad} sorted
// by headword UTF-8 bytes, records of u16 lengths + UTF-8 fields
// (head, reading, pos, definition). Shipped packs (verified on the
// SD pack files): indexOffset = 32, dataOffset = 32 + count*8, and
// the records are packed sequentially from dataOffset to EOF in
// index order (recordOffsets strictly increasing), so a full scan
// is one sequential stream, no per-record seeks.
struct Kdict {
  HalFile file;
  uint32_t count = 0;
  uint32_t indexOffset = 0;
  uint32_t dataOffset = 0;
  uint64_t fileSize = 0;
  bool open = false;
};

uint32_t read32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
uint16_t read16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

bool kdictOpen(const char* const* paths, size_t pathCount, Kdict& dict) {
  for (size_t i = 0; i < pathCount; ++i) {
    if (!Storage.openFileForRead("SAM", paths[i], dict.file)) continue;
    uint8_t header[32];
    if (dict.file.read(header, sizeof(header)) == static_cast<int>(sizeof(header)) &&
        memcmp(header, "KDICT001", 8) == 0 && (read32(header + 8) == 1 || read32(header + 8) == 2)) {
      dict.count = read32(header + 12);
      dict.indexOffset = read32(header + 16);
      dict.dataOffset = read32(header + 20);
      dict.fileSize = dict.file.fileSize64();
      if (dict.indexOffset >= 32 && dict.count > 0) {
        dict.open = true;
        return true;
      }
    }
    dict.file.close();
  }
  return false;
}

// Reads only the headword of one record for binary-search comparison.
bool kdictHeadAt(Kdict& dict, uint32_t index, char* head, size_t headCap, size_t& headLen, uint32_t& recordOffset) {
  uint8_t indexEntry[8];
  if (!dict.file.seek(dict.indexOffset + index * 8) ||
      dict.file.read(indexEntry, sizeof(indexEntry)) != static_cast<int>(sizeof(indexEntry))) {
    return false;
  }
  recordOffset = read32(indexEntry);
  headLen = read16(indexEntry + 4);
  if (headLen == 0 || headLen >= headCap) return false;
  uint8_t lengths[8];
  if (!dict.file.seek(recordOffset) || dict.file.read(lengths, sizeof(lengths)) != static_cast<int>(sizeof(lengths)) ||
      read16(lengths) != headLen) {
    return false;
  }
  if (dict.file.read(head, headLen) != static_cast<int>(headLen)) return false;
  head[headLen] = '\0';
  return true;
}

bool kdictReadRecord(Kdict& dict, uint32_t recordOffset, DictEntry& out) {
  uint8_t lengths[8];
  if (!dict.file.seek(recordOffset) || dict.file.read(lengths, sizeof(lengths)) != static_cast<int>(sizeof(lengths))) {
    return false;
  }
  const uint16_t lens[4] = {read16(lengths), read16(lengths + 2), read16(lengths + 4), read16(lengths + 6)};
  if (lens[0] > 255 || lens[1] > 511 || lens[2] > 127 || lens[3] > 8191) return false;
  std::string* fields[4] = {&out.head, &out.reading, &out.pos, &out.definition};
  for (int i = 0; i < 4; ++i) {
    fields[i]->assign(lens[i], '\0');
    if (lens[i] && dict.file.read(fields[i]->data(), lens[i]) != lens[i]) return false;
  }
  return true;
}

int compareHead(const char* a, size_t aLen, const std::string& b) {
  const size_t n = std::min(aLen, b.size());
  const int c = memcmp(a, b.data(), n);
  if (c != 0) return c;
  if (aLen == b.size()) return 0;
  return aLen < b.size() ? -1 : 1;
}

bool kdictLookup(Kdict& dict, const std::string& word, DictEntry& out) {
  char head[256];
  uint32_t low = 0;
  uint32_t high = dict.count;
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    size_t headLen = 0;
    uint32_t recordOffset = 0;
    if (!kdictHeadAt(dict, middle, head, sizeof(head), headLen, recordOffset)) return false;
    const int cmp = compareHead(head, headLen, word);
    if (cmp == 0) return kdictReadRecord(dict, recordOffset, out);
    if (cmp < 0) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return false;
}

// ---- ECDICT reverse lookup (Chinese -> English) -------------------------
// ecdict.bin records: head = English, reading = IPA, pos, definition =
// Traditional glosses, senses separated by '；', glosses by ',' (see
// licenses/samos/NOTICE-ecdict.md). A gloss segment equal to the query
// is a translation of it; a segment merely containing the query
// (自動測試系統 for 測試) is a weaker signal. Host-checked against the
// shipped pack: 測試 -> test, testing; 電腦 -> computer; 學習 ->
// learn, study; 時間 -> time, hour.
bool containsBytes(const char* haystack, size_t haystackLen, const std::string& needle) {
  if (needle.empty() || needle.size() > haystackLen) return false;
  for (size_t i = 0; i + needle.size() <= haystackLen; ++i) {
    if (memcmp(haystack + i, needle.data(), needle.size()) == 0) return true;
  }
  return false;
}

// Length of the gloss delimiter at p (',' ';' or the UTF-8 forms
// ，；、), 0 when p is not a delimiter.
size_t glossDelimiterLen(const char* p, size_t remaining) {
  if (remaining == 0) return 0;
  if (p[0] == ',' || p[0] == ';') return 1;
  if (remaining >= 3) {
    const auto* u = reinterpret_cast<const unsigned char*>(p);
    if (u[0] == 0xEF && u[1] == 0xBC && (u[2] == 0x8C || u[2] == 0x9B)) return 3;  // ，；
    if (u[0] == 0xE3 && u[1] == 0x80 && u[2] == 0x81) return 3;                    // 、
  }
  return 0;
}

// Trims one gloss segment in place (by adjusting begin/end) and strips
// the leading domain tag / part-of-speech prefix ECDICT carries
// ("[計] 計算機", "n. 測試", "vt. 學習") so an exact-gloss comparison
// sees the gloss itself.
void cleanGlossSegment(const char* def, size_t& begin, size_t& end) {
  for (int pass = 0; pass < 3; ++pass) {
    while (begin < end && (def[begin] == ' ' || def[begin] == '\t')) ++begin;
    while (end > begin && (def[end - 1] == ' ' || def[end - 1] == '\t')) --end;
    if (begin < end && def[begin] == '[') {
      size_t close = begin + 1;
      while (close < end && def[close] != ']') ++close;
      if (close < end) {
        begin = close + 1;
        continue;
      }
    }
    // Part-of-speech prefix: [a-z./]+ '.' followed by a space, within
    // the first bytes of the segment ("n./vt./vi. 學習").
    size_t i = begin;
    while (i < end && i - begin < 16 &&
           ((def[i] >= 'a' && def[i] <= 'z') || def[i] == '.' || def[i] == '/')) {
      ++i;
    }
    if (i > begin && i < end && def[i] == ' ' && def[i - 1] == '.') {
      begin = i + 1;
      continue;
    }
    break;
  }
  while (begin < end && (def[begin] == ' ' || def[begin] == '\t')) ++begin;
  while (end > begin && (def[end - 1] == ' ' || def[end - 1] == '\t')) --end;
}

int reverseScore(const char* def, size_t defLen, const std::string& query, size_t headLen,
                 size_t readingLen) {
  int best = -1000000;
  size_t segmentBegin = 0;
  int segmentIndex = 0;
  for (size_t pos = 0; pos <= defLen; ++pos) {
    const size_t delim = pos < defLen ? glossDelimiterLen(def + pos, defLen - pos) : 1;
    if (delim == 0) continue;
    size_t begin = segmentBegin;
    size_t end = pos;
    cleanGlossSegment(def, begin, end);
    const size_t segLen = end - begin;
    int score = -1000000;
    if (segLen == query.size() && memcmp(def + begin, query.data(), segLen) == 0) {
      score = 1000 - segmentIndex * 8;
    } else if (segLen > query.size() &&
               (memcmp(def + begin, query.data(), query.size()) == 0 ||
                memcmp(def + end - query.size(), query.data(), query.size()) == 0)) {
      score = 700 - segmentIndex * 8 - static_cast<int>(segLen - query.size());
    } else if (containsBytes(def + begin, segLen, query)) {
      score = 400 - segmentIndex * 8 - static_cast<int>(segLen - query.size()) * 2;
    }
    if (score > best) best = score;
    segmentBegin = pos + delim;
    ++segmentIndex;
    pos += delim - 1;
  }
  if (best == -1000000) best = 100;  // substring hit spanning a delimiter
  if (headLen <= 2) best -= 120;     // abbreviation headwords (t, st, tp)
  best -= static_cast<int>(std::min<size_t>(headLen, 16)) * 3;
  best -= static_cast<int>(std::min<size_t>(defLen / 24, 20));
  if (readingLen == 0) best -= 25;  // no IPA: usually an abbreviation entry
  return best;
}

// Small built-in fallback (self-written definitions, from SamReader)
// so the dictionary still answers common words without the SD pack.
struct BuiltinEntry {
  const char* head;
  const char* reading;
  const char* pos;
  const char* definition;
};
#include "SamBuiltinDict.inc"

bool builtinLookup(const std::string& word, DictEntry& out) {
  for (const auto& entry : kBuiltinDict) {
    if (word == entry.head) {
      out.head = entry.head;
      out.reading = entry.reading;
      out.pos = entry.pos;
      out.definition = entry.definition;
      out.english = false;
      out.fromBuiltin = true;
      return true;
    }
  }
  return false;
}

}  // namespace

bool SamDict::isEnglishWord(const std::string& word) {
  for (const unsigned char c : word) {
    if (c >= 0x80) return false;
  }
  return !word.empty();
}

bool SamDict::sdDataAvailable() {
  return sdFileExists(kMoeDictPaths, kMoeDictPathCount) || sdFileExists(kEcdictPaths, kEcdictPathCount);
}

bool SamDict::lookup(const std::string& rawWord, DictEntry& out) {
  std::string word = rawWord;
  // Trim ASCII spaces.
  const size_t first = word.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return false;
  const size_t last = word.find_last_not_of(" \t\r\n");
  word = word.substr(first, last - first + 1);
  out = DictEntry{};
  if (isEnglishWord(word)) {
    for (auto& c : word) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    Kdict dict;
    if (kdictOpen(kEcdictPaths, kEcdictPathCount, dict) && kdictLookup(dict, word, out)) {
      out.english = true;
      return true;
    }
    return false;
  }
  Kdict dict;
  if (kdictOpen(kMoeDictPaths, kMoeDictPathCount, dict)) {
    // Exact match, then longest UTF-8 prefix (a phrase query still
    // lands on its first word instead of nothing).
    std::string candidate = word;
    while (!candidate.empty()) {
      if (kdictLookup(dict, candidate, out)) return true;
      size_t cut = candidate.size() - 1;
      while (cut > 0 && (static_cast<unsigned char>(candidate[cut]) & 0xC0) == 0x80) --cut;
      candidate.resize(cut);
    }
    return false;
  }
  std::string candidate = word;
  while (!candidate.empty()) {
    if (builtinLookup(candidate, out)) return true;
    size_t cut = candidate.size() - 1;
    while (cut > 0 && (static_cast<unsigned char>(candidate[cut]) & 0xC0) == 0x80) --cut;
    candidate.resize(cut);
  }
  return false;
}

size_t SamDict::lookupEnglishForChinese(const std::string& chinese, std::vector<DictEntry>& out,
                                        size_t maxResults, ReverseStatus* status) {
  out.clear();
  if (status) *status = ReverseStatus::NoMatch;
  if (chinese.empty() || maxResults == 0 || isEnglishWord(chinese)) return 0;
  const unsigned long startedMs = millis();
  // Stream the records sequentially from dataOffset instead of loading
  // the whole 4.2 MB pack into one contiguous PSRAM block (v3.50):
  // that allocation silently failed whenever the largest free PSRAM
  // block was smaller than the pack -- the normal state after the
  // Zhuyin keyboard (its ~4 MB lexicon was just released, leaving
  // holes) with ZhConvert tables / TTF prefix / glyph arena resident
  // -- and the caller appended nothing, so a Chinese lookup showed
  // only the Chinese definition. One 32 KB buffer, ~130 sequential
  // SD reads, nothing held after return.
  Kdict dict;
  if (!kdictOpen(kEcdictPaths, kEcdictPathCount, dict)) {
    const bool present = sdFileExists(kEcdictPaths, kEcdictPathCount);
    if (status) *status = present ? ReverseStatus::PackUnreadable : ReverseStatus::PackMissing;
    LOG_ERR("SAM", "ECDICT reverse '%s': pack %s", chinese.c_str(),
            present ? "present but unreadable" : "not found on SD");
    return 0;
  }
  if (dict.count > 200000 || dict.dataOffset < 32 ||
      static_cast<uint64_t>(dict.dataOffset) >= dict.fileSize ||
      static_cast<uint64_t>(dict.indexOffset) + static_cast<uint64_t>(dict.count) * 8 >
          dict.fileSize) {
    if (status) *status = ReverseStatus::PackUnreadable;
    LOG_ERR("SAM", "ECDICT reverse '%s': implausible header count=%u index=%u data=%u size=%llu",
            chinese.c_str(), static_cast<unsigned>(dict.count),
            static_cast<unsigned>(dict.indexOffset), static_cast<unsigned>(dict.dataOffset),
            static_cast<unsigned long long>(dict.fileSize));
    return 0;
  }
  struct StreamReader {
    HalFile& file;
    char* buffer;
    size_t capacity;
    size_t pos = 0;
    size_t filled = 0;
    bool readExact(char* dst, size_t want) {
      while (want > 0) {
        if (pos == filled) {
          const int chunk = file.read(buffer, capacity);
          if (chunk <= 0) return false;
          filled = static_cast<size_t>(chunk);
          pos = 0;
        }
        const size_t take = std::min(want, filled - pos);
        memcpy(dst, buffer + pos, take);
        pos += take;
        dst += take;
        want -= take;
      }
      return true;
    }
  };
  constexpr size_t kStreamBytes = 32u * 1024;
  char* streamBuffer = static_cast<char*>(psramAlloc(kStreamBytes));
  if (!streamBuffer || !dict.file.seek(dict.dataOffset)) {
    free(streamBuffer);
    if (status) *status = ReverseStatus::PackUnreadable;
    LOG_ERR("SAM", "ECDICT reverse '%s': stream setup failed", chinese.c_str());
    return 0;
  }
  StreamReader reader{dict.file, streamBuffer, kStreamBytes};
  struct Scored {
    int score;
    DictEntry entry;
  };
  std::vector<Scored> best;
  best.reserve(maxResults);
  uint32_t hits = 0;
  uint32_t scanned = 0;
  bool truncated = false;
  std::string fields[4];
  for (uint32_t i = 0; i < dict.count; ++i) {
    uint8_t lengths[8];
    if (!reader.readExact(reinterpret_cast<char*>(lengths), sizeof(lengths))) {
      truncated = true;
      break;
    }
    const uint16_t lens[4] = {read16(lengths), read16(lengths + 2), read16(lengths + 4),
                              read16(lengths + 6)};
    if (lens[0] == 0 || lens[0] > 255 || lens[1] > 511 || lens[2] > 127 || lens[3] > 8191) {
      truncated = true;  // desync: not the packed layout this scan assumes
      break;
    }
    bool ok = true;
    for (int f = 0; f < 4 && ok; ++f) {
      fields[f].assign(lens[f], '\0');
      ok = lens[f] == 0 || reader.readExact(fields[f].data(), lens[f]);
    }
    if (!ok) {
      truncated = true;
      break;
    }
    ++scanned;
    if (!containsBytes(fields[3].data(), fields[3].size(), chinese)) continue;
    ++hits;
    const int score = reverseScore(fields[3].data(), fields[3].size(), chinese, lens[0], lens[1]);
    if (best.size() == maxResults && score < best.back().score) continue;
    DictEntry entry;
    entry.head = fields[0];
    entry.reading = fields[1];
    entry.pos = fields[2];
    entry.definition = fields[3];
    entry.english = true;
    // Insert keeping score descending, headword ascending on ties
    // (records are in headword order, so ties stay stable).
    size_t at = 0;
    while (at < best.size() &&
           (best[at].score > score || (best[at].score == score && best[at].entry.head < entry.head))) {
      ++at;
    }
    if (at < maxResults) {
      best.insert(best.begin() + static_cast<long>(at), Scored{score, std::move(entry)});
      if (best.size() > maxResults) best.pop_back();
    }
  }
  free(streamBuffer);
  out.reserve(best.size());
  for (auto& scored : best) out.push_back(std::move(scored.entry));
  if (status) {
    *status = !out.empty() ? ReverseStatus::Ok
              : truncated  ? ReverseStatus::PackUnreadable
                           : ReverseStatus::NoMatch;
  }
  LOG_INF("SAM", "ECDICT reverse '%s': scanned %u/%u, %u gloss hits, %u shown, %lu ms%s",
          chinese.c_str(), static_cast<unsigned>(scanned), static_cast<unsigned>(dict.count),
          static_cast<unsigned>(hits), static_cast<unsigned>(out.size()),
          static_cast<unsigned long>(millis() - startedMs), truncated ? " (truncated)" : "");
  return out.size();
}

// ---- Pronunciation pack (KPRON001) --------------------------------------
// 32-byte header (magic, version, count, indexOffset, reserved...),
// index of {u32 headOffset, u32 clipOffset, u32 clipLen, u16 headLen,
// u16 pad} sorted by headword bytes, headword blob, then MP3 clips.
// All offsets are absolute file offsets. Same streaming binary search
// as KDICT: one index+head read per probe, nothing held in RAM.
namespace {

const char* const kPronPaths[] = {"/samos/dict/pronunciation.bin", "/dict/pronunciation.bin"};
constexpr size_t kPronPathCount = sizeof(kPronPaths) / sizeof(kPronPaths[0]);
constexpr const char* kPronTempPath = "/samos/dict/pron_tmp.mp3";
constexpr uint32_t kPronMaxClipBytes = 256u * 1024;  // sanity bound per clip

struct PronPack {
  HalFile file;
  uint32_t count = 0;
  uint32_t indexOffset = 0;
  uint64_t fileSize = 0;
  bool open = false;
};

// logFailure is set only on an actual play attempt: has() probes this
// for UI state and must not spam the log when no pack is installed.
bool pronOpen(PronPack& pack, bool logFailure = false) {
  bool sawFile = false;
  for (size_t i = 0; i < kPronPathCount; ++i) {
    if (!Storage.openFileForRead("SAM", kPronPaths[i], pack.file)) continue;
    sawFile = true;
    uint8_t header[32];
    if (pack.file.read(header, sizeof(header)) == static_cast<int>(sizeof(header)) &&
        memcmp(header, "KPRON001", 8) == 0 && read32(header + 8) == 1) {
      pack.count = read32(header + 12);
      pack.indexOffset = read32(header + 16);
      pack.fileSize = pack.file.fileSize64();
      // A truncated/corrupt pack (bad copy, half-written card) must
      // read as "not installed", never drive seeks/reads past EOF:
      // the whole index has to fit inside the file.
      const uint64_t indexEnd = static_cast<uint64_t>(pack.indexOffset) + static_cast<uint64_t>(pack.count) * 16;
      if (pack.indexOffset >= 32 && pack.count > 0 && pack.count <= 1000000 && indexEnd <= pack.fileSize) {
        pack.open = true;
        return true;
      }
      LOG_ERR("SAM", "Pronunciation pack header implausible (count=%u index=%u size=%llu)",
              static_cast<unsigned>(pack.count), static_cast<unsigned>(pack.indexOffset),
              static_cast<unsigned long long>(pack.fileSize));
    }
    pack.file.close();
  }
  if (logFailure) {
    LOG_ERR("SAM", sawFile ? "Pronunciation pack present but unreadable/corrupt"
                           : "Pronunciation pack not found on SD");
  }
  return false;
}

// Binary search; on a hit clipOffset/clipLen locate the MP3 clip.
bool pronFind(PronPack& pack, const std::string& head, uint32_t& clipOffset, uint32_t& clipLen) {
  char candidate[128];
  uint32_t low = 0;
  uint32_t high = pack.count;
  while (low < high) {
    const uint32_t middle = low + (high - low) / 2;
    uint8_t entry[16];
    if (!pack.file.seek(pack.indexOffset + middle * 16) ||
        pack.file.read(entry, sizeof(entry)) != static_cast<int>(sizeof(entry))) {
      return false;
    }
    const uint32_t headOffset = read32(entry);
    const uint16_t headLen = read16(entry + 12);
    if (headLen == 0 || headLen >= sizeof(candidate)) return false;
    if (static_cast<uint64_t>(headOffset) + headLen > pack.fileSize) return false;
    if (!pack.file.seek(headOffset) || pack.file.read(candidate, headLen) != headLen) return false;
    const int cmp = compareHead(candidate, headLen, head);
    if (cmp == 0) {
      clipOffset = read32(entry + 4);
      clipLen = read32(entry + 8);
      return clipLen > 0 && clipLen <= kPronMaxClipBytes &&
             static_cast<uint64_t>(clipOffset) + clipLen <= pack.fileSize;
    }
    if (cmp < 0) {
      low = middle + 1;
    } else {
      high = middle;
    }
  }
  return false;
}

}  // namespace

bool SamPron::packAvailable() { return sdFileExists(kPronPaths, kPronPathCount); }

namespace {

// Pack headwords are lowercase; callers pass dictionary/vocab heads,
// but normalize anyway so a capitalized entry still finds its clip.
std::string pronKey(const std::string& head) {
  std::string key = head;
  for (auto& c : key) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return key;
}

}  // namespace

bool SamPron::has(const std::string& head) {
  if (head.empty() || !SamDict::isEnglishWord(head)) return false;
  PronPack pack;
  if (!pronOpen(pack)) return false;
  uint32_t clipOffset = 0;
  uint32_t clipLen = 0;
  return pronFind(pack, pronKey(head), clipOffset, clipLen);
}

std::string SamPron::extractToTemp(const std::string& head) {
  if (head.empty() || !SamDict::isEnglishWord(head)) return "";
  PronPack pack;
  if (!pronOpen(pack, /*logFailure=*/true)) return "";
  uint32_t clipOffset = 0;
  uint32_t clipLen = 0;
  if (!pronFind(pack, pronKey(head), clipOffset, clipLen)) {
    LOG_ERR("SAM", "No pronunciation clip for %s", head.c_str());
    return "";
  }
  // Verify the clip really starts with an MPEG audio frame sync
  // before handing it to the decoder: a corrupt pack then shows
  // "playback failed" instead of feeding junk to minimp3.
  uint8_t sync[4];
  if (clipLen < sizeof(sync) || !pack.file.seek(clipOffset) ||
      pack.file.read(sync, sizeof(sync)) != static_cast<int>(sizeof(sync)) || sync[0] != 0xFF ||
      (sync[1] & 0xE0) != 0xE0 || (sync[1] & 0x06) == 0 || (sync[2] & 0xF0) == 0 || (sync[2] & 0xF0) == 0xF0 ||
      (sync[2] & 0x0C) == 0x0C) {
    LOG_ERR("SAM", "Pronunciation clip for %s is not MP3 data", head.c_str());
    return "";
  }
  Storage.ensureDirectoryExists("/samos");
  Storage.ensureDirectoryExists("/samos/dict");
  HalFile out;
  if (!Storage.openFileForWrite("SAM", kPronTempPath, out)) return "";
  // Copy through a small stack buffer: clips are ~2 KB, so this is a
  // handful of SD reads and no heap allocation (AGENTS.md rule 1).
  uint8_t buffer[512];
  uint32_t remaining = clipLen;
  bool ok = pack.file.seek(clipOffset);
  while (ok && remaining > 0) {
    const size_t want = std::min<size_t>(remaining, sizeof(buffer));
    if (pack.file.read(buffer, want) != static_cast<int>(want) ||
        out.write(buffer, want) != want) {
      ok = false;
      break;
    }
    remaining -= static_cast<uint32_t>(want);
  }
  out.flush();
  if (!out.close()) ok = false;
  if (!ok) {
    Storage.remove(kPronTempPath);
    LOG_ERR("SAM", "Pronunciation extract failed for %s", head.c_str());
    return "";
  }
  return kPronTempPath;
}

// ---- Vocabulary book ----------------------------------------------------
namespace {

constexpr const char* kVocabPath = "/samos/vocab.tsv";
constexpr const char* kVocabTmpPath = "/samos/vocab.tsv.tmp";

std::string escapeField(const std::string& field) {
  std::string out;
  out.reserve(field.size());
  for (const char c : field) {
    if (c == '\t') {
      out += "\\t";
    } else if (c == '\n') {
      out += "\\n";
    } else if (c == '\\') {
      out += "\\\\";
    } else {
      out += c;
    }
  }
  return out;
}

std::string unescapeField(const std::string& field) {
  std::string out;
  out.reserve(field.size());
  for (size_t i = 0; i < field.size(); ++i) {
    if (field[i] == '\\' && i + 1 < field.size()) {
      const char next = field[++i];
      out += next == 't' ? '\t' : next == 'n' ? '\n' : next;
    } else {
      out += field[i];
    }
  }
  return out;
}

}  // namespace

bool SamVocab::load() {
  entries_.clear();
  dirty_ = false;
  size_t size = 0;
  // First run: no vocabulary file yet is normal, not an error.
  if (!Storage.exists(kVocabPath)) return true;
  char* buffer = loadSdFile(kVocabPath, 4u * 1024 * 1024, size);
  if (!buffer) return false;
  const std::string text(buffer, size);
  free(buffer);
  size_t pos = 0;
  while (pos < text.size() && entries_.size() < kMaxEntries) {
    size_t lineEnd = text.find('\n', pos);
    if (lineEnd == std::string::npos) lineEnd = text.size();
    const std::string line = text.substr(pos, lineEnd - pos);
    pos = lineEnd + 1;
    if (line.empty()) continue;
    std::string fields[6];
    size_t fieldPos = 0;
    for (int i = 0; i < 6; ++i) {
      const size_t tab = i < 5 ? line.find('\t', fieldPos) : std::string::npos;
      fields[i] = line.substr(fieldPos, tab == std::string::npos ? std::string::npos : tab - fieldPos);
      if (tab == std::string::npos) break;
      fieldPos = tab + 1;
    }
    if (fields[0].empty()) continue;
    VocabEntry entry;
    entry.head = unescapeField(fields[0]);
    entry.reading = unescapeField(fields[1]);
    entry.definition = unescapeField(fields[2]);
    entry.addedUnix = static_cast<uint32_t>(strtoul(fields[3].c_str(), nullptr, 10));
    entry.reviewCount = static_cast<uint32_t>(strtoul(fields[4].c_str(), nullptr, 10));
    entry.lastReviewUnix = static_cast<uint32_t>(strtoul(fields[5].c_str(), nullptr, 10));
    entries_.push_back(std::move(entry));
  }
  return true;
}

bool SamVocab::save() const {
  Storage.ensureDirectoryExists("/samos");
  HalFile file;
  if (!Storage.openFileForWrite("SAM", kVocabTmpPath, file)) return false;
  bool ok = true;
  for (const auto& entry : entries_) {
    const std::string line = escapeField(entry.head) + "\t" + escapeField(entry.reading) + "\t" +
                             escapeField(entry.definition) + "\t" + std::to_string(entry.addedUnix) + "\t" +
                             std::to_string(entry.reviewCount) + "\t" + std::to_string(entry.lastReviewUnix) + "\n";
    if (file.write(line.data(), line.size()) != line.size()) {
      ok = false;
      break;
    }
  }
  file.flush();
  file.close();
  if (!ok) {
    Storage.remove(kVocabTmpPath);
    return false;
  }
  return Storage.replaceFile(kVocabTmpPath, kVocabPath);
}

bool SamVocab::contains(const std::string& head) const {
  for (const auto& entry : entries_) {
    if (entry.head == head) return true;
  }
  return false;
}

bool SamVocab::add(const DictEntry& entry, uint32_t nowUnixValue) {
  if (entry.head.empty() || contains(entry.head) || entries_.size() >= kMaxEntries) return false;
  VocabEntry vocab;
  vocab.head = entry.head;
  vocab.reading = entry.reading;
  vocab.definition = entry.definition;
  vocab.addedUnix = nowUnixValue;
  entries_.push_back(std::move(vocab));
  dirty_ = true;
  return true;
}

bool SamVocab::removeAt(size_t index) {
  if (index >= entries_.size()) return false;
  entries_.erase(entries_.begin() + static_cast<long>(index));
  dirty_ = true;
  return true;
}

void SamVocab::markReviewed(size_t index, uint32_t nowUnixValue) {
  if (index >= entries_.size()) return;
  entries_[index].reviewCount++;
  entries_[index].lastReviewUnix = nowUnixValue;
  dirty_ = true;
}

int SamVocab::reviewNextIndex() const {
  int best = -1;
  for (size_t i = 0; i < entries_.size(); ++i) {
    if (best < 0) {
      best = static_cast<int>(i);
      continue;
    }
    const VocabEntry& candidate = entries_[i];
    const VocabEntry& current = entries_[static_cast<size_t>(best)];
    const bool candidateFresh = candidate.reviewCount == 0;
    const bool currentFresh = current.reviewCount == 0;
    bool better = false;
    if (candidateFresh != currentFresh) {
      better = candidateFresh;
    } else if (candidate.lastReviewUnix != current.lastReviewUnix) {
      better = candidate.lastReviewUnix < current.lastReviewUnix;
    } else if (candidate.reviewCount != current.reviewCount) {
      better = candidate.reviewCount < current.reviewCount;
    } else {
      better = candidate.addedUnix < current.addedUnix;
    }
    if (better) best = static_cast<int>(i);
  }
  return best;
}

}  // namespace sam
