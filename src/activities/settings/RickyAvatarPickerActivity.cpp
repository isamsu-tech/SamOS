#include "RickyAvatarPickerActivity.h"
#ifdef RICKYOS_PRODUCT
#include <I18n.h>

#include <algorithm>
#include <cstdio>

#include "CrossPointSettings.h"
#include "activities/home/FileBrowserActivity.h"
#include "components/RickyPageUi.h"
#include "components/RickyProfile.h"
#include "components/UITheme.h"
#include "util/RickyStorageLayout.h"

const char* RickyAvatarPickerActivity::headerTitle() const { return tr(STR_RICKY_CHANGE_AVATAR); }

#ifdef SAMOS_PRODUCT
void RickyAvatarPickerActivity::onEnter() {
  UiListActivity::onEnter();
  // No built-in avatars to choose from: go straight to the SD picker.
  // Cancelling returns to the profile page (legacy built-in settings
  // land on the fallback screen below instead, with the prompt).
  launchImport();
}
#endif

void RickyAvatarPickerActivity::buildScreen(UiScreen& screen) {
#ifdef SAMOS_PRODUCT
  // Fallback/retry screen only: the SD picker is launched from onEnter,
  // so this shows when importing failed or a legacy "@avatar:<n>" setting
  // needs the prompt. It previews the current avatar (the default brand
  // avatar for a legacy index) above the one SD-card action.
  namespace fui = freeink::ui;
  const auto bounds = pageContentRect();
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(bounds.y), 0,
                  static_cast<int16_t>(renderer.getScreenHeight() - bounds.y - bounds.height), 0});
  const auto& theme = screen.theme();
  auto& target = screen.target();
  screen.insetContent(fui::Insets{static_cast<int16_t>(theme.spaceLg * 2), theme.spaceLg, theme.spaceSm,
                                  theme.spaceLg});
  const int gap = std::max<int>(12, theme.spaceSm);
  const int pad = gap + gap / 2;
  const int bodyHeight = target.lineHeight(theme.bodyText.font);
  const int smallHeight = target.lineHeight(theme.smallText.font);
  const int selected = RickyPageUi::syncNav(nav, listCount());
  const bool focus = showMainTabContentSelection();

  const int avatarSize = std::min<int>(160, screen.body().width / 2);
  const auto avatarBlock = screen.takeTop(avatarSize, gap * 2);
  RickyProfile::drawAvatar(
      renderer, Rect{avatarBlock.x + (avatarBlock.width - avatarSize) / 2, avatarBlock.y, avatarSize, avatarSize});

  auto hint = theme.smallText;
  hint.align = fui::TextAlign::Center;
  hint.maxLines = 2;
  if (RickyProfile::hasLegacyPresetAvatar())
    target.text(screen.takeTop(smallHeight * 2, gap), tr(STR_RICKY_AVATAR_LEGACY_HINT), hint);
  if (failed) target.text(screen.takeTop(smallHeight * 2, gap), tr(STR_RICKY_PROFILE_FAILED), hint);

  const auto import = screen.takeTop(bodyHeight + pad * 2, 0);
  RickyPageUi::card(target, import, focus && selected == IMPORT);
  auto label = theme.bodyText;
  label.maxLines = 1;
  target.text(fui::Rect{static_cast<int16_t>(import.x + pad), static_cast<int16_t>(import.y + pad),
                        static_cast<int16_t>(import.width - pad * 2 - 24), static_cast<int16_t>(bodyHeight)},
              tr(STR_RICKY_AVATAR_TYPES), label);
  RickyPageUi::chevron(target, fui::Rect{static_cast<int16_t>(import.right() - 24 - pad), import.y, 24, import.height});
  screen.frame().hit(import, ACTION_ROW, IMPORT, fui::InputTouch);
