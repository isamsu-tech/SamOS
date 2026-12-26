// Host tests for the SamOS e-invoice carrier barcode
// (src/sam/SamBarcode.{h,cpp}): encode -> pixel layout -> render a
// scanline -> run-length decode must give the original carrier text
// back, at the enlarged full-screen width (v3.15: 448 px total on the
// 480 px screen, 16 px clear on each side) and at the small settings
// preview width. Plain asserts, no gtest: this target must build
// standalone (cmake -S test/sam_barcode) without fetching anything.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <numeric>
#include <string>
#include <vector>

#define SAMOS_PRODUCT 1
#include "sam/SamBarcode.h"

namespace {

// Independent Code 39 decode table (ISO/IEC 16388): 9 elements per
// symbol, '1' = wide. Order matches the charset string below.
constexpr char kCharset[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ-. $/+%*";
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

char decodePattern(const std::string& pattern) {
  for (size_t i = 0; i < sizeof(kPatterns) / sizeof(kPatterns[0]); ++i) {
    if (pattern == kPatterns[i]) return kCharset[i];
  }
  return '?';
}

// Render the layout to a 1-px scanline and decode it the way a scanner
// would: run lengths, wide/narrow split at the midpoint between the
// narrowest and widest element, 9 elements per symbol with one narrow
// gap element between symbols.
std::string decodeScanline(const sam::barcode::Layout& layout) {
  std::vector<int> px(static_cast<size_t>(layout.totalWidth), 0);
  int x = layout.quietWidth;
  for (size_t i = 0; i < layout.elements.size(); ++i) {
    if (i % 2 == 0) std::fill(px.begin() + x, px.begin() + x + layout.elements[i], 1);
    x += layout.elements[i];
  }
  assert(x + layout.quietWidth == layout.totalWidth);

  std::vector<int> runs;
  std::vector<int> colors;
  for (const int p : px) {
    if (!colors.empty() && colors.back() == p) {
      ++runs.back();
    } else {
      colors.push_back(p);
      runs.push_back(1);
    }
  }
  // Quiet zones: white runs at both ends, exactly quietWidth wide.
  assert(colors.front() == 0 && runs.front() == layout.quietWidth);
  assert(colors.back() == 0 && runs.back() == layout.quietWidth);
  const std::vector<int> elements(runs.begin() + 1, runs.end() - 1);
  assert(elements == layout.elements);

  const auto [minIt, maxIt] = std::minmax_element(elements.begin(), elements.end());
  const double threshold = (*minIt + *maxIt) / 2.0;
  const auto isWide = [&](const int w) { return w > threshold; };

  std::string out;
  for (size_t i = 0; i < elements.size();) {
    std::string pattern;
    for (int e = 0; e < 9; ++e, ++i) pattern += isWide(elements[i]) ? '1' : '0';
    out += decodePattern(pattern);
    if (i < elements.size()) {
      assert(!isWide(elements[i]));  // inter-character gap is narrow
      ++i;
    }
  }
  return out;
}

void expectRoundTrip(const std::string& text, const int targetWidth) {
  const auto layout = sam::barcode::computeLayout(text, targetWidth);
  assert(!layout.elements.empty());
  const std::string decoded = decodeScanline(layout);
  assert(decoded == "*" + text + "*");
}

void testFullScreenGeometry() {
  // 480 px screen, 16 px margin each side -> 448 px card/barcode.
  const auto layout = sam::barcode::computeLayout("/AB12+-.", 448);
  assert(layout.totalWidth == 448);
  assert(layout.quietWidth == 28);
  const int core = std::accumulate(layout.elements.begin(), layout.elements.end(), 0);
  assert(core == 448 - 2 * 28);

  // Classify with the scanner threshold and check the element ranges:
  // narrow 2-3 px, wide 6-7 px, no overlap between the two.
  const auto [minIt, maxIt] = std::minmax_element(layout.elements.begin(), layout.elements.end());
  const double threshold = (*minIt + *maxIt) / 2.0;
  int narrowCount = 0, narrowSum = 0, narrowMax = 0;
  int wideCount = 0, wideSum = 0, wideMin = layout.totalWidth;
  for (const int w : layout.elements) {
    if (w > threshold) {
      ++wideCount;
      wideSum += w;
      wideMin = std::min(wideMin, w);
    } else {
      ++narrowCount;
      narrowSum += w;
      narrowMax = std::max(narrowMax, w);
    }
  }
  // 10 symbols (8 carrier + 2 start/stop): 30 wide, 60 narrow + 9 gaps.
  assert(wideCount == 30);
  assert(narrowCount == 69);
  assert(*minIt >= 2 && narrowMax <= 3);
  assert(wideMin >= 6 && *maxIt <= 7);
  assert(wideMin > narrowMax);
  const double avgNarrow = static_cast<double>(narrowSum) / narrowCount;
  const double avgWide = static_cast<double>(wideSum) / wideCount;
  const double ratio = avgWide / avgNarrow;
  assert(ratio >= 2.4 && ratio <= 2.6);                 // design ratio 2.5
  assert(layout.quietWidth >= 10 * avgNarrow);          // quiet >= 10 narrow
  std::printf(
      "full screen 448px: quiet=%d core=%d narrow %.2fpx (%d-%d) wide %.2fpx (%d-%d) ratio %.3f\n",
      layout.quietWidth, core, avgNarrow, *minIt, narrowMax, avgWide, wideMin, *maxIt, ratio);
}

void testRoundTrips() {
  // Every carrier-charset character, in carrier form ('/' + 7).
  for (const char* text : {"/0123456", "/789ABCD", "/EFGHIJK", "/LMNOPQR", "/STUVWXY", "/Z.+-ABC",
                           "/AB12+-."}) {
    expectRoundTrip(text, 448);  // full screen
    expectRoundTrip(text, 768);  // wider area still fills exactly
  }
  const auto wide = sam::barcode::computeLayout("/AB12+-.", 768);
  assert(wide.totalWidth == 768);
  assert(wide.quietWidth == 47);
  std::printf("wide area 768px: quiet=%d total=%d\n", wide.quietWidth, wide.totalWidth);
}

void testPreviewFallback() {
  // Settings preview card is ~186 px: fractional narrow would blur
  // wide/narrow together, so integer narrow 1 / wide 3, total 179 px.
  const auto layout = sam::barcode::computeLayout("/AB12+-.", 186);
  assert(layout.totalWidth == 179);
  assert(layout.quietWidth == 10);
  const auto [minIt, maxIt] = std::minmax_element(layout.elements.begin(), layout.elements.end());
  assert(*minIt == 1 && *maxIt == 3);
  assert(decodeScanline(layout) == "*/AB12+-.*");
  std::printf("preview 186px card: total=%d quiet=%d narrow=%d wide=%d\n", layout.totalWidth,
              layout.quietWidth, *minIt, *maxIt);
}

void testSanitizeAndEmpty() {
  assert(sam::barcode::sanitize("ab12+-.") == "/AB12+-.");
  assert(sam::barcode::sanitize("/AB12+-.") == "/AB12+-.");
  assert(sam::barcode::computeLayout("", 448).elements.empty());
  assert(sam::barcode::computeLayout("/AB12+-.", 0).elements.empty());
}

}  // namespace

int main() {
  testFullScreenGeometry();
  testRoundTrips();
  testPreviewFallback();
  testSanitizeAndEmpty();
  std::printf("SamBarcodeTest: all passed\n");
  return 0;
}
