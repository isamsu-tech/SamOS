#pragma once
#ifdef SAMOS_PRODUCT
// SamOS standby / power-off barcode: the Taiwan e-invoice mobile
// carrier barcode (發票載具條碼, Settings -> Standby & power-off,
// CrossPointSettings::samBarcodeText) drawn over the top of the
// standby / power-off picture, with the carrier text itself at the
// upper right of the card. Empty text draws nothing.
//
// Encoding (v3.3, user request): Code 39 (ISO/IEC 16388), the format
// Taiwan e-invoice carrier barcodes use -- '/' plus 7 characters from
// 0-9, A-Z, '.', '-', '+', framed by '*' start/stop symbols, no check
// digit (a check digit would be read as a 9th carrier character).
// Encoded by hand here; no barcode library is linked. sanitize()
// uppercases and keeps only the carrier charset, so Zhuyin/Chinese
// input simply drops out instead of failing.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "components/Rect.h"

class GfxRenderer;

namespace sam::barcode {

// Carrier text length: '/' + 7 characters.
constexpr size_t kMaxTextLength = 8;

// Normalize to carrier form: uppercase, keep 0-9 A-Z '.' '-' '+' '/',
// cap at kMaxTextLength. A bare 7-character entry (slash omitted)
// gets its '/' prepended.
std::string sanitize(const std::string& text);

// Code 39 element patterns for `text` (already sanitized, non-empty):
// one 9-element pattern per symbol, start/stop '*' included, '1' =
// wide element, '0' = narrow, elements alternating bar/space starting
// and ending with a bar. Empty when the text is empty or holds a
// non-encodable character.
std::vector<std::string> encode(const std::string& text);

// Pixel layout of the encoded barcode at a given total width.
// `elements` holds the bar/space widths in order (alternating, starting
// and ending with a bar; the inter-character gaps are included as
// narrow spaces), and `quietWidth` is the white quiet zone on EACH
// side, so quietWidth * 2 + sum(elements) == totalWidth.
struct Layout {
  int totalWidth = 0;
  int quietWidth = 0;
  std::vector<int> elements;
};

// Size the barcode to fill `targetWidth` exactly (v3.15, user request:
// as wide as the card allows, ~448 px on the 480 px screen with 16 px
// clear on each side). No integer narrow/wide pair reaches that width
// at a legal Code 39 ratio (narrow 2 / wide 6 totals 358 px, narrow 3
// overshoots), so the narrow element is fractional -- wide:narrow =
// 2.5:1, each element rounded from its cumulative position, which at
// full screen gives narrow 2-3 px, wide 6-7 px and a 28 px quiet zone
// (>= 10 narrow elements). Small targets (the settings preview) where
// a fractional narrow element would blur wide and narrow together fall
// back to the widest integer pair that fits, so totalWidth may then be
// less than targetWidth (or more, if even 1 px elements cannot fit;
// drawOverlay clips). Empty layout when the text is not encodable.
Layout computeLayout(const std::string& text, int targetWidth);

// Draw the white barcode card inside `area`, anchored to its top with a
// margin (never flush with the edge): the text right-aligned at the card's
// upper right, the bars below it. Returns the card rect actually drawn
// (width/height 0 when there is nothing to draw). In a 16-gray frame the
// caller copies that rect with copyBwToGrayscale16() afterwards, exactly
// like the power-off badge.
Rect drawOverlay(const GfxRenderer& renderer, const Rect& area, const char* text);

}  // namespace sam::barcode
#endif  // SAMOS_PRODUCT