#else
  namespace fui = freeink::ui;
  const auto bounds = pageContentRect();
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(bounds.y), 0,
                  static_cast<int16_t>(renderer.getScreenHeight() - bounds.y - bounds.height), 0});
  const auto& theme = screen.theme();
  auto& target = screen.target();
  screen.insetContent(fui::Insets{static_cast<int16_t>(theme.spaceLg), theme.spaceLg, theme.spaceSm, theme.spaceLg});
  const int gap = std::max<int>(12, theme.spaceSm);
  const int pad = gap + gap / 2;
  const int bodyHeight = target.lineHeight(theme.bodyText.font);
  const int smallHeight = target.lineHeight(theme.smallText.font);
  const auto black = fui::Paint::solid(fui::Color::Black);
  const int selected = RickyPageUi::syncNav(nav, listCount());
  const bool focus = showMainTabContentSelection();
  const int current = RickyProfile::presetAvatarIndex();
  const bool brand = SETTINGS.rickyAvatarPath[0] == '\0';

  if (failed) {
    auto error = theme.smallText;
    error.maxLines = 2;
    target.text(screen.takeBottom(smallHeight * 2, gap), tr(STR_RICKY_PROFILE_FAILED), error);
  }
  // Three columns of round portraits, at most the art's native size.
  constexpr int columns = 3;
  const int rows = (1 + RickyProfile::kPresetAvatarCount + columns - 1) / columns;
  const int importHeight = bodyHeight + pad * 2;
  const int cellWidth = (screen.body().width - gap * (columns - 1)) / columns;
  const int cellHeight =
      std::min<int>(cellWidth, (screen.body().height - importHeight - gap * 2 - gap * (rows - 1)) / rows);
  const auto body = screen.takeTop(cellHeight * rows + gap * (rows - 1), gap * 2);
  // Cap at the bitmap portraits' native 160 px.
  const int avatar = std::min<int>(160, cellHeight - gap * 2);
  for (int i = 0; i < 1 + RickyProfile::kPresetAvatarCount; ++i) {
    const fui::Rect cell{static_cast<int16_t>(body.x + i % columns * (cellWidth + gap)),
                         static_cast<int16_t>(body.y + i / columns * (cellHeight + gap)),
                         static_cast<int16_t>(cellWidth), static_cast<int16_t>(cellHeight)};
    const Rect disc{cell.x + (cell.width - avatar) / 2, cell.y + (cell.height - avatar) / 2, avatar, avatar};
    if (i == 0)
      RickyProfile::drawBrandAvatar(renderer, disc);
    else
      RickyProfile::drawPresetAvatar(renderer, disc, i - 1);
    // The chosen portrait wears a second, outer ring; key focus frames the cell.
    if ((i == 0 && brand) || (i > 0 && current == i - 1))
      target.stroke(RickyPageUi::uiRect(Rect{disc.x - 7, disc.y - 7, disc.width + 14, disc.height + 14}), black, 3,
                    static_cast<uint8_t>(avatar / 2 + 7));
    if (focus && selected == i) target.stroke(cell, black, 2, RickyPageUi::CARD_RADIUS);
    screen.frame().hit(cell, ACTION_ROW, i, fui::InputTouch);
  }
  // Importing stays available right under the built-in choices.
  const auto import = screen.takeTop(importHeight, 0);
  RickyPageUi::card(target, import, focus && selected == IMPORT);
  auto label = theme.bodyText;
  label.maxLines = 1;
  target.text(fui::Rect{static_cast<int16_t>(import.x + pad), static_cast<int16_t>(import.y + pad),
                        static_cast<int16_t>(import.width - pad * 2 - 24), static_cast<int16_t>(bodyHeight)},
              tr(STR_RICKY_AVATAR_TYPES), label);
  RickyPageUi::chevron(target, fui::Rect{static_cast<int16_t>(import.right() - 24 - pad), import.y, 24, import.height});
  screen.frame().hit(import, ACTION_ROW, IMPORT, fui::InputTouch);
#endif
}

bool RickyAvatarPickerActivity::handleCustomInput() {
  if (!waitForConfirmRelease) return false;
  if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) waitForConfirmRelease = false;
  return true;
}

void RickyAvatarPickerActivity::launchImport() {
  app.clearTapFlash();
  failed = false;
  startActivityForResultWith<FileBrowserActivity>(
      [this](const ActivityResult& result) {
        waitForConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
        if (result.isCancelled) {
#ifdef SAMOS_PRODUCT
          // Back from the SD picker goes straight to the profile page,
          // unless a legacy built-in index still needs the prompt screen.
          if (!RickyProfile::hasLegacyPresetAvatar()) finish();
#endif
          return;
        }
        const auto* entry = std::get_if<FilePathResult>(&result.data);
        if (!entry) {
#ifdef SAMOS_PRODUCT
          if (!RickyProfile::hasLegacyPresetAvatar()) finish();
#endif
          return;
        }
        RenderLock lock(*this);
        closeRouting();
        GUI.drawPopup(renderer, tr(STR_RICKY_AVATAR_IMPORTING));
        failed = !RickyProfile::importAvatar(entry->path);
        if (!failed) finish();
        // On failure stay here: SamOS shows the fallback screen with the
        // error and the SD action to retry; other products redraw the grid.
      },
      RickyStorageLayout::IMAGES, FileBrowserActivity::Mode::PickAvatar);
}

void RickyAvatarPickerActivity::activateIndex(const int index) {
#ifdef SAMOS_PRODUCT
  if (index == IMPORT) launchImport();
#else
  app.clearTapFlash();
  failed = false;
  if (index == IMPORT) {
    launchImport();
    return;
  }
  char value[16] = "";
  if (index > 0) snprintf(value, sizeof(value), "@avatar:%d", index - 1);
  {
    RenderLock lock(*this);
    failed = !RickyProfile::setAvatar(value);
  }
  if (failed)
    requestUpdate();
  else
    finish();
#endif
}
#endif
