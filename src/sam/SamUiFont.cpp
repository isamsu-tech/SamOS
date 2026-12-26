#ifdef SAMOS_PRODUCT
#include "SamUiFont.h"

#include <GfxRenderer.h>

#include "CrossPointSettings.h"
#include "SdCardFontSystem.h"  // CJK_UI_*_FONT_ID (default face)
#include "fontIds.h"

namespace sam {

void applyUiFont(GfxRenderer& renderer) {
  // CJK face ids by point-size slot {8, 10, 12} per family. The default
  // family is also the backup behind either alternate subset.
  static constexpr int kDefaultIds[3] = {CJK_UI_8_FONT_ID, CJK_UI_10_FONT_ID, CJK_UI_12_FONT_ID};
  static constexpr int kHuninnIds[3] = {SAM_HUNINN_UI_8_FONT_ID, SAM_HUNINN_UI_10_FONT_ID, SAM_HUNINN_UI_12_FONT_ID};
  static constexpr int kIansuiIds[3] = {SAM_IANSUI_UI_8_FONT_ID, SAM_IANSUI_UI_10_FONT_ID,
                                        SAM_IANSUI_UI_12_FONT_ID};
  const int* familyIds = SETTINGS.samUiFontFamily == 1   ? kHuninnIds
                         : SETTINGS.samUiFontFamily == 2 ? kIansuiIds
                                                         : kDefaultIds;

  // {preferred Latin id, CJK size slot} per UI id, by size level.
  struct Binding {
    int preferred;
    int slot;
    int fallbackOverride = 0;  // nonzero: use this face instead of familyIds[slot]
  };
  // Six levels (v3.11): 0..3 are the old 小/中/大/特大 unchanged, renamed
  // 小/中/正常/大; 4 較大 and 5 特大 sit above the old maximum. Asset
  // reality: CJK faces exist at 8/10/12pt per family plus the 16pt
  // default-family SAM_XZ face (same charset); NOTOSANS_14/16 both
  // render at 12pt, so the old maximum already drew UI_10/UI_12 at 12pt.
  // The new steps spend the one larger asset:
  // 較大 grows titles (UI_12) to 16pt, 特大 grows body (UI_10) too.
  // SMALL stays at 12pt in both (status bars / footers would break at
  // 16pt), and the alternate families have no 16pt subset, so 16pt text
  // is the default sans face regardless of the family setting.
  static constexpr Binding kSmall[3] = {{SMALL_FONT_ID, 0}, {SMALL_FONT_ID, 0}, {UI_10_FONT_ID, 1}};
  static constexpr Binding kMedium[3] = {{SMALL_FONT_ID, 0}, {UI_10_FONT_ID, 1}, {UI_12_FONT_ID, 2}};
  static constexpr Binding kNormal[3] = {{UI_10_FONT_ID, 1}, {UI_12_FONT_ID, 2}, {UI_12_FONT_ID, 2}};
  // v3.38: 大/較大 body+title previously overrode the fallback to
  // the default sans reader face, so switching 系統字型 at those
  // sizes changed almost nothing on screen (user report: 切換顯示
  // 好像都差不多). NOTOSANS_14/16 render at 12pt anyway -- the same
  // size as the alternate 12pt subsets -- so the family face wins
  // there at no size cost (the loop below spends familyIds[2]
  // directly; naming NOTOSANS_14/16 alone kept the default face,
  // v3.49). Only the true 16pt SAM_XZ slots （較大 title, 特大
  // body+title) stay default sans: no 16pt alternate subset.
  static constexpr Binding kLarge[3] = {{UI_12_FONT_ID, 2}, {NOTOSANS_14_FONT_ID, 2}, {NOTOSANS_16_FONT_ID, 2}};
  static constexpr Binding kBigger[3] = {{UI_12_FONT_ID, 2},
                                         {NOTOSANS_16_FONT_ID, 2},
                                         {SAM_XZ_FONT_ID, 2, SAM_XZ_FONT_ID}};
  static constexpr Binding kXLarge[3] = {{UI_12_FONT_ID, 2},
                                         {SAM_XZ_FONT_ID, 2, SAM_XZ_FONT_ID},
                                         {SAM_XZ_FONT_ID, 2, SAM_XZ_FONT_ID}};
  static constexpr int kUiIds[3] = {SMALL_FONT_ID, UI_10_FONT_ID, UI_12_FONT_ID};
  const Binding* table = SETTINGS.samUiFontSize == 0   ? kSmall
                         : SETTINGS.samUiFontSize == 2 ? kNormal
                         : SETTINGS.samUiFontSize == 3 ? kLarge
                         : SETTINGS.samUiFontSize == 4 ? kBigger
                         : SETTINGS.samUiFontSize == 5 ? kXLarge
                                                       : kMedium;
  for (int i = 0; i < 3; ++i) {
    const int slot = table[i].slot;
    // NOTOSANS_14/16 as a preferred value names their fontMap entry (the
    // 12pt default subset in main.cpp), not the fixed-id binding below:
    // preferred resolution is one hop, so 大/較大 body/title stayed in the
    // default face for every run it covers, whatever 系統字型 said. Spend
    // the selected family's 12pt face directly -- same effective size.
    const int preferred = (table[i].preferred == NOTOSANS_14_FONT_ID || table[i].preferred == NOTOSANS_16_FONT_ID)
                              ? familyIds[2]
                              : table[i].preferred;
    renderer.setPreferredFont(kUiIds[i], preferred);
    // Alternate subset first, default full subset as backup: a run the
    // subset cannot cover whole resolves to the default face instead.
    if (table[i].fallbackOverride != 0) {
      renderer.setFallbackFont(kUiIds[i], table[i].fallbackOverride, kDefaultIds[slot]);
    } else {
      renderer.setFallbackFont(kUiIds[i], familyIds[slot],
                               familyIds == kDefaultIds ? 0 : kDefaultIds[slot]);
    }
  }
  // Large-title ids keep their Latin face but follow the family at 12pt.
  const int backup12 = familyIds == kDefaultIds ? 0 : kDefaultIds[2];
  renderer.setFallbackFont(CONTROL_18_FONT_ID, familyIds[2], backup12);
  renderer.setFallbackFont(NOTOSANS_18_FONT_ID, familyIds[2], backup12);
  // Fixed-size UI ids (v3.49): NOTOSANS_14/16 and NOTOSERIF_12/14/16/18
  // are all registered to the same 12pt default CJK subset in main.cpp
  // (offlineReaderFontFamily), so their nominal 14/16/18 never rendered
  // larger -- and never followed 系統字型, staying 思源黑體 under 粉圓/芫荽.
  // Bind each to the selected family's existing 12pt subset: the glyph
  // size is unchanged (CJK advance is 25px in all three 12pt faces) and
  // 系統字號 does not reach these ids, so fixed text keeps its size at
  // every size level. Fallback keeps the old coverage: the default full
  // subset behind an alternate (4341 of its 7884 codepoints are outside
  // either alternate subset), then the other alternate; under the
  // default family the two alternates stay as backup, as registered.
  // NOTOSANS_12 is deliberately absent: it is the built-in reader id
  // (the only built-in reader size/family getReaderFontId() can return
  // on SamOS), so rebinding it would change reading text. The six ids
  // here are unreachable from the reader path.
  static constexpr int kFixedIds[] = {NOTOSANS_14_FONT_ID,  NOTOSANS_16_FONT_ID,  NOTOSERIF_12_FONT_ID,
                                      NOTOSERIF_14_FONT_ID, NOTOSERIF_16_FONT_ID, NOTOSERIF_18_FONT_ID};
  const int otherAlt12 = familyIds == kHuninnIds ? kIansuiIds[2] : kHuninnIds[2];
  for (const int fixedId : kFixedIds) {
    renderer.setPreferredFont(fixedId, familyIds[2]);
    renderer.setFallbackFont(fixedId, familyIds == kDefaultIds ? kHuninnIds[2] : kDefaultIds[2],
                             familyIds == kDefaultIds ? kIansuiIds[2] : otherAlt12);
  }
  // Direct users of an alternate id get the same default backup.
  for (int slot = 0; slot < 3; ++slot) {
    renderer.setFallbackFont(kHuninnIds[slot], kDefaultIds[slot]);
    renderer.setFallbackFont(kIansuiIds[slot], kDefaultIds[slot]);
  }
  // Reader menu + text-settings list (v3.51, see SamUiFont.h): half a
  // step above the old bodyText size -- 小 12pt, 中/正常/大 the selected
  // family's 14pt menu face, 較大/特大 16pt SAM_XZ as before. The 14pt
  // faces are menu-charset subsets, so the fallback chain is default
  // 14pt menu face, then the full 12pt default subset: a run with a
  // glyph outside the menu charset renders whole at 12pt instead of
  // blank. At 小 the 12pt alternate subset keeps its usual default
  // backup; at 16pt SAM_XZ already carries the full charset.
  const int family14 = familyIds == kHuninnIds   ? SAM_HUNINN_UI_14_FONT_ID
                       : familyIds == kIansuiIds ? SAM_IANSUI_UI_14_FONT_ID
                                                 : SAM_NOTO_UI_14_FONT_ID;
  const uint8_t sizeLevel = SETTINGS.samUiFontSize;
  if (sizeLevel == 0) {
    renderer.setPreferredFont(SAM_MENU_FONT_ID, familyIds[2]);
    renderer.setFallbackFont(SAM_MENU_FONT_ID, familyIds == kDefaultIds ? kHuninnIds[2] : kDefaultIds[2],
                             familyIds == kDefaultIds ? kIansuiIds[2] : otherAlt12);
  } else if (sizeLevel >= 4) {
    renderer.setPreferredFont(SAM_MENU_FONT_ID, SAM_XZ_FONT_ID);
    renderer.setFallbackFont(SAM_MENU_FONT_ID, kDefaultIds[2]);
  } else {
    renderer.setPreferredFont(SAM_MENU_FONT_ID, family14);
    renderer.setFallbackFont(SAM_MENU_FONT_ID, SAM_NOTO_UI_14_FONT_ID, kDefaultIds[2]);
  }
  // v3.52: the menu id also draws chapter-list rows and the reader
  // menu's book title, whose text is arbitrary book content. Keep the
  // run at the bound menu size/family even when a glyph is outside the
  // menu charset -- per-codepoint fallback fills it from the expanded
  // default 14pt face, then the 12pt subset, instead of best-coverage
  // resolution shrinking the whole title to 12pt.
  renderer.setSizePreferredFont(SAM_MENU_FONT_ID);
  // Direct users of a 14pt menu face get the same chain.
  renderer.setFallbackFont(SAM_HUNINN_UI_14_FONT_ID, SAM_NOTO_UI_14_FONT_ID, kDefaultIds[2]);
  renderer.setFallbackFont(SAM_IANSUI_UI_14_FONT_ID, SAM_NOTO_UI_14_FONT_ID, kDefaultIds[2]);
  renderer.setFallbackFont(SAM_NOTO_UI_14_FONT_ID, kDefaultIds[2]);
}

bool uiTextRenderable(GfxRenderer& renderer, const char* text, const size_t len) {
  if (text == nullptr) return false;
  static constexpr int kDefaultIds[3] = {CJK_UI_8_FONT_ID, CJK_UI_10_FONT_ID, CJK_UI_12_FONT_ID};
  static constexpr int kHuninnIds[3] = {SAM_HUNINN_UI_8_FONT_ID, SAM_HUNINN_UI_10_FONT_ID, SAM_HUNINN_UI_12_FONT_ID};
  static constexpr int kIansuiIds[3] = {SAM_IANSUI_UI_8_FONT_ID, SAM_IANSUI_UI_10_FONT_ID,
                                        SAM_IANSUI_UI_12_FONT_ID};
  const int* familyIds = SETTINGS.samUiFontFamily == 1   ? kHuninnIds
                         : SETTINGS.samUiFontFamily == 2 ? kIansuiIds
                                                         : kDefaultIds;
  // The UI_12 binding applyUiFont() installs, by size level (keep in sync
  // with the tables above): {preferred Latin/CJK id, fallback, backup}.
  // Level 3 （大） spends the selected family's 12pt face as both preferred
  // and fallback; levels 4..5 spend the 16pt default-charset face, so the
  // alternate subset is not in the chain there and only the default
  // backup counts.
  const uint8_t size = SETTINGS.samUiFontSize;
  const int slot = size == 0 ? 1 : 2;
  const int chain[3] = {size == 0   ? UI_10_FONT_ID
                        : size <= 2 ? UI_12_FONT_ID
                        : size == 3 ? familyIds[2]
                                    : SAM_XZ_FONT_ID,
                        size <= 2   ? familyIds[slot]
                        : size == 3 ? familyIds[2]
                                    : SAM_XZ_FONT_ID,
                        kDefaultIds[slot]};
  const auto& fontMap = renderer.getFontMap();
  const EpdFontFamily* faces[3] = {nullptr, nullptr, nullptr};
  int faceCount = 0;
  for (const int id : chain) {
    const auto it = fontMap.find(id);
    if (it != fontMap.end()) faces[faceCount++] = &it->second;
  }
  if (faceCount == 0) return true;  // fonts not registered yet: no info

  const auto* bytes = reinterpret_cast<const unsigned char*>(text);
  size_t i = 0;
  while (i < len) {
    const unsigned char lead = bytes[i];
    uint32_t cp = 0;
    size_t width = 0;
    if (lead < 0x80) {
      cp = lead;
      width = 1;
    } else if ((lead & 0xE0) == 0xC0) {
      cp = lead & 0x1F;
      width = 2;
    } else if ((lead & 0xF0) == 0xE0) {
      cp = lead & 0x0F;
      width = 3;
    } else if ((lead & 0xF8) == 0xF0) {
      cp = lead & 0x07;
      width = 4;
    } else {
      return false;
    }
    if (i + width > len) return false;
    for (size_t j = 1; j < width; ++j) {
      const unsigned char cont = bytes[i + j];
      if ((cont & 0xC0) != 0x80) return false;
      cp = (cp << 6) | (cont & 0x3F);
    }
    i += width;
    bool covered = false;
    for (int f = 0; f < faceCount && !covered; ++f) covered = faces[f]->hasCodepoint(cp);
    if (!covered) return false;
  }
  return true;
}

}  // namespace sam
#endif  // SAMOS_PRODUCT
