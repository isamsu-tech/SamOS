#pragma once
// Pure wire-format helpers for the SamOS Xiaozhi AI client: RFC 6455
// WebSocket framing (client side), base64 for Sec-WebSocket-Key, and JSON
// string escaping. No Arduino/ESP-IDF dependency so the logic can be unit
// tested on the host (see the test notes in XiaozhiClient.cpp).
//
// Protocol reference (facts only, no code copied): the official
// xiaozhi-esp32 documentation, docs/websocket.md and docs/ota.md in
// github.com/78/xiaozhi-esp32 (MIT). Attribution: licenses/samos/
// NOTICE-xiaozhi.md.
#include <cstddef>
#include <cstdint>
#include <string>

namespace sam::xiaozhi::wire {

// WebSocket opcodes (RFC 6455 section 5.2).
constexpr uint8_t kOpContinuation = 0x0;
constexpr uint8_t kOpText = 0x1;
constexpr uint8_t kOpBinary = 0x2;
constexpr uint8_t kOpClose = 0x8;
constexpr uint8_t kOpPing = 0x9;
constexpr uint8_t kOpPong = 0xA;

// Largest payload we accept from the server in one reassembled message.
// Opus frames are a few hundred bytes; JSON control messages are small.
// Anything bigger is a protocol error, not something to buffer.
constexpr size_t kMaxMessageBytes = 64 * 1024;

// Writes a client frame header (FIN set, masked, as RFC 6455 requires of
// clients) into out[14] and returns the header length. The caller XORs the
// payload with maskKey[i % 4] when sending (applyMask below).
inline size_t frameHeader(uint8_t opcode, size_t payloadLen, const uint8_t maskKey[4], uint8_t out[14]) {
  size_t n = 0;
  out[n++] = static_cast<uint8_t>(0x80 | (opcode & 0x0F));
  if (payloadLen < 126) {
    out[n++] = static_cast<uint8_t>(0x80 | payloadLen);
  } else if (payloadLen <= 0xFFFF) {
    out[n++] = 0x80 | 126;
    out[n++] = static_cast<uint8_t>(payloadLen >> 8);
    out[n++] = static_cast<uint8_t>(payloadLen);
  } else {
    out[n++] = 0x80 | 127;
    for (int shift = 56; shift >= 0; shift -= 8) {
      out[n++] = static_cast<uint8_t>(static_cast<uint64_t>(payloadLen) >> shift);
    }
  }
  for (int i = 0; i < 4; ++i) out[n++] = maskKey[i];
  return n;
}

// XORs buf in place with the repeating mask key, starting at payload offset
// `offset` (so a payload sent in chunks masks correctly).
inline void applyMask(uint8_t* buf, size_t len, const uint8_t maskKey[4], size_t offset = 0) {
  for (size_t i = 0; i < len; ++i) buf[i] ^= maskKey[(offset + i) & 3];
}

struct FrameHead {
  bool fin = false;
  uint8_t opcode = 0;
  bool masked = false;
  uint64_t payloadLen = 0;
  uint8_t maskKey[4] = {0, 0, 0, 0};
  size_t headerLen = 0;  // 0 = need more bytes (or invalid, see parse result)
};

// Parses a server frame header from buf[0..len). Returns:
//   1  header complete, head filled
//   0  need more bytes
//  -1  protocol error (RSV bits set, oversized payload, bad control frame)
inline int parseFrameHead(const uint8_t* buf, size_t len, FrameHead& head) {
  if (len < 2) return 0;
  if (buf[0] & 0x70) return -1;  // RSV1-3 must be 0 without extensions
  head.fin = (buf[0] & 0x80) != 0;
  head.opcode = buf[0] & 0x0F;
  head.masked = (buf[1] & 0x80) != 0;
  const uint8_t lenCode = buf[1] & 0x7F;
  size_t pos = 2;
  uint64_t payloadLen = lenCode;
  if (lenCode == 126) {
    if (len < pos + 2) return 0;
    payloadLen = (static_cast<uint64_t>(buf[pos]) << 8) | buf[pos + 1];
    pos += 2;
  } else if (lenCode == 127) {
    if (len < pos + 8) return 0;
    if (buf[pos] & 0x80) return -1;  // MSB of 64-bit length must be 0
    payloadLen = 0;
    for (int i = 0; i < 8; ++i) payloadLen = (payloadLen << 8) | buf[pos + i];
    pos += 8;
  }
  // Control frames (close/ping/pong) are never fragmented and carry at
  // most 125 bytes (RFC 6455 section 5.5).
  if (head.opcode >= 0x8 && (!head.fin || payloadLen > 125)) return -1;
  if (payloadLen > kMaxMessageBytes) return -1;
  if (head.masked) {
    if (len < pos + 4) return 0;
    for (int i = 0; i < 4; ++i) head.maskKey[i] = buf[pos + i];
    pos += 4;
  }
  head.payloadLen = payloadLen;
  head.headerLen = pos;
  return 1;
}

// Standard base64 (RFC 4648, with padding). Used for Sec-WebSocket-Key.
inline std::string base64(const uint8_t* data, size_t len) {
  static constexpr char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    const uint32_t a = data[i];
    const uint32_t b = i + 1 < len ? data[i + 1] : 0;
    const uint32_t c = i + 2 < len ? data[i + 2] : 0;
    out.push_back(kAlphabet[a >> 2]);
    out.push_back(kAlphabet[((a & 3) << 4) | (b >> 4)]);
    out.push_back(i + 1 < len ? kAlphabet[((b & 15) << 2) | (c >> 6)] : '=');
    out.push_back(i + 2 < len ? kAlphabet[c & 63] : '=');
  }
  return out;
}

// Escapes a string for inclusion inside a JSON string literal. UTF-8 bytes
// pass through unchanged (JSON allows raw UTF-8).
inline std::string jsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (const unsigned char ch : s) {
    switch (ch) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (ch < 0x20) {
          char buf[8];
          // Manual hex to keep this header free of <cstdio> formatting cost.
          static constexpr char kHex[] = "0123456789abcdef";
          buf[0] = '\\';
          buf[1] = 'u';
          buf[2] = '0';
          buf[3] = '0';
          buf[4] = kHex[ch >> 4];
          buf[5] = kHex[ch & 15];
          buf[6] = '\0';
          out += buf;
        } else {
          out.push_back(static_cast<char>(ch));
        }
    }
  }
  return out;
}

}  // namespace sam::xiaozhi::wire
