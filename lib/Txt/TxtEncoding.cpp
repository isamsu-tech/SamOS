#include "TxtEncoding.h"

#include <algorithm>
#include <cstring>

namespace txt_encoding {
namespace {

bool isGbkLead(const uint8_t value) { return value >= 0x81 && value <= 0xFE; }
bool isGbkTrail(const uint8_t value) { return value >= 0x40 && value <= 0xFE && value != 0x7F; }
bool isBig5Trail(const uint8_t value) { return (value >= 0x40 && value <= 0x7E) || (value >= 0xA1 && value <= 0xFE); }

size_t utf8SequenceLength(const uint8_t lead) {
  if (lead < 0x80) return 1;
  if ((lead & 0xE0) == 0xC0) return 2;
  if ((lead & 0xF0) == 0xE0) return 3;
  if ((lead & 0xF8) == 0xF0) return 4;
  return 0;
}

bool isStrictUtf8(const uint8_t* data, const size_t length, const bool finalChunk, bool& hasCompleteNonAscii) {
  size_t pos = 0;
  while (pos < length) {
    const uint8_t lead = data[pos];
    if (lead < 0x80) {
      pos++;
      continue;
    }
    const size_t sequenceLength = utf8SequenceLength(lead);
    if (sequenceLength == 0) return false;
    if (pos + sequenceLength > length) return !finalChunk;
    for (size_t i = 1; i < sequenceLength; i++) {
      if ((data[pos + i] & 0xC0) != 0x80) return false;
    }
    uint32_t codepoint = lead & ((1U << (7 - sequenceLength)) - 1);
    for (size_t i = 1; i < sequenceLength; i++) {
      codepoint = (codepoint << 6) | (data[pos + i] & 0x3F);
    }
    const bool overlong = (sequenceLength == 2 && codepoint < 0x80) || (sequenceLength == 3 && codepoint < 0x800) ||
                          (sequenceLength == 4 && codepoint < 0x10000);
    if (overlong || (codepoint >= 0xD800 && codepoint <= 0xDFFF) || codepoint > 0x10FFFF) return false;
    hasCompleteNonAscii = true;
    pos += sequenceLength;
  }
  return true;
}

#ifdef ENABLE_CHINESE_VERSION
#include "GbkToUnicodeTable.inc"
#include "TxtEncodingTables.inc"

uint16_t gbkToUnicode(const uint8_t lead, const uint8_t trail) {
  if (!isGbkLead(lead) || !isGbkTrail(trail)) return 0;
  const size_t trailIndex = trail < 0x7F ? trail - 0x40 : trail - 0x41;
  return kGbkToUnicode[(static_cast<size_t>(lead) - 0x81) * 190 + trailIndex];
}

uint16_t big5ToUnicode(const uint8_t lead, const uint8_t trail) {
  if (!isGbkLead(lead) || !isBig5Trail(trail)) return 0;
  const size_t trailIndex = trail <= 0x7E ? trail - 0x40 : 63 + (trail - 0xA1);
  return kBig5ToUnicode[(static_cast<size_t>(lead) - 0x81) * 157 + trailIndex];
}

uint32_t gb18030FourByte(const uint8_t* data) {
  const uint32_t pointer = ((static_cast<uint32_t>(data[0]) - 0x81) * 10 + (data[1] - 0x30)) * 1260 +
                           (static_cast<uint32_t>(data[2]) - 0x81) * 10 + (data[3] - 0x30);
  size_t low = 0;
  size_t high = sizeof(kGb18030Ranges) / sizeof(kGb18030Ranges[0]);
  while (low < high) {
    const size_t middle = (low + high) / 2;
    if (pointer < kGb18030Ranges[middle].pointerStart) {
      high = middle;
    } else if (pointer > kGb18030Ranges[middle].pointerEnd) {
      low = middle + 1;
    } else {
      return kGb18030Ranges[middle].codepointStart + (pointer - kGb18030Ranges[middle].pointerStart);
    }
  }
  return 0;
}

uint16_t gb18030Extra(const uint8_t lead, const uint8_t trail) {
  for (const auto& extra : kGb18030Extras) {
    if (extra.lead == lead && extra.trail == trail) return extra.codepoint;
  }
  return 0;
}

bool inCommonSet(const uint16_t* set, const size_t count, const uint32_t codepoint) {
  if (codepoint > 0xFFFF) return false;
  return std::binary_search(set, set + count, static_cast<uint16_t>(codepoint));
}
#endif  // ENABLE_CHINESE_VERSION

size_t utf8EncodedLength(const uint32_t codepoint) {
  if (codepoint < 0x80) return 1;
  if (codepoint < 0x800) return 2;
  if (codepoint < 0x10000) return 3;
  return 4;
}

}  // namespace

size_t encodeUtf8(const uint32_t codepoint, uint8_t* output) {
  const uint32_t cp = (codepoint > 0x10FFFF || (codepoint >= 0xD800 && codepoint <= 0xDFFF)) ? 0xFFFD : codepoint;
  switch (utf8EncodedLength(cp)) {
    case 1:
      output[0] = static_cast<uint8_t>(cp);
      return 1;
    case 2:
      output[0] = static_cast<uint8_t>(0xC0 | (cp >> 6));
      output[1] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
      return 2;
    case 3:
      output[0] = static_cast<uint8_t>(0xE0 | (cp >> 12));
      output[1] = static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F));
      output[2] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
      return 3;
    default:
      output[0] = static_cast<uint8_t>(0xF0 | (cp >> 18));
      output[1] = static_cast<uint8_t>(0x80 | ((cp >> 12) & 0x3F));
      output[2] = static_cast<uint8_t>(0x80 | ((cp >> 6) & 0x3F));
      output[3] = static_cast<uint8_t>(0x80 | (cp & 0x3F));
      return 4;
  }
}

