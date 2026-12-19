#include "SamProfileActivity.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include <I18n.h>
#include <Utf8.h>

#include <algorithm>
#include <cstring>

#include "CrossPointSettings.h"
#include "SamAvatarPickerActivity.h"
#include "SamHomePhraseActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/SamPageUi.h"
#include "components/SamProfile.h"
#include "components/UITheme.h"

const char* SamProfileActivity::headerTitle() const { return tr(STR_SAM_PROFILE); }

void SamProfileActivity::buildScreen(UiScreen& screen) {
  namespace fui = freeink::ui;
  const auto bounds = pageContentRect();
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(bounds.y), 0,
                  static_cast<int16_t>(renderer.getScreenHeight() - bounds.y - bounds.height), 0});
  const auto& theme = screen.theme();
  auto& target = screen.target();
  screen.insetContent(
      fui::Insets{static_cast<int16_t>(theme.spaceLg * 2), theme.spaceLg, theme.spaceSm, theme.spaceLg});
  const int gap = std::max<int>(12, theme.spaceSm);
  const int bodyHeight = target.lineHeight(theme.bodyText.font);
  const int smallHeight = target.lineHeight(theme.smallText.font);
  const auto black = fui::Paint::solid(fui::Color::Black);
  constexpr uint8_t radius = 6;
  const int selected = SamPageUi::syncNav(nav, listCount());
  const bool focus = showMainTabContentSelection();
  auto small = theme.smallText;
  small.maxLines = 1;
  auto centered = small;
  centered.align = fui::TextAlign::Center;

  // Avatar first, centered, with its own action underneath.
  const int avatarSize = std::min<int>(160, screen.body().width / 3);
  const auto avatarBlock = screen.takeTop(avatarSize + gap + smallHeight, gap * 4);
  const Rect avatar{avatarBlock.x + (avatarBlock.width - avatarSize) / 2, avatarBlock.y, avatarSize, avatarSize};
  SamProfile::drawAvatar(renderer, avatar);
  if (focus && selected == 1)
    target.stroke(SamPageUi::uiRect(Rect{avatar.x - 6, avatar.y - 6, avatar.width + 12, avatar.height + 12}), black,
                  3, static_cast<uint8_t>(avatarSize / 2 + 6));
  target.text(fui::Rect{avatarBlock.x, static_cast<int16_t>(avatar.y + avatarSize + gap), avatarBlock.width,
                        static_cast<int16_t>(smallHeight)},
              tr(STR_SAM_CHANGE_AVATAR), centered);
  screen.frame().hit(avatarBlock, ACTION_ROW, 1, fui::InputTouch);

  // Nickname reads like a field; tapping it or the primary button edits it.
  target.text(screen.takeTop(smallHeight, gap / 2), tr(STR_SAM_NICKNAME), small);
  const int controlHeight = bodyHeight + gap * 2;
  const auto field = screen.takeTop(controlHeight, failed ? gap / 2 : gap * 2);
  target.stroke(field, black, focus && selected == 0 ? 3 : 1, radius);
  auto value = theme.bodyText;
  value.maxLines = 1;
  target.text(fui::Rect{static_cast<int16_t>(field.x + gap), static_cast<int16_t>(field.y + gap),
                        static_cast<int16_t>(field.width - gap * 2), static_cast<int16_t>(bodyHeight)},
              SamProfile::nickname(), value);
  screen.frame().hit(field, ACTION_ROW, 0, fui::InputTouch);
  if (failed) {
    auto error = small;
    error.maxLines = 2;
    target.text(screen.takeTop(smallHeight, gap * 2), tr(STR_SAM_PROFILE_FAILED), error);
  }

  // The home-page note belongs to the person too: same field style, opens its editor.
  target.text(screen.takeTop(smallHeight, gap / 2), tr(STR_SAM_PHRASE_TITLE), small);
  const auto phrase = screen.takeTop(controlHeight, gap * 3);
  target.stroke(phrase, black, focus && selected == 3 ? 3 : 1, radius);
  target.text(fui::Rect{static_cast<int16_t>(phrase.x + gap), static_cast<int16_t>(phrase.y + gap),
                        static_cast<int16_t>(phrase.width - gap * 2), static_cast<int16_t>(bodyHeight)},
              SamProfile::homePhrase(), value);
  screen.frame().hit(phrase, ACTION_ROW, 3, fui::InputTouch);

  const auto primary = screen.takeTop(controlHeight, gap);
  target.fill(primary, black, radius);
  auto inverse = theme.bodyText;
  inverse.align = fui::TextAlign::Center;
  inverse.maxLines = 1;
  inverse.color = fui::Color::White;
  target.text(
      fui::Rect{primary.x, static_cast<int16_t>(primary.y + gap), primary.width, static_cast<int16_t>(bodyHeight)},
      tr(STR_SAM_EDIT_NICKNAME), inverse);
  screen.frame().hit(primary, ACTION_ROW, 0, fui::InputTouch);

  const auto secondary = screen.takeTop(controlHeight, gap);
  target.stroke(secondary, black, focus && selected == 2 ? 3 : 1, radius);
  auto outline = inverse;
  outline.color = fui::Color::Black;
  target.text(fui::Rect{secondary.x, static_cast<int16_t>(secondary.y + gap), secondary.width,
                        static_cast<int16_t>(bodyHeight)},
              tr(STR_SAM_RESET_AVATAR), outline);
  screen.frame().hit(secondary, ACTION_ROW, 2, fui::InputTouch);
}

bool SamProfileActivity::handleCustomInput() {
  if (!waitForConfirmRelease) return false;
  if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) waitForConfirmRelease = false;
  return true;
}

void SamProfileActivity::activateIndex(int index) {
  app.clearTapFlash();
  failed = false;
  if (index == 0) {
    startActivityForResultWith<KeyboardEntryActivity>(
        [this](const ActivityResult& result) {
          waitForConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
          if (result.isCancelled) return;
          const auto* entry = std::get_if<KeyboardResult>(&result.data);
          if (!entry) return;
          RenderLock lock(*this);
          char previous[sizeof(SETTINGS.samNickname)];
          memcpy(previous, SETTINGS.samNickname, sizeof(previous));
          const int length = utf8SafeTruncateBuffer(
              entry->text.c_str(), std::min<int>(entry->text.size(), sizeof(SETTINGS.samNickname) - 1));
          memcpy(SETTINGS.samNickname, entry->text.data(), length);
          SETTINGS.samNickname[length] = '\0';
          failed = !SETTINGS.saveToFile();
          if (failed) memcpy(SETTINGS.samNickname, previous, sizeof(previous));
        },
        tr(STR_SAM_NICKNAME), std::string(SETTINGS.samNickname), sizeof(SETTINGS.samNickname) - 1);
  } else if (index == 1) {
    // SamOS: straight to the SD-card image picker (no built-in avatars).
    // Other products: built-in portraits first, SD import on that page.
    startActivityForResultWith<SamAvatarPickerActivity>([this](const ActivityResult&) {
      waitForConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
      requestUpdate();
    });
  } else if (index == 3) {
    startActivityForResultWith<SamHomePhraseActivity>([this](const ActivityResult&) { requestUpdate(); });
  } else if (index == 2) {
    RenderLock lock(*this);
    failed = !SamProfile::setAvatar("");
    requestUpdate();
  }
}
#endif
