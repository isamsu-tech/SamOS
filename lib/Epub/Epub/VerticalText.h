#pragma once
#include <cstdint>

// SamOS vertical (直排) reading geometry and glyph classification.
//
// Layout reuse: a vertical page is laid out by the ordinary horizontal
// engine with the viewport axes swapped (ReaderRenderSpec::verticalText).
// A layout "line" is therefore one column: its length runs down the screen
// and successive lines stack from the right edge to the left. Rendering
// transposes layout coordinates back to screen coordinates:
//
// screenY = top + layoutX (along the column, top to bottom)
// column right edge = left + contentWidth - layoutY
//
// This header holds the pure decisions so they can be host-tested without
// the renderer: where a column sits, and how each codepoint is drawn.

namespace vertical_text {

// Left edge of the column whose layout stack offset is layoutY (the
// PageLine yPos) and whose width is cellWidth (line height, plus any ruby
// strip). Columns progress right-to-left, so larger layoutY is further left.
constexpr int columnLeft(const int left, const int contentWidth, const int layoutY, const int cellWidth) {
return left + contentWidth - layoutY - cellWidth;
}

// How one codepoint is drawn inside a column.
enum class GlyphKind: uint8_t {
Upright, // CJK and most symbols: upright, centred in the column
SentencePunct, // 、。；： fullwidth ink sits bottom-left in the em box; nudge to centre
RotatedBracket, // 「」『』（）《》〈〉〔〕〖〗 — — …: rotate to the vertical form
};

constexpr GlyphKind classify(const uint32_t cp) {
switch (cp) {
case 0x3001: // 、
case 0x3002: // 。
case 0xFF1B: // ；
case 0xFF1A: // ：
case 0xFF0C: // ，
case 0xFF0E: // ．
return GlyphKind::SentencePunct;
case 0x300C: // 「
case 0x300D: // 」
case 0x300E: // 『
case 0x300F: // 』
case 0x3010: //
case 0x3014: // 〔
case 0x3015: // 〕
case 0x3016: // 〖
case 0x3017: // 〗
case 0x3008: // 〈
case 0x3009: // 〉
case 0x300A: // 《
case 0x300B: // 》
case 0xFF08: // （
case 0xFF09: // ）
case 0xFF3B: // ［
case 0xFF3D: // ］
case 0xFF5B: // ｛
case 0xFF5D: // ｝
case 0x2014: // — em dash becomes a vertical rule
case 0x2013: // – en dash
case 0x2026: // … ellipsis becomes vertical dots
case 0xFF5E: // ～ fullwidth tilde
case 0x301C: // 〜 wave dash
return GlyphKind::RotatedBracket;
default:
return GlyphKind::Upright;
}
}

// A token drawn rotated as one run along the column: ASCII letters/digits
// (with internal ASCII punctuation such as "hello," or "3.14"). Rotating the
// whole run is what makes it fit the space layout reserved for it -- its
// horizontal advance -- instead of stacking letters at that advance, which
// would overlap glyph heights. A single letter/digit stays upright
// (縱中橫 style) and is centred in the column.
constexpr bool isAsciiAlnum(const uint32_t cp) {
return (cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
}

constexpr bool isRotatedRunCodepoint(const uint32_t cp) {
if (isAsciiAlnum(cp)) return true;
switch (cp) {
case '.':
case ',':
case ':':
case ';':
case '!':
case '?':
case '\'':
case '"':
case '-':
case '/':
case '(':
case ')':
case '[':
case ']':
case '%':
case '+':
case '=':
case '&':
case '@':
case '#':
case '_':
return true;
default:
return false;
}
}

} // namespace vertical_text
