#pragma once
// SamOS system UI font family + size (Settings -> Display -> 系統字型 /
// 系統字號, first rows of the Display page with the standby delays).
//
// SETTINGS.samUiFontFamily: 0 Noto Sans TC 思源黑體 (default, full SamOS
// CJK subset), 1 jf open 粉圓 粉圓體 (v3.38, replaces 思源宋體 in this slot), 2 Iansui 芫荽.
// The alternates are UI subsets (zh-TW UI + common Traditional + Bopomofo,
// lib/EpdFont/scripts/build-samos-ui-fonts.py); a text run containing a
// glyph outside the subset falls back whole-run to the default face at the
// same size (best-coverage resolution in GfxRenderer::resolveTextFontId),
// so missing glyphs never render blank and metrics stay on one face.
//
// SETTINGS.samUiFontSize: six levels 0..5 小/中/正常/大/較大/特大
// (1 medium = default, upstream sizes; 0..3 are the pre-v3.11
// 小/中/大/特大 with identical behaviour, only renamed). Applied by
// rebinding the three UI font ids through
// GfxRenderer::setPreferredFont()/setFallbackFont(), so every screen that
// draws with SMALL/UI_10/UI_12 (the vast majority of UI text, ~900 call
// sites) follows without touching those screens, and measuring/line-height
// follow the same rebound face.
//
// Mapping (effective CJK size SMALL / UI_10 / UI_12):
//   小  : 8 / 8 / 10        中  : 8 / 10 / 12
//   正常: 10 / 12 / 12      大  : 12 / 12 / 12
//   較大: 12 / 12 / 16      特大: 12 / 16 / 16
// CJK assets are 8/10/12pt per family plus one 16pt default-family face
// (SAM_XZ, same charset as the 12pt default) and the 14pt menu faces
// below; there is no 16pt huninn/Iansui subset, and the NOTOSANS_14/16
// ids render at
// 12pt -- so 大 already drew body/title at 12pt, and the two new levels
// spend SAM_XZ: 較大 grows titles, 特大 body too. 16pt text is therefore
// always the default sans face, SMALL is capped at 12pt (status
// bars/footers), and fixed-height rows may clip at the top levels.
// Reader body text, the home clock digits and icon fonts are not UI ids
// and never change.
//
// Reader menu + text-settings list (v3.51): the user asked for the menu
// text half a size step larger than v3.50's bodyText binding (12pt at
// 正常/大, jumping straight to 16pt at 較大). SAM_MENU_FONT_ID is bound
// by applyUiFont() to the selected family's face at
//   小 12pt   中/正常/大 14pt   較大/特大 16pt (SAM_XZ, default face)
// i.e. +2pt over the reader menu's old UI_12 size at every level except
// the top two, which already drew 16pt and stay. The alternate 14pt
// faces are menu-charset subsets (zh-TW UI + src strings + font-name
// chars, see build-samos-ui-fonts.py `menu`); a full UI-charset 14pt
// set for three families (~1.9 MB bitmaps) exceeds the app partition
// headroom. The screens rebind their FreeInkUI FONT_BODY slot to this
// id for the duration of buildScreen() (restoring it after, so the
// shared theme tokens never derive from the menu line height); label,
// value, tab and progress text all follow through bodyText.
//
// Chapter list + reader-menu book title (v3.52) draw at the same menu
// size. Their text is arbitrary book content, so the default 14pt face
// alone carries an expanded charset (menu + UI + Traditional-common,
// build-samos-ui-fonts.py `menu-noto`) as the per-codepoint fallback
// behind either alternate face, and the menu id is size-preferred
// (GfxRenderer::setSizePreferredFont): a title glyph outside the
// selected family's menu charset is filled from the expanded default
// 14pt face, then the full 12pt subset -- that one glyph smaller,
// never blank, and the title never shrinks whole to 12pt.
//
// Fixed-size UI text follows the family too (v3.49): NOTOSANS_14/16 and
// NOTOSERIF_12/14/16/18 are registered to the 12pt default subset in
// main.cpp (their nominal sizes never rendered larger), and
// applyUiFont() binds each to the selected family's 12pt subset, so the
// face follows 系統字型 while the effective size stays exactly as before
// and 系統字號 never reaches them. NOTOSANS_12 stays unbound -- it is the
// built-in reader id -- so its few fixed UI uses keep the default face.
//
// System and reader fonts are independent: on SamOS the SD reader-font
// load/unload paths (SdCardFontSystem::setupUiFallbacks /
// setupTtfUiFallbacks / unloadTtf, SdCardFontManager::unloadAll) never
// touch these UI bindings, and applyUiFont() never touches the reader
// font ids (NOTOSANS_12 and the SD reader faces; the fixed ids above are
// unreachable from getReaderFontId(), whose only built-in result on
// SamOS is NOTOSANS_12). applyUiFont() re-runs at boot, on every home
// entry and on the setting change as a belt-and-braces re-assert.
#include <cstddef>

class GfxRenderer;

namespace sam {

// Font ids for the alternate UI faces, registered in main.cpp next to the
// default CJK_UI_* ids. 'HUN' / 'IAN' + point size.
inline constexpr int SAM_HUNINN_UI_8_FONT_ID = 0x48554E08;
inline constexpr int SAM_HUNINN_UI_10_FONT_ID = 0x48554E0A;
inline constexpr int SAM_HUNINN_UI_12_FONT_ID = 0x48554E0C;
inline constexpr int SAM_IANSUI_UI_8_FONT_ID = 0x49414E08;
inline constexpr int SAM_IANSUI_UI_10_FONT_ID = 0x49414E0A;
inline constexpr int SAM_IANSUI_UI_12_FONT_ID = 0x49414E0C;
// 14pt menu-charset faces (v3.51) + the menu id the two menu screens
// bind their FONT_BODY slot to. 'HUN'/'IAN'/'NOT'/'SAM' + 14.
inline constexpr int SAM_HUNINN_UI_14_FONT_ID = 0x48554E0E;
inline constexpr int SAM_IANSUI_UI_14_FONT_ID = 0x49414E0E;
inline constexpr int SAM_NOTO_UI_14_FONT_ID = 0x4E4F540E;
inline constexpr int SAM_MENU_FONT_ID = 0x53414D0E;
// 16pt SamOS CJK face for the Xiaozhi conversation panel (v2.3): same
// charset as the 8/10/12pt faces, larger glyphs for dialogue.
inline constexpr int SAM_XZ_FONT_ID = 0x584A4910;

void applyUiFont(GfxRenderer& renderer);

// True when every codepoint of text[0..len) can be drawn by the face chain
// UI_12_FONT_ID resolves through under the current family/size setting --
// i.e. the text would not render any missing-glyph box. The union of the
// chain is what counts, mirroring the renderer: whole-run resolution picks
// the best-coverage face and per-codepoint fallback fills the rest, so a
// character missing from the selected alternate subset but present in the
// default backup (e.g. 測 with serif/Iansui) still counts as renderable.
// Used to demote Zhuyin candidates the UI subset cannot draw behind the
// readable ones (KeyboardEntryActivity). Invalid UTF-8 is not renderable;
// if no chain face is registered yet, returns true (no information, do
// not demote everything).
bool uiTextRenderable(GfxRenderer& renderer, const char* text, size_t len);

}  // namespace sam
