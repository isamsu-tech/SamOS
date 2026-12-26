#pragma once
// SamOS stage 4 data layer: SD data-pack paths, KDICT dictionary lookup
// (MOE Mandarin + ECDICT English-Chinese) and the vocabulary book.
//
// Data pack layout on the SD card (see files/SDPACK-README.md in the
// SamOS goal): /samos/zhuyin.tsv, /samos/dict/*.bin,
// /samos/zhconvert/*.txt. SamReader-era locations (/.kiikoread/,
// /dict/, /zhconvert/, SD root) are accepted as fallbacks so an
// existing SamReader card works unchanged.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sam {

// Reads a whole SD file into a PSRAM buffer (malloc/heap_caps; caller
// frees with free()). Returns nullptr when missing/oversized/OOM.
// The buffer has one extra writable NUL byte at buffer[size].
char* loadSdFile(const char* path, size_t maxBytes, size_t& sizeOut);
// First existing path wins; nullptr when none load.
char* loadFirstSdFile(const char* const* paths, size_t pathCount, size_t maxBytes, size_t& sizeOut);
bool sdFileExists(const char* const* paths, size_t pathCount);

extern const char* const kZhuyinPaths[];
extern const size_t kZhuyinPathCount;
extern const char* const kMoeDictPaths[];
extern const size_t kMoeDictPathCount;
extern const char* const kEcdictPaths[];
extern const size_t kEcdictPathCount;

// Loads the Zhuyin lexicon into the ZhuyinIme engine when present.
// Returns entry count, 0 when only the built-in table is available.
size_t loadZhuyinLexicon();

// Loads OpenCC tables into the ZhConvert engine (each table optional;
// built-in tables remain for missing files). Returns tables loaded 0-4.
int loadZhConvertTables();

// Display-layer Simplified/Traditional conversion for short strings that
// are not book body text (v3.3: chapter titles in the reader bottom bar
// and the chapter list followed neither display mode). mode is
// CrossPointSettings::samZhConvertMode (0 original, 1 Traditional,
// 2 Simplified); 0 returns the text unchanged. Loads the SD OpenCC
// tables on first use, like the reader body path.
std::string convertForDisplay(std::string text, uint8_t mode);

struct DictEntry {
  std::string head;
  std::string reading;  // Zhuyin for Chinese, IPA for English
  std::string pos;
  std::string definition;
  bool english = false;
  bool fromBuiltin = false;
  // Chinese query with no MOE entry, answered from the ECDICT reverse
  // lookup alone (head is the query, definition is the English list).
  bool reverseOnly = false;
};

// Streaming KDICT lookup: binary search over the on-card index, one
// record read per probe, nothing held in RAM between lookups.
class SamDict {
 public:
  // True when at least one SD dictionary file is present.
  static bool sdDataAvailable();
  // Auto-detects Chinese vs English (any non-ASCII byte -> Chinese).
  // Chinese falls back to the longest matching prefix; English is
  // lowercased. Falls back to a small built-in table without SD data.
  static bool lookup(const std::string& word, DictEntry& out);
  static bool isEnglishWord(const std::string& word);
  // Chinese -> English reverse lookup over the existing ECDICT pack
  // (no new SD data): ecdict.bin definitions are Traditional Chinese
  // glosses joined by ','/';', so a Chinese query is matched against
  // those glosses and the English headwords returned, best first.
  // Scoring prefers an exact gloss segment (test for 測試) over a
  // segment that merely contains the query (自動測試系統), earlier
  // senses over later ones, and penalises abbreviation-length
  // headwords. The pack is scanned as a stream (records are packed
  // sequentially from the header's dataOffset; see SamData.cpp) with
  // one 32 KB buffer: v3.50 loaded the whole 4.2 MB pack into one
  // contiguous PSRAM block, which silently failed whenever the
  // largest free block was smaller (Zhuyin lexicon just released,
  // ZhConvert tables / TTF prefix / glyph arena resident), so the
  // English section simply never appeared.
  // Returns the number of matches written to out (<= maxResults);
  // 0 when the pack is absent/unreadable or nothing matches, with
  // the reason in *status when given so the UI can say so instead
  // of showing a Chinese-only result with no explanation.
  enum class ReverseStatus { Ok, NoMatch, PackMissing, PackUnreadable };
  static size_t lookupEnglishForChinese(const std::string& chinese, std::vector<DictEntry>& out,
                                        size_t maxResults = 6, ReverseStatus* status = nullptr);
};

// Offline English pronunciation pack (/samos/dict/pronunciation.bin,
// fallback /dict/pronunciation.bin): KPRON001 container of short MP3
// clips (16 kHz mono) synthesized with Piper en_US-ljspeech-medium
// (LJ Speech dataset, public domain; see licenses/samos/
// NOTICE-pronunciation.md). Coverage is the ECDICT headwords ranked in
// the top 20,000 by frequency plus all exam-tagged words (zk/gk/cet4/
// cet6/ielts/toefl); other English words keep the IPA reading only.
// Lookup is a streaming binary search like SamDict; playback extracts
// the clip to a temp MP3 the existing SamAudio path can play, so no
// decoder or RAM cost is added for the pack itself.
class SamPron {
 public:
  // True when a pronunciation pack file is present on the card.
  static bool packAvailable();
  // True when the pack holds a clip for this (lowercase) headword.
  static bool has(const std::string& head);
  // Copies the clip for head to /samos/dict/pron_tmp.mp3 and returns
  // that path; empty string when absent or the copy fails.
  static std::string extractToTemp(const std::string& head);
};

struct VocabEntry {
  std::string head;
  std::string reading;
  std::string definition;
  uint32_t addedUnix = 0;
  uint32_t reviewCount = 0;
  uint32_t lastReviewUnix = 0;
};

// Vocabulary book at /samos/vocab.tsv (same TSV format as SamReader:
// head, reading, definition, added, reviews, lastReview; \t \n \\
// escaped). Saved atomically through a temp file.
class SamVocab {
 public:
  static constexpr size_t kMaxEntries = 5000;
  bool load();
  bool save() const;
  const std::vector<VocabEntry>& entries() const { return entries_; }
  bool contains(const std::string& head) const;
  // Returns false when already present or full. Caller saves.
  bool add(const DictEntry& entry, uint32_t nowUnix);
  bool removeAt(size_t index);
  void markReviewed(size_t index, uint32_t nowUnix);
  // Review order: never reviewed first, then oldest last review,
  // fewest reviews, earliest added. -1 when empty.
  int reviewNextIndex() const;
  bool dirty() const { return dirty_; }
  void clearDirty() { dirty_ = false; }

 private:
  std::vector<VocabEntry> entries_;
  bool dirty_ = false;
};

uint32_t nowUnix();

}  // namespace sam
