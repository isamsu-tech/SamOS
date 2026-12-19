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

// Total width in narrow-element units including both 10-unit quiet
// zones and the inter-character gaps (wide element = 3 units, the
// ratio drawOverlay uses at full screen), or 0 if empty.
int moduleCount(const std::string& text);

// Draw the white barcode card inside `area`, anchored to its top with a
// margin (never flush with the edge): the text right-aligned at the card's
// upper right, the bars below it. Returns the card rect actually drawn
// (width/height 0 when there is nothing to draw). In a 16-gray frame the
// caller copies that rect with copyBwToGrayscale16() afterwards, exactly
// like the power-off badge.
Rect drawOverlay(const GfxRenderer& renderer, const Rect& area, const char* text);

}  // namespace sam::barcode
#endif  // SAMOS_PRODUCT
