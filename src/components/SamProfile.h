#pragma once
#ifdef SAMOS_LEGACY_PRODUCT
#include "Rect.h"
#include "UiAppHost.h"

namespace SamProfile {
using UiScreen = UiAppHost::UiScreen;
const char* nickname();
const char* homePhrase();
bool setHomePhrase(const std::string& text);
void drawAvatar(const GfxRenderer& renderer, const Rect& rect);
// The default avatar: the brand badge, framed by its own ring.
void drawBrandAvatar(const GfxRenderer& renderer, const Rect& rect);
// Built-in portraits live in the avatar setting as "@avatar:<index>".
// SamOS has none (v1.7 removed the nine v1.6 animals): changing the avatar
// picks an image from the SD card, and a stored "@avatar:<n>" from an older
// build degrades to the default brand avatar (see hasLegacyPresetAvatar).
// Other products keep the eight bitmap portraits in icons/samAvatars.h
// (SamAvatars::COUNT). SD-imported avatars are a separate path either way.
inline constexpr int kPresetAvatarCount =
#ifdef SAMOS_PRODUCT
    0;
#else
    8;
#endif
// Returns the selected portrait, or -1 for the brand badge or an imported image.
int presetAvatarIndex();
// True when the setting still holds a built-in "@avatar:<n>" value. On
// SamOS that is always a legacy value: drawAvatar shows the default and
// the picker prompts for an SD image instead of failing or going blank.
bool hasLegacyPresetAvatar();
void drawPresetAvatar(const GfxRenderer& renderer, const Rect& rect, int index);
// "" restores the brand badge. Saves settings; the previous value returns on failure.
bool setAvatar(const char* value);
// The card's visible rectangle is also its only touch target. avatarSize
// pins the avatar's edge length (centred vertically) so the frame can be
// shorter than the old pad-derived height without shrinking or clipping
// the avatar; 0 keeps the legacy height-minus-padding size.
void drawCard(UiScreen& screen, const GfxRenderer& renderer, freeink::ui::Rect rect, freeink::ui::ActionId action,
              int value = 0, int avatarSize = 0);
bool importAvatar(const std::string& path);
}  // namespace SamProfile
#endif