DecodeResult decodeOne(const Encoding encoding, const uint8_t* data, const size_t length, const bool finalChunk) {
  if (!data || length == 0) return {0xFFFD, 0, false, !finalChunk};
  const uint8_t first = data[0];
  switch (encoding) {
    case Encoding::Utf16Le:
    case Encoding::Utf16Be: {
      if (length < 2) return {0xFFFD, finalChunk ? size_t{1} : size_t{0}, false, !finalChunk};
      const bool littleEndian = encoding == Encoding::Utf16Le;
      const uint16_t unit = littleEndian ? static_cast<uint16_t>(data[0] | (data[1] << 8))
                                         : static_cast<uint16_t>((data[0] << 8) | data[1]);
      if (unit >= 0xD800 && unit <= 0xDBFF) {
        if (length < 4) return {0xFFFD, finalChunk ? size_t{2} : size_t{0}, false, !finalChunk};
        const uint16_t low = littleEndian ? static_cast<uint16_t>(data[2] | (data[3] << 8))
                                          : static_cast<uint16_t>((data[2] << 8) | data[3]);
        if (low >= 0xDC00 && low <= 0xDFFF) {
          return {0x10000u + ((static_cast<uint32_t>(unit - 0xD800) << 10) | (low - 0xDC00)), 4, true, false};
        }
        return {0xFFFD, 2, false, false};
      }
      if (unit >= 0xDC00 && unit <= 0xDFFF) return {0xFFFD, 2, false, false};
      return {unit, 2, true, false};
    }
    case Encoding::Gbk:
    case Encoding::Gb18030:
    case Encoding::Big5: {
#ifdef ENABLE_CHINESE_VERSION
      if (first < 0x80) return {first, 1, true, false};
      if (!isGbkLead(first)) return {0xFFFD, 1, false, false};
      if (length < 2) return {0xFFFD, finalChunk ? size_t{1} : size_t{0}, false, !finalChunk};
      const uint8_t second = data[1];
      if (encoding != Encoding::Big5 && second >= 0x30 && second <= 0x39) {
        // GB18030 four-byte form.
        if (length < 4) return {0xFFFD, finalChunk ? size_t{1} : size_t{0}, false, !finalChunk};
        if (isGbkLead(data[2]) && data[3] >= 0x30 && data[3] <= 0x39) {
          const uint32_t mapped = gb18030FourByte(data);
          if (mapped != 0) return {mapped, 4, true, false};
        }
        return {0xFFFD, 1, false, false};
      }
      const uint16_t mapped = encoding == Encoding::Big5 ? big5ToUnicode(first, second)
                              : gbkToUnicode(first, second) != 0
                                  ? gbkToUnicode(first, second)
                                  : gb18030Extra(first, second);
      if (mapped != 0) return {mapped, 2, true, false};
      return {0xFFFD, 1, false, false};
#else
      return {first < 0x80 ? first : 0xFFFD, 1, first < 0x80, false};
#endif
    }
    case Encoding::Unknown:
    case Encoding::Utf8:
    default: {
      if (first < 0x80) return {first, 1, true, false};
      const size_t sequenceLength = utf8SequenceLength(first);
      if (sequenceLength == 0) return {0xFFFD, 1, false, false};
      if (length < sequenceLength) return {0xFFFD, finalChunk ? size_t{1} : size_t{0}, false, !finalChunk};
      bool complete = false;
      if (!isStrictUtf8(data, sequenceLength, true, complete)) return {0xFFFD, 1, false, false};
      uint32_t codepoint = first & ((1U << (7 - sequenceLength)) - 1);
      for (size_t i = 1; i < sequenceLength; i++) codepoint = (codepoint << 6) | (data[i] & 0x3F);
      return {codepoint, sequenceLength, true, false};
    }
  }
}

