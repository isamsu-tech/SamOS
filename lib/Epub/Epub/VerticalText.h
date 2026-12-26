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
RotatedBracket, // 「」『』（）《》〈〉〔〕〖〗 — — …: rotate to the vertical form
};

// Sentence punctuation (、。；：，．) is Upright on purpose: the Traditional
// Chinese faces SamOS ships and loads already centre that ink in its em box
// (unlike Simplified/Japanese faces, where it sits bottom-left), so drawing
// it like any other upright glyph centres it in the column. An earlier
// quarter-em nudge for the bottom-left convention pushed it visibly right
// of the column centre on device.
constexpr GlyphKind classify(const uint32_t cp) {
switch (cp) {
case 0x300C: // 「
case 0x300D: // 」
case 0x300E: // 『
case 0x300F: // 』
case 0x3010: // 【
case 0x3011: // 】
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

// The glyph to actually draw for a RotatedBracket codepoint.
//
// A bracket's vertical form is its horizontal form rotated 90 degrees
// clockwise on screen (「 opens downward toward the text below it, 」
// opens upward toward the text above it). The renderer's rotated-text
// path turns glyphs the other way -- a glyph's right side points up the
// screen, which is what makes a Latin run read bottom-to-top -- so a
// bracket drawn as itself comes out as its pair mate: 「 looked like 」
// and vice versa on device. Paired brackets in these faces are each
// other's 180-degree rotation, so drawing the counterpart through that
// same path lands exactly where clockwise-rotating the original would,
// ink position included. Unpaired marks (dashes, ellipsis, tildes) are
// unchanged by the swap and return themselves.
constexpr uint32_t rotatedCounterpart(const uint32_t cp) {
switch (cp) {
case 0x300C: return 0x300D; // 「 -> 」
case 0x300D: return 0x300C; // 」 -> 「
case 0x300E: return 0x300F; // 『 -> 』
case 0x300F: return 0x300E; // 』 -> 『
case 0x3010: return 0x3011; // 【 -> 】
case 0x3011: return 0x3010; // 】 -> 【
case 0x3014: return 0x3015; // 〔 -> 〕
case 0x3015: return 0x3014; // 〕 -> 〔
case 0x3016: return 0x3017; // 〖 -> 〗
case 0x3017: return 0x3016; // 〗 -> 〖
case 0x3008: return 0x3009; // 〈 -> 〉
case 0x3009: return 0x3008; // 〉 -> 〈
case 0x300A: return 0x300B; // 《 -> 》
case 0x300B: return 0x300A; // 》 -> 《
case 0xFF08: return 0xFF09; // （ -> ）
case 0xFF09: return 0xFF08; // ） -> （
case 0xFF3B: return 0xFF3D; // ［ -> ］
case 0xFF3D: return 0xFF3B; // ］ -> ［
case 0xFF5B: return 0xFF5D; // ｛ -> ｝
case 0xFF5D: return 0xFF5B; // ｝ -> ｛
default: return cp;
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
