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
  static constexpr int kSerifIds[3] = {SAM_SERIF_UI_8_FONT_ID, SAM_SERIF_UI_10_FONT_ID, SAM_SERIF_UI_12_FONT_ID};
  static constexpr int kWenkaiIds[3] = {SAM_WENKAI_UI_8_FONT_ID, SAM_WENKAI_UI_10_FONT_ID,
                                        SAM_WENKAI_UI_12_FONT_ID};
  const int* familyIds = SETTINGS.samUiFontFamily == 1   ? kSerifIds
                         : SETTINGS.samUiFontFamily == 2 ? kWenkaiIds
                                                         : kDefaultIds;

  // {preferred Latin id, CJK size slot} per UI id, by size level.
  struct Binding {
    int preferred;
    int slot;
    int fallbackOverride = 0;  // nonzero: use this face instead of familyIds[slot]
  };
  static constexpr Binding kSmall[3] = {{SMALL_FONT_ID, 0}, {SMALL_FONT_ID, 0}, {UI_10_FONT_ID, 1}};
  static constexpr Binding kMedium[3] = {{SMALL_FONT_ID, 0}, {UI_10_FONT_ID, 1}, {UI_12_FONT_ID, 2}};
  static constexpr Binding kLarge[3] = {{UI_10_FONT_ID, 1}, {UI_12_FONT_ID, 2}, {UI_12_FONT_ID, 2}};
  // Extra large: no 14/16pt alternate-family subsets exist, so UI_10/UI_12
  // use the built-in 14/16pt Noto Sans reader face (Latin+CJK in one face,
  // metrics consistent); SMALL still follows the chosen family at 12pt.
  static constexpr Binding kXLarge[3] = {{UI_12_FONT_ID, 2},
                                         {NOTOSANS_14_FONT_ID, 2, NOTOSANS_14_FONT_ID},
                                         {NOTOSANS_16_FONT_ID, 2, NOTOSANS_16_FONT_ID}};
  static constexpr int kUiIds[3] = {SMALL_FONT_ID, UI_10_FONT_ID, UI_12_FONT_ID};
  const Binding* table = SETTINGS.samUiFontSize == 0   ? kSmall
                         : SETTINGS.samUiFontSize == 2 ? kLarge
                         : SETTINGS.samUiFontSize == 3 ? kXLarge
                                                       : kMedium;
  for (int i = 0; i < 3; ++i) {
    const int slot = table[i].slot;
    renderer.setPreferredFont(kUiIds[i], table[i].preferred);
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
  // Direct users of an alternate id get the same default backup.
  for (int slot = 0; slot < 3; ++slot) {
    renderer.setFallbackFont(kSerifIds[slot], kDefaultIds[slot]);
    renderer.setFallbackFont(kWenkaiIds[slot], kDefaultIds[slot]);
  }
}

}  // namespace sam
#endif  // SAMOS_PRODUCT