bool isSerializedValueValid(const uint8_t value) { return value <= static_cast<uint8_t>(Encoding::Gb18030); }

bool isSupported(const Encoding encoding) {
  switch (encoding) {
    case Encoding::Unknown:
    case Encoding::Utf8:
    case Encoding::Utf16Le:
    case Encoding::Utf16Be:
      return true;
    case Encoding::Gbk:
    case Encoding::Big5:
    case Encoding::Gb18030:
#ifdef ENABLE_CHINESE_VERSION
      return true;
#else
      return false;
#endif
  }
  return false;
}

namespace {

struct CandidateScore {
  Encoding encoding;
  size_t valid = 0;       // decoded characters (excluding ASCII for byte encodings)
  size_t invalid = 0;     // undecodable sequences
  size_t common = 0;      // decoded chars in the encoding's common set
  bool sawFourByte = false;
};

// Scores one candidate encoding over the sample. ASCII bytes are neutral
// for the byte encodings; for UTF-16 every unit counts, and control
// characters other than tab/newline/carriage-return count as invalid,
// which is what separates real UTF-16 from misaligned CJK byte pairs.
CandidateScore scoreCandidate(const Encoding encoding, const uint8_t* data, const size_t length,
                              const bool finalChunk) {
  CandidateScore score{encoding};
  size_t pos = 0;
  // Skip a BOM of the candidate encoding.
  if (encoding == Encoding::Utf16Le && length >= 2 && data[0] == 0xFF && data[1] == 0xFE) pos = 2;
  if (encoding == Encoding::Utf16Be && length >= 2 && data[0] == 0xFE && data[1] == 0xFF) pos = 2;
  while (pos < length) {
    const DecodeResult decoded = decodeOne(encoding, data + pos, length - pos, finalChunk);
    if (decoded.needsMore) break;
    if (decoded.consumed == 0) break;
    pos += decoded.consumed;
    const bool utf16 = encoding == Encoding::Utf16Le || encoding == Encoding::Utf16Be;
    if (!decoded.valid) {
      score.invalid++;
      continue;
    }
    if (decoded.consumed == 4 && !utf16) score.sawFourByte = true;
    if (utf16) {
      const uint32_t cp = decoded.codepoint;
      if ((cp < 0x20 && cp != '\t' && cp != '\n' && cp != '\r') || cp == 0xFFFE || cp == 0xFFFF) {
        score.invalid++;
        continue;
      }
      if (cp < 0x80) continue;  // ASCII is neutral evidence
      score.valid++;
#ifdef ENABLE_CHINESE_VERSION
      if (inCommonSet(kBig5Common, sizeof(kBig5Common) / sizeof(kBig5Common[0]), cp) ||
          inCommonSet(kGbCommon, sizeof(kGbCommon) / sizeof(kGbCommon[0]), cp)) {
        score.common++;
      }
#endif
    } else {
      if (decoded.codepoint < 0x80) continue;
      score.valid++;
#ifdef ENABLE_CHINESE_VERSION
      if (encoding == Encoding::Big5) {
        if (inCommonSet(kBig5Common, sizeof(kBig5Common) / sizeof(kBig5Common[0]), decoded.codepoint)) score.common++;
      } else if (inCommonSet(kGbCommon, sizeof(kGbCommon) / sizeof(kGbCommon[0]), decoded.codepoint)) {
        score.common++;
      }
#endif
    }
  }
  return score;
}

}  // namespace

