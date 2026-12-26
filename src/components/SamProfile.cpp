#include "SamProfile.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include <Bitmap.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <I18n.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <PngToBmpConverter.h>

#include <algorithm>
#include <cstring>

#include "CrossPointSettings.h"
#include "SamBrandMark.h"
#include "SamPageUi.h"
#include "UITheme.h"
#ifdef SAMOS_PRODUCT
#include "icons/samosDefaultAvatar.h"  // SamOS built-in default portrait (no preset picker)
#else
#include "icons/samAvatars.h"  // human bitmap portraits
#endif
#include "util/TimeUtils.h"

namespace SamProfile {
namespace {
bool validAvatarBitmap(HalFile& file, Bitmap& bitmap) {
  if (bitmap.parseHeaders() != BmpReaderError::Ok || bitmap.getWidth() <= 0 || bitmap.getHeight() <= 0) return false;
  const size_t offset = file.position();
  const size_t bytes = static_cast<size_t>(bitmap.getRowBytes()) * bitmap.getHeight();
  return offset <= file.fileSize() && bytes <= file.fileSize() - offset;
}
}  // namespace
const char* nickname() { return SETTINGS.samNickname[0] ? SETTINGS.samNickname : tr(STR_SAM_PROFILE_DEFAULT); }

const char* homePhrase() { return SETTINGS.samHomePhrase[0] ? SETTINGS.samHomePhrase : tr(STR_SAM_HOME_PHRASE); }

bool setHomePhrase(const std::string& text) {
  // The keyboard limits bytes, not glyphs. Reject oversized/control-containing
  // input instead of truncating inside a UTF-8 codepoint; no new heap buffer.
  if (text.size() >= sizeof(SETTINGS.samHomePhrase)) return false;
  for (const unsigned char c : text) {
    if (c < 0x20 || c == 0x7f) return false;
  }
  if (text == SETTINGS.samHomePhrase) return true;
  char previous[sizeof(SETTINGS.samHomePhrase)];
  memcpy(previous, SETTINGS.samHomePhrase, sizeof(previous));
  memcpy(SETTINGS.samHomePhrase, text.c_str(), text.size() + 1);
  if (SETTINGS.saveToFile()) return true;
  memcpy(SETTINGS.samHomePhrase, previous, sizeof(previous));
  return false;
}

namespace {
constexpr char PRESET_PREFIX[] = "@avatar:";
}  // namespace

int presetAvatarIndex() {
  const size_t length = sizeof(PRESET_PREFIX) - 1;
  if (strncmp(SETTINGS.samAvatarPath, PRESET_PREFIX, length) != 0) return -1;
  const char* digits = SETTINGS.samAvatarPath + length;
  if (digits[0] < '0' || digits[0] > '9' || digits[1] != '\0') return -1;
  const int index = digits[0] - '0';
  return index < kPresetAvatarCount ? index : -1;
}

bool hasLegacyPresetAvatar() {
  // Any "@avatar:" value at all: well-formed ones are legacy on SamOS
  // (kPresetAvatarCount == 0), malformed ones should degrade the same way
  // instead of being opened as an SD path on every draw.
  return strncmp(SETTINGS.samAvatarPath, PRESET_PREFIX, sizeof(PRESET_PREFIX) - 1) == 0;
}

void drawPresetAvatar(const GfxRenderer& renderer, const Rect& rect, const int index) {
  const int size = std::max(0, std::min(rect.width, rect.height));
  if (!size) return;
#ifdef SAMOS_PRODUCT
  // No built-in avatars on SamOS (v1.7): any legacy index degrades to the
  // default brand avatar instead of drawing nothing.
  (void)index;
  drawBrandAvatar(renderer, rect);
  return;
#else
  if (index < 0 || index >= kPresetAvatarCount) return;
  // Line art like the brand badge: 1:1 at the source size, area-sampled below it
  // so strokes stay even instead of breaking up.
  constexpr int SOURCE = SamAvatars::SIZE;
  const int drawn = std::min(size, SOURCE);
  const int x0 = rect.x + (size - drawn) / 2, y0 = rect.y + (size - drawn) / 2;
  const uint8_t* bits = SamAvatars::ALL[index];
  const auto ink = [bits](const int x, const int y) {
    return (bits[y * (SOURCE / 8) + x / 8] & (0x80 >> (x % 8))) == 0;
  };
  for (int y = 0; y < drawn; ++y) {
    const int sy0 = y * SOURCE / drawn, sy1 = std::max(sy0 + 1, (y + 1) * SOURCE / drawn);
    for (int x = 0; x < drawn; ++x) {
      const int sx0 = x * SOURCE / drawn, sx1 = std::max(sx0 + 1, (x + 1) * SOURCE / drawn);
      int covered = 0;
      for (int sy = sy0; sy < sy1; ++sy)
        for (int sx = sx0; sx < sx1; ++sx) covered += ink(sx, sy) ? 1 : 0;
      if (covered * 16 >= 7 * (sy1 - sy0) * (sx1 - sx0)) renderer.drawPixel(x0 + x, y0 + y, true);
    }
  }
  renderer.maskRoundedRectOutsideCorners(rect.x, rect.y, size, size, size / 2);
  renderer.drawRoundedRect(rect.x, rect.y, size, size, std::max(2, size / 48), size / 2, true);
#endif
}

bool setAvatar(const char* value) {
  char previous[sizeof(SETTINGS.samAvatarPath)];
  memcpy(previous, SETTINGS.samAvatarPath, sizeof(previous));
  strncpy(SETTINGS.samAvatarPath, value, sizeof(SETTINGS.samAvatarPath) - 1);
  SETTINGS.samAvatarPath[sizeof(SETTINGS.samAvatarPath) - 1] = '\0';
  if (SETTINGS.saveToFile()) return true;
  memcpy(SETTINGS.samAvatarPath, previous, sizeof(previous));
  return false;
}

void drawBrandAvatar(const GfxRenderer& renderer, const Rect& rect) {
  const int size = std::max(0, std::min(rect.width, rect.height));
  if (!size) return;
#ifdef SAMOS_PRODUCT
  // SamOS default avatar: built-in 1-bit cartoon portrait (see
  // icons/samosDefaultAvatar.h), area-sampled like drawPresetAvatar so
  // strokes stay even below the source size; above it the same mapping
  // replicates source pixels, so any disc size is filled edge to edge.
  constexpr int SOURCE = SamosDefaultAvatar::SIZE;
  const uint8_t* bits = SamosDefaultAvatar::BITS;
  const auto ink = [bits](const int x, const int y) {
    return (bits[y * (SOURCE / 8) + x / 8] & (0x80 >> (x % 8))) == 0;
  };
  for (int y = 0; y < size; ++y) {
    const int sy0 = y * SOURCE / size, sy1 = std::max(sy0 + 1, (y + 1) * SOURCE / size);
    for (int x = 0; x < size; ++x) {
      const int sx0 = x * SOURCE / size, sx1 = std::max(sx0 + 1, (x + 1) * SOURCE / size);
      int covered = 0;
      for (int sy = sy0; sy < sy1; ++sy)
        for (int sx = sx0; sx < sx1; ++sx) covered += ink(sx, sy) ? 1 : 0;
      if (covered * 16 >= 7 * (sy1 - sy0) * (sx1 - sx0)) renderer.drawPixel(rect.x + x, rect.y + y, true);
    }
  }
  renderer.maskRoundedRectOutsideCorners(rect.x, rect.y, size, size, size / 2);
  renderer.drawRoundedRect(rect.x, rect.y, size, size, std::max(2, size / 48), size / 2, true);
#else
  // Approved portrait/dog badge as the initial avatar; changing this personal
  // image never replaces the immutable full boot/standby brand mark. The
  // badge's own ring is the avatar edge, so no second outline is drawn.
  SamBrandMark::drawBadge(renderer, Rect{rect.x, rect.y, size, size});
  renderer.maskRoundedRectOutsideCorners(rect.x, rect.y, size, size, size / 2);
#endif
}

void drawAvatar(const GfxRenderer& renderer, const Rect& rect) {
  const int size = std::max(0, std::min(rect.width, rect.height));
  if (!size) return;
  if (const int preset = presetAvatarIndex(); preset >= 0) {
    drawPresetAvatar(renderer, rect, preset);
    return;
  }
  bool painted = false;
  // Legacy built-in index (SamOS): show the default, never open it as a path.
  if (SETTINGS.samAvatarPath[0] && !hasLegacyPresetAvatar()) {
    HalFile file;
    if (Storage.openFileForRead("PROFILE", SETTINGS.samAvatarPath, file)) {
      // Bitmap already owns bounded reusable row scratch, not a full image.
      Bitmap bitmap(file);
      if (validAvatarBitmap(file, bitmap)) {
        painted = renderer.drawBitmapCropToFill(bitmap, rect.x, rect.y, size, size);
      }
    }
  }
  if (!painted) {
    drawBrandAvatar(renderer, rect);
    return;
  }
  // Imported photos get one even ring, scaled with the avatar.
  renderer.maskRoundedRectOutsideCorners(rect.x, rect.y, size, size, size / 2);
  renderer.drawRoundedRect(rect.x, rect.y, size, size, std::max(2, size / 48), size / 2, true);
}

void drawCard(UiScreen& screen, const GfxRenderer& renderer, freeink::ui::Rect rect, freeink::ui::ActionId action,
              int value, int avatarSize) {
  namespace fui = freeink::ui;
  const auto& theme = screen.theme();
  auto& target = screen.target();
  const int gap = std::max<int>(12, theme.spaceSm);
  const int pad = gap + gap / 2;
  SamPageUi::card(target, rect, false);
  const int size = avatarSize > 0 ? std::min<int>(avatarSize, rect.height) : std::max<int>(0, rect.height - pad * 2);
  drawAvatar(renderer, Rect{rect.x + pad, rect.y + (rect.height - size) / 2, size, size});
  const int bodyHeight = target.lineHeight(theme.bodyText.font);
  const int smallHeight = target.lineHeight(theme.smallText.font);
  const int x = rect.x + pad * 2 + size;
  const int width = rect.right() - x - pad - 24;
  const int top = rect.y + (rect.height - bodyHeight - smallHeight - gap / 2) / 2;
  auto name = theme.bodyText;
  name.bold = true;
  name.maxLines = 1;
  {
    SamPageUi::Bold bold(renderer, 1);
    target.text(fui::Rect{static_cast<int16_t>(x), static_cast<int16_t>(top), static_cast<int16_t>(width),
                          static_cast<int16_t>(bodyHeight)},
                nickname(), name);
  }
  auto detail = theme.smallText;
  detail.maxLines = 1;
  target.text(fui::Rect{static_cast<int16_t>(x), static_cast<int16_t>(top + bodyHeight + gap / 2),
                        static_cast<int16_t>(width), static_cast<int16_t>(smallHeight)},
              tr(STR_SAM_PROFILE), detail);
  SamPageUi::chevron(target, fui::Rect{static_cast<int16_t>(rect.right() - 24 - pad), rect.y, 24, rect.height});
  if (action != fui::NO_ACTION) screen.frame().hit(rect, action, static_cast<int16_t>(value), fui::InputTouch);
}

bool importAvatar(const std::string& path) {
  if (path.size() > 512 || path.empty() || path.front() != '/') return false;
  const bool png = FsHelpers::hasPngExtension(path);
  const bool jpg = FsHelpers::hasJpgExtension(path);
  if (!png && !jpg && !FsHelpers::hasBmpExtension(path)) return false;
  // Alternate private slots: failure never truncates the currently used avatar.
  constexpr const char* slotA = "/.crosspoint/sam-avatar-a.bmp";
  constexpr const char* slotB = "/.crosspoint/sam-avatar-b.bmp";
  const char* target = strcmp(SETTINGS.samAvatarPath, slotA) == 0 ? slotB : slotA;
  if (path == target) return false;
  if (!Storage.ensureDirectoryExists("/.crosspoint")) return false;
  bool ok = false;
  {
    HalFile input, output;
    if (!Storage.openFileForRead("PROFILE", path, input) || input.isDirectory() || input.fileSize() == 0 ||
        input.fileSize() > 16 * 1024 * 1024)
      return false;
    if (!png && !jpg) {
      Bitmap bitmap(input);
      if (!validAvatarBitmap(input, bitmap) || input.fileSize() > 2 * 1024 * 1024 || !input.seek(0)) return false;
    }
    if (!Storage.openFileForWrite("PROFILE", target, output)) return false;
    if (png) {
      ok = PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(input, output, 128, 128);
    } else if (jpg) {
      ok = JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(input, output, 128, 128);
    } else {
      // Small stack chunk instead of a heap copy of the user's original image.
      uint8_t chunk[512];
      size_t remaining = input.fileSize();
      ok = true;
      while (remaining) {
        const size_t count = std::min(remaining, sizeof(chunk));
        if (input.read(chunk, count) != static_cast<int>(count) || output.write(chunk, count) != count) {
          ok = false;
          break;
        }
        remaining -= count;
      }
    }
    output.flush();
  }
  if (!ok) {
    LOG_ERR("PROFILE", "avatar import failed");
    return false;
  }
  {
    HalFile file;
    if (!Storage.openFileForRead("PROFILE", target, file)) return false;
    Bitmap bitmap(file);
    if (!validAvatarBitmap(file, bitmap)) return false;
  }
  return setAvatar(target);
}
}  // namespace SamProfile
#endif
