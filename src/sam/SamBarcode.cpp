#ifdef SAMOS_PRODUCT
#include "SamBarcode.h"

#include <GfxRenderer.h>

#include <algorithm>

#include "fontIds.h"

namespace sam::barcode {
namespace {

// Code 39 element patterns (ISO/IEC 16388): 9 elements per symbol,
// 5 bars and 4 spaces alternating from a bar, exactly 3 of them wide
// ('1'), 6 narrow ('0'). Order: 0-9, A-Z, '-', '.', ' ', '$', '/',
// '+', '%', and the '*' start/stop symbol last.
constexpr char kPatterns[][10] = {
    "000110100", "100100001", "001100001", "101100000", "000110001",  // 0-4
    "100110000", "001110000", "000100101", "100100100", "001100100",  // 5-9
    "100001001", "001001001", "101001000", "000011001", "100011000",  // A-E
    "001011000", "000001101", "100001100", "001001100", "000011100",  // F-J
    "100000011", "001000011", "101000010", "000010011", "100010010",  // K-O
    "001010010", "000000111", "100000110", "001000110", "000010110",  // P-T
    "110000001", "011000001", "111000000", "010010001", "110010000",  // U-Y
    "011010000",                                                        // Z
    "010000101", "110000100", "011000100", "010101000", "010100010",  // - . space $ /
    "010001010", "000101010",                                          // + %
    "010010100",                                                       // * start/stop
};
constexpr char kCharset[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ-. $/+%*";
static_assert(std::size(kPatterns) == sizeof(kCharset) - 1);
constexpr size_t kStartStopIndex = std::size(kPatterns) - 1;
constexpr int kQuietUnits = 10;  // quiet zone, in narrow-element units
constexpr int kWideUnits = 3;    // wide:narrow ratio at full screen

const char* patternFor(const char c) {
  for (size_t i = 0; i < std::size(kPatterns); ++i) {
    if (kCharset[i] == c) return kPatterns[i];
  }
  return nullptr;
}

bool isCarrierChar(const char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '+' || c == '/';
}

}  // namespace

std::string sanitize(const std::string& text) {
  std::string out;
  out.reserve(kMaxTextLength);
  for (const unsigned char c : text) {
    char ch = static_cast<char>(c);
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
    if (!isCarrierChar(ch)) continue;
    if (out.size() >= kMaxTextLength) break;
    out.push_back(ch);
  }
  // A bare 7-character entry gets its carrier slash back.
  if (out.size() == kMaxTextLength - 1 && out.front() != '/') out.insert(out.begin(), '/');
  return out;
}

std::vector<std::string> encode(const std::string& text) {
  if (text.empty()) return {};
  std::vector<std::string> patterns;
  patterns.reserve(text.size() + 2);
  patterns.emplace_back(kPatterns[kStartStopIndex]);
  for (const char c : text) {
    const char* pattern = patternFor(c);
    if (!pattern || c == '*') return {};
    patterns.emplace_back(pattern);
  }
  patterns.emplace_back(kPatterns[kStartStopIndex]);
  return patterns;
}

int moduleCount(const std::string& text) {
  const auto patterns = encode(text);
  if (patterns.empty()) return 0;
  // Per symbol: 6 narrow + 3 wide elements, plus one narrow
  // inter-character gap after every symbol but the last.
  const int symbolUnits = 6 + 3 * kWideUnits;
  return static_cast<int>(patterns.size()) * symbolUnits + static_cast<int>(patterns.size()) - 1 + 2 * kQuietUnits;
}

Rect drawOverlay(const GfxRenderer& renderer, const Rect& area, const char* text) {
  const Rect none{area.x, area.y, 0, 0};
  if (!text || area.width < 80 || area.height < 60) return none;
  const std::string clean = sanitize(text);
  const auto patterns = encode(clean);
  if (patterns.empty()) return none;

  // Card geometry: side margin and a top margin so the card sits near the
  // top of the picture without touching the edge. Full screen this is a
  // 448 px card at y+28 (v2.8: wider bars, still 16 px clear of each side);
  // the settings preview scales the same proportions.
  const int sideMargin = std::clamp(area.width / 30, 8, 16);
  const int topMargin = std::clamp(area.height / 28, 8, 28);
  const int cardWidth = area.width - sideMargin * 2;
  const int padding = std::clamp(area.width / 60, 4, 8);
  const int textHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const int barHeight = std::clamp(area.height * 3 / 25, 32, 96);
  const int cardHeight = padding + textHeight + 4 + barHeight + padding;
  if (cardHeight > area.height - topMargin) return none;
  const Rect card{area.x + sideMargin, area.y + topMargin, cardWidth, cardHeight};

  // Element sizing: pick the widest narrow element (and a wide element
  // 2-3x it, the Code 39 ratio range) that fits the card with both
  // 10-unit quiet zones. An 8-character carrier at full screen gets
  // narrow 2 px / wide 6 px, 358 px of bars centred in the card; the
  // small settings preview falls back to narrow 1 px.
  const int innerWidth = cardWidth - padding * 2;
  const int symbolCount = static_cast<int>(patterns.size());
  int narrow = 1;
  int wide = 2;
  for (int n = 4; n >= 1; --n) {
    bool fits = false;
    for (int w = 3 * n; w >= 2 * n; --w) {
      const int total = symbolCount * (6 * n + 3 * w) + (symbolCount - 1) * n + 2 * kQuietUnits * n;
      if (total <= innerWidth) {
        narrow = n;
        wide = w;
        fits = true;
        break;
      }
    }
    if (fits) break;
  }
  const int barsWidth = symbolCount * (6 * narrow + 3 * wide) + (symbolCount - 1) * narrow + 2 * kQuietUnits * narrow;
  const int barsX = card.x + (cardWidth - barsWidth) / 2;
  const int barsY = card.y + padding + textHeight + 4;

  // Clip to the card so bars never spill onto the picture if a narrow
  // preview card cannot hold even 1 px elements.
  const GfxRenderer::ClipScope clip(renderer, card.x, card.y, card.width, card.height);
  // White backing only, no frame (v2.8 user request).
  renderer.fillRect(card.x, card.y, card.width, card.height, false);

  // The carrier text itself, upper right of the card.
  const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, clean.c_str());
  renderer.drawText(SMALL_FONT_ID, card.x + cardWidth - padding - textWidth, card.y + padding, clean.c_str(), true);

  int x = barsX + kQuietUnits * narrow;
  for (size_t s = 0; s < patterns.size(); ++s) {
    if (s > 0) x += narrow;  // inter-character gap
    bool bar = true;
    for (const char e : patterns[s]) {
      const int width = e == '1' ? wide : narrow;
      if (bar) renderer.fillRect(x, barsY, width, barHeight, true);
      x += width;
      bar = !bar;
    }
  }
  return card;
}

}  // namespace sam::barcode
#endif  // SAMOS_PRODUCT
