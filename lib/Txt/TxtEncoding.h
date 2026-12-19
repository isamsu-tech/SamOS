#pragma once

#include <cstddef>
#include <cstdint>

namespace txt_encoding {

// Serialized in chapter-index headers: append only, never renumber.
enum class Encoding : uint8_t {
  Unknown = 0,
  Utf8 = 1,
  Gbk = 2,
  Big5 = 3,
  Utf16Le = 4,
  Utf16Be = 5,
  Gb18030 = 6,
};

struct TranscodeResult {
  size_t rawLength;
  size_t utf8Length;
};

bool isSerializedValueValid(uint8_t value);
bool isSupported(Encoding encoding);
Encoding detect(const uint8_t* data, size_t length, bool finalChunk);

// Decodes one character at data[0..length). Returns bytes consumed
// (0 only when length is 0 or a UTF-16 unit is truncated at the end of
// a non-final chunk is reported via needsMore). Invalid bytes decode to
// U+FFFD and consume one byte (two for a lone UTF-16 surrogate unit),
// so a stray byte never aborts a whole book conversion.
struct DecodeResult {
  uint32_t codepoint;
  size_t consumed;
  bool valid;
  bool needsMore;  // truncated sequence at buffer end; caller may read more
};
DecodeResult decodeOne(Encoding encoding, const uint8_t* data, size_t length, bool finalChunk);

// Encodes one codepoint as UTF-8; returns bytes written (1-4).
size_t encodeUtf8(uint32_t codepoint, uint8_t* output);

// Uses one buffer for both source and destination. The caller must provide
// enough capacity for rawLength + the UTF-8 output. A leading BOM of the
// matching encoding is dropped. When finalChunk is false, a truncated
// trailing sequence is left unconsumed (rawLength reports the consumed
// prefix).
TranscodeResult transcodeInPlace(Encoding encoding, uint8_t* buffer, size_t rawLength, size_t capacity,
                                 bool finalChunk);
TranscodeResult transcodeGbkInPlace(uint8_t* buffer, size_t rawLength, size_t capacity, bool finalChunk);

// Maps a consumed UTF-8 prefix back to bytes in the original GBK stream.
size_t gbkSourceLength(const uint8_t* utf8, size_t utf8Length);

}  // namespace txt_encoding