Encoding detect(const uint8_t* data, const size_t length, const bool finalChunk) {
#ifndef ENABLE_CHINESE_VERSION
  (void)data;
  (void)length;
  (void)finalChunk;
  return Encoding::Utf8;
#else
  if (!data || length == 0) return Encoding::Unknown;
  // Byte order marks are decisive.
  if (length >= 2 && data[0] == 0xFF && data[1] == 0xFE) return Encoding::Utf16Le;
  if (length >= 2 && data[0] == 0xFE && data[1] == 0xFF) return Encoding::Utf16Be;
  if (length >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) return Encoding::Utf8;

  bool hasCompleteUtf8 = false;
  if (isStrictUtf8(data, length, finalChunk, hasCompleteUtf8) && hasCompleteUtf8) {
    return Encoding::Utf8;
  }

  // UTF-16 without BOM shows up as NUL bytes on one parity (ASCII and
  // punctuation units) or fails every byte-encoding parse. Only consider
  // it when NULs are present; pure-CJK UTF-16 without BOM and without
  // any ASCII is genuinely ambiguous with Big5/GBK byte pairs.
  bool hasNul = false;
  for (size_t i = 0; i < length; i++) {
    if (data[i] == 0) {
      hasNul = true;
      break;
    }
  }

  CandidateScore candidates[4];
  size_t candidateCount = 0;
  candidates[candidateCount++] = scoreCandidate(Encoding::Gbk, data, length, finalChunk);
  candidates[candidateCount++] = scoreCandidate(Encoding::Big5, data, length, finalChunk);
  if (hasNul) {
    candidates[candidateCount++] = scoreCandidate(Encoding::Utf16Le, data, length, finalChunk);
    candidates[candidateCount++] = scoreCandidate(Encoding::Utf16Be, data, length, finalChunk);
  }

  const CandidateScore* best = nullptr;
  for (size_t i = 0; i < candidateCount; i++) {
    const CandidateScore& candidate = candidates[i];
    if (candidate.valid == 0) continue;
    // A candidate that cannot decode a meaningful share of the sample is
    // not the encoding, however common its few successes look.
    if (candidate.invalid > candidate.valid / 8 + 2) continue;
    if (!best) {
      best = &candidate;
      continue;
    }
    // Rank by common-character hits, then by fewer invalid sequences,
    // then by more decoded characters. GBK is listed first so exact ties
    // keep the historical default.
    const size_t candidateScore = candidate.common * 2 + candidate.valid;
    const size_t bestScore = best->common * 2 + best->valid;
    if (candidateScore > bestScore ||
        (candidateScore == bestScore && candidate.invalid < best->invalid)) {
      best = &candidate;
    }
  }
  if (!best) {
    // Pure ASCII (or nothing decodable): Unknown lets callers keep
    // scanning / fall back to UTF-8 rendering.
    bool anyNonAscii = false;
    for (size_t i = 0; i < length; i++) anyNonAscii = anyNonAscii || data[i] >= 0x80;
    return anyNonAscii ? Encoding::Utf8 : Encoding::Unknown;
  }
  if (best->encoding == Encoding::Gbk && best->sawFourByte) return Encoding::Gb18030;
  return best->encoding;
#endif
}

