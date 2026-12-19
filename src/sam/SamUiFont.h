#pragma once
// SamOS system UI font family + size (Settings -> Display -> 系統字型 /
// 系統字號, first rows of the Display page with the standby delays).
//
// SETTINGS.samUiFontFamily: 0 Noto Sans TC 思源黑體 (default, full SamOS
// CJK subset), 1 Noto Serif TC 思源宋體, 2 LXGW WenKai TC 霞鶩文楷.
// The alternates are UI subsets (zh-TW UI + common Traditional + Bopomofo,
// lib/EpdFont/scripts/build-samos-ui-fonts.py); a text run containing a
// glyph outside the subset falls back whole-run to the default face at the
// same size (best-coverage resolution in GfxRenderer::resolveTextFontId),
// so missing glyphs never render blank and metrics stay on one face.
//
// SETTINGS.samUiFontSize: 0 small, 1 medium (default, upstream sizes),
// 2 large, 3 extra large. Applied by rebinding the three UI font ids through
// GfxRenderer::setPreferredFont()/setFallbackFont(), so every screen that
// draws with SMALL/UI_10/UI_12 (the vast majority of UI text, ~900 call
// sites) follows without touching those screens, and measuring/line-height
// follow the same rebound face.
//
// Mapping (Latin face / CJK fallback size):
//   small : SMALL 8/8,   UI_10 -> 8/8,   UI_12 -> 10/10
//   medium: SMALL 8/8,   UI_10 10/10,    UI_12 12/12
//   large : SMALL -> 10/10, UI_10 -> 12/12, UI_12 stays 12/12
//   xlarge: SMALL -> 12/12 (family), UI_10 -> 14, UI_12 -> 16 (built-in
//           Noto Sans reader face; no 14/16 alternate-family subsets)
// UI_12 cannot grow: 12pt is the largest built-in SamOS CJK subset, and
// pointing it at the 18pt Latin face would leave Chinese titles at 12pt
// with oversized Latin/numbers and line heights. Reader body text, the
// home clock digits and icon fonts are not UI ids and never change.
//
// System and reader fonts are independent: on SamOS the SD reader-font
// load/unload paths (SdCardFontSystem::setupUiFallbacks /
// setupTtfUiFallbacks / unloadTtf, SdCardFontManager::unloadAll) never
// touch these UI bindings, and applyUiFont() never touches the reader
// font ids. applyUiFont() re-runs at boot, on every home entry and on
// the setting change as a belt-and-braces re-assert.
class GfxRenderer;

namespace sam {

// Font ids for the alternate UI faces, registered in main.cpp next to the
// default CJK_UI_* ids. 'SER' / 'WK' + point size.
inline constexpr int SAM_SERIF_UI_8_FONT_ID = 0x53455208;
inline constexpr int SAM_SERIF_UI_10_FONT_ID = 0x5345520A;
inline constexpr int SAM_SERIF_UI_12_FONT_ID = 0x5345520C;
inline constexpr int SAM_WENKAI_UI_8_FONT_ID = 0x574B5408;
inline constexpr int SAM_WENKAI_UI_10_FONT_ID = 0x574B540A;
inline constexpr int SAM_WENKAI_UI_12_FONT_ID = 0x574B540C;
// 16pt SamOS CJK face for the Xiaozhi conversation panel (v2.3): same
// charset as the 8/10/12pt faces, larger glyphs for dialogue.
inline constexpr int SAM_XZ_FONT_ID = 0x584A4910;

void applyUiFont(GfxRenderer& renderer);

}  // namespace sam