TranscodeResult transcodeInPlace(const Encoding encoding, uint8_t* buffer, size_t rawLength, const size_t capacity,
                                 const bool finalChunk) {
  if (!buffer || rawLength == 0 || rawLength >= capacity) return {0, 0};
  if (encoding == Encoding::Utf8 || encoding == Encoding::Unknown) {
    size_t start = 0;
    if (rawLength >= 3 && buffer[0] == 0xEF && buffer[1] == 0xBB && buffer[2] == 0xBF) start = 3;
    if (start) std::memmove(buffer, buffer + start, rawLength - start);
    buffer[rawLength - start] = '\0';
    return {rawLength, rawLength - start};
  }

  // First pass: measure, and find the consumed prefix when the tail is a
  // truncated sequence in a non-final chunk.
  size_t utf8Length = 0;
  size_t pos = 0;
  if (encoding == Encoding::Utf16Le && rawLength >= 2 && buffer[0] == 0xFF && buffer[1] == 0xFE) pos = 2;
  if (encoding == Encoding::Utf16Be && rawLength >= 2 && buffer[0] == 0xFE && buffer[1] == 0xFF) pos = 2;
  const size_t bomLength = pos;
  while (pos < rawLength) {
    const DecodeResult decoded = decodeOne(encoding, buffer + pos, rawLength - pos, finalChunk);
    if (decoded.needsMore) break;
    if (decoded.consumed == 0) break;
    utf8Length += utf8EncodedLength(decoded.codepoint);
    pos += decoded.consumed;
  }
  const size_t consumed = pos;
  if (consumed == bomLength && rawLength > bomLength) {
    // Nothing decodable yet (truncated first character).
    return {0, 0};
  }
  if (rawLength + utf8Length >= capacity) return {0, 0};

  size_t sourcePos = bomLength;
  size_t outputPos = rawLength;
  while (sourcePos < consumed) {
    const DecodeResult decoded = decodeOne(encoding, buffer + sourcePos, consumed - sourcePos, true);
    outputPos += encodeUtf8(decoded.codepoint, buffer + outputPos);
    sourcePos += decoded.consumed == 0 ? 1 : decoded.consumed;
  }
  std::memmove(buffer, buffer + rawLength, utf8Length);
  buffer[utf8Length] = '\0';
  return {consumed, utf8Length};
}

TranscodeResult transcodeGbkInPlace(uint8_t* buffer, const size_t rawLength, const size_t capacity,
                                    const bool finalChunk) {
#ifndef ENABLE_CHINESE_VERSION
  (void)buffer;
  (void)rawLength;
  (void)capacity;
  (void)finalChunk;
  return {0, 0};
#else
  return transcodeInPlace(Encoding::Gbk, buffer, rawLength, capacity, finalChunk);
#endif
}

size_t gbkSourceLength(const uint8_t* utf8, const size_t utf8Length) {
  size_t sourceLength = 0;
  size_t pos = 0;
  while (pos < utf8Length) {
    const size_t sequenceLength = std::max<size_t>(utf8SequenceLength(utf8[pos]), 1);
    sourceLength += sequenceLength == 1 ? 1 : 2;
    pos += std::min(sequenceLength, utf8Length - pos);
  }
  return sourceLength;
}

}  // namespace txt_encoding
