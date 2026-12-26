#ifdef SAMOS_PRODUCT
#include "MusicActivity.h"

#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <utility>

#include "CrossPointSettings.h"
#include "RecentBooksStore.h"
#include "fontIds.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/StatusBarSpec.h"
#include "components/UITheme.h"
#include "sam/SamBtAudio.h"
#include "sam/SamRadio.h"
#include "util/TimeUtils.h"

// NOTE (v3.12): labels that already have i18n keys go through tr() as
// before. The new mockup labels （讀書 / 歌曲清單 / 播放畫面 / 配對耳機 …)
// have no keys yet and this change is restricted to the two MusicActivity
// files, so they are zh-TW literals for now (SamOS ships zh-TW only);
// add i18n keys and switch them to tr() when the translation files
// are next touched.

namespace {
constexpr int kMargin = 16;       // card/disc side margin: card as large as possible
constexpr int kHeaderH = 56;      // house icon / 音樂 / 耳機 row (v3.37 mockup)
constexpr int kModeRowH = 36;     // play-mode switch row under the card
constexpr int kBottomH = 40;      // bottom row: clock left, battery right (no hint text, v3.37)
constexpr int kVolPctH = 32;      // volume % centred under the disc, outside it (v3.37)
constexpr int kGap = 8;
constexpr int kRowH = 46;         // track-list row
constexpr int kRowGap = 6;
constexpr int kPairRowH = 56;     // pairing device row

bool inRect(int x, int y, const Rect& rect) {
  return x >= rect.x && x < rect.x + rect.width && y >= rect.y && y < rect.y + rect.height;
}

void formatTime(uint32_t ms, char* buf, size_t cap) {
  const uint32_t sec = ms / 1000;
  snprintf(buf, cap, "%u:%02u", static_cast<unsigned>(sec / 60), static_cast<unsigned>(sec % 60));
}

const char* safeText(const char* text) { return text != nullptr ? text : ""; }

// Card first line (v3.37): the connected headphone's name when it has
// one, otherwise 耳機已連線 / 耳機未連線 -- never a transient status
// (連線中 / 重連中 …) and never a stale name after a drop (v3.25:
// targetName is kept for the saved-row match, and showing it made
// the card look connected while actually disconnected). The pairing
// page still shows the detailed status via headphoneStatus().
std::string headphoneName() {
  if (!SamBtAudio::connected()) return "耳機未連線";
  const char* name = safeText(SamBtAudio::deviceName());
  return name[0] != '\0' ? std::string(name) : std::string("耳機已連線");
}

std::string headphoneStatus() {
  const char* status = safeText(SamBtAudio::statusText());
  if (status[0] != '\0') return status;
  if (SamBtAudio::connected()) return "耳機已連線";
  if (SamBtAudio::pairing()) return "耳機配對中";
  return "耳機未連線";
}

// Pairing rows: saved (paired) headphones first, most recent first,
// then scanned devices that are not already saved (v3.20).
struct PairRow {
  bool saved;
  int index;  // index into saved list or scanned list
};

int pairRowCount() {
  int total = SamBtAudio::savedCount();
  for (int i = 0; i < SamBtAudio::deviceCount(); ++i) {
    const std::string addr = safeText(SamBtAudio::deviceAddrAt(i));
    bool alreadySaved = false;
    for (int j = 0; j < SamBtAudio::savedCount(); ++j) {
      if (addr == safeText(SamBtAudio::savedAddrAt(j))) alreadySaved = true;
    }
    if (!alreadySaved) total++;
  }
  return total;
}

PairRow pairRowAt(int row) {
  const int saved = SamBtAudio::savedCount();
  if (row < saved) return {true, row};
  int scannedRow = row - saved;
  for (int i = 0; i < SamBtAudio::deviceCount(); ++i) {
    const std::string addr = safeText(SamBtAudio::deviceAddrAt(i));
    bool alreadySaved = false;
    for (int j = 0; j < saved; ++j) {
      if (addr == safeText(SamBtAudio::savedAddrAt(j))) alreadySaved = true;
    }
    if (alreadySaved) continue;
    if (scannedRow == 0) return {false, i};
    scannedRow--;
  }
  return {false, -1};
}

int pairRowWindowStart(int total, int visible, int selected) {
  if (total <= visible) return 0;
  return std::clamp(selected - visible + 1, 0, total - visible);
}

const char* savedRowStatus(int savedIndex) {
  const std::string addr = safeText(SamBtAudio::savedAddrAt(savedIndex));
  const bool isTarget = !addr.empty() && addr == safeText(SamBtAudio::deviceAddr());
  // Target row mirrors the global status (已連線 / 已斷線・重連中 /
  // 重連中 / 連線中); after 重連失敗 it falls back to 已配對 so the
  // row reads tappable again (v3.22).
  if (isTarget && (SamBtAudio::connected() || SamBtAudio::recovering() ||
                   (SamBtAudio::pairing() && !SamBtAudio::scanning()))) {
    return SamBtAudio::statusText();
  }
  return "已配對";
}

struct Layout {
  Rect headerHome;     // header left: house icon, back to home (music keeps playing)
  Rect btStatus;       // header right: 耳機 label, opens the pairing face
  Rect card;           // the large rounded card (playing / list face)
  Rect cardBtName;     // headphone name area inside the card (tap = pairing)
  Rect progressBar;    // playing face seek bar (tap/drag = seek)
  Rect modeButton;     // play-mode icon + label, outside card, lower right
  Rect readerButton;   // enlarged book tap target under the card, left: back to reading
  int bookIconCx = 0;  // book glyph centre (drawn lower than the mode row)
  int bookIconCy = 0;
  Rect prevPage;       // list face pager (inside card, inset from edges)
  Rect nextPage;
  int listRowsTop = 0;
  int rowsPerPage = 1;
  // Control disc.
  int discCx = 0;
  int discCy = 0;
  int discR = 0;
  int centreR = 0;
  // Touch partition of the whole disc (v3.13, per the user's zone
  // diagram): horizontal boundaries one third / two thirds down the
  // disc diameter. The centre black circle wins over every zone.
  int discZoneTopY = 0;     // y < this (outside centre): toggle card face
  int discZoneBottomY = 0;  // y >= this (outside centre): volume - / +
  // Drawing anchors only (label/glyph placement); hit-testing uses the
  // partition above, not these rects, so no part of the disc is dead.
  Rect discToggle;  // top label: 歌曲清單 / 播放畫面
  Rect discPrev;    // left glyph anchor: previous track
  Rect discNext;    // right glyph anchor: next track
  Rect volMinus;    // bottom-left label anchor: volume -
  Rect volPlus;     // bottom-right label anchor: volume +
  // Pairing face (replaces card + disc).
  Rect pairPanel;
  Rect pairAction;  // 中斷連線 when connected, 重新掃描 otherwise
  int pairRowsTop = 0;
  int pairRowsVisible = 1;
};

// Geometry for the 480x800 portrait mockup (v3.37), derived from the
// real screen size: header 56, card fills everything the mode row,
// disc, volume-% line and bottom clock/battery row do not need, disc
// diameter ~2/3 of the width. Drawing and hit-testing
// both read this struct; the disc is hit-tested as one partitioned
// circle (see discZoneAt), the other hit rects keep >= 6 px between
// them.
Layout layoutFor(const GfxRenderer& renderer) {
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  Layout layout;
  layout.headerHome = Rect{0, 0, 88, kHeaderH};
  layout.btStatus = Rect{sw - 88, 0, 88, kHeaderH};
  const int cardY = kHeaderH + kGap;
  const int discD = std::clamp(std::min(sw * 2 / 3, sh * 2 / 5), 200, 340);
  const int cardH = sh - cardY - kBottomH - kVolPctH - kModeRowH - discD - 3 * kGap;
  layout.card = Rect{kMargin, cardY, sw - 2 * kMargin, cardH};
  // Headphone name sits at the top of both card faces (centred on the
  // playing face, right-aligned on the list face); one generous tap area
  // across the card top covers both.
  layout.cardBtName = Rect{layout.card.x + 12, layout.card.y + 6, layout.card.width - 24, 48};
  layout.progressBar = Rect{layout.card.x + 28, layout.card.y + 202, layout.card.width - 56, 9};
  const int modeY = cardY + cardH + kGap;
  layout.modeButton = Rect{sw / 2, modeY - 14, sw / 2, 72};  // v3.30 large tap: icon+centred label
  // Book icon (v3.37, where the house used to sit) a touch lower
  // than the play-mode row (v3.20 request) with the same enlarged
  // tap target. The touch rect stays left of the disc and below the
  // card, so it steals no other zone.
  layout.readerButton = Rect{0, modeY - 14, 104, 72};  // v3.30 large tap
  layout.bookIconCx = kMargin + 36;
  layout.bookIconCy = modeY + 6 + kModeRowH / 2;
  // List face: header line, rows, then the pager inset from the card
  // edges (not貼邊）.
  const int pagerH = 44;
  layout.listRowsTop = layout.card.y + 58;
  const int rowsAvail = layout.card.y + cardH - pagerH - 10 - layout.listRowsTop;
  layout.rowsPerPage = std::max(1, (rowsAvail + kRowGap) / (kRowH + kRowGap));
  const int pagerY = layout.card.y + cardH - pagerH - 6;
  layout.prevPage = Rect{layout.card.x + 14, pagerY, 104, pagerH};
  layout.nextPage = Rect{layout.card.x + layout.card.width - 118, pagerY, 104, pagerH};
  // Disc.
  layout.discR = discD / 2;
  layout.discCx = sw / 2;
  layout.discCy = modeY + kModeRowH + kGap + layout.discR;
  layout.centreR = discD * 22 / 100;
  const int cx = layout.discCx;
  const int cy = layout.discCy;
  const int cr = layout.centreR;
  // Zone boundaries at 1/3 and 2/3 of the diameter: cy -/+ discR/3.
  // On 480x800 (discR 160, cy 596) that is y 543 / 649, giving three
  // ~107 px bands; the drawn label/glyph centres (toggle cy-112,
  // prev/next cy, -/+ cy+92, 音量 cy+137) each sit inside their zone.
  layout.discZoneTopY = cy - layout.discR / 3;
  layout.discZoneBottomY = cy + layout.discR / 3;
  layout.discToggle = Rect{cx - 96, cy - layout.discR + 12, 192, layout.discR - cr - 18};
  layout.discPrev = Rect{cx - layout.discR + 10, cy - 46, layout.discR - cr - 16, 92};
  layout.discNext = Rect{cx + cr + 6, cy - 46, layout.discR - cr - 16, 92};
  // Reference layout: - lower-left, + lower-right on one row below the
  // centre circle, 音量 centred beneath them near the disc's bottom arc.
  const int volY = cy + cr + 2;
  // Glyph centres at cx -/+ 78 (moved inward from -/+ 95 so the
  // enlarged -/+ do not crowd the disc's outer circle; touch zones
  // are discZoneAt bands and do not follow these rects).
  layout.volMinus = Rect{cx - 109, volY, 62, 40};
  layout.volPlus = Rect{cx + 47, volY, 62, 40};
  // Pairing face.
  layout.pairPanel = Rect{kMargin, cardY, sw - 2 * kMargin, sh - cardY - kBottomH - kGap};
  layout.pairAction = Rect{layout.pairPanel.x + layout.pairPanel.width - 150, layout.pairPanel.y + 58, 132, 48};
  layout.pairRowsTop = layout.pairPanel.y + 122;
  // v3.50: the scan-diagnostics block that used to reserve the panel
  // bottom (v3.14) is gone; device rows use the full panel height.
  // +kRowGap: n rows need n*kPairRowH + (n-1)*kRowGap (480x800 fits 9).
  layout.pairRowsVisible = std::max(
      1, (layout.pairPanel.y + layout.pairPanel.height - 14 - layout.pairRowsTop + kRowGap) / (kPairRowH + kRowGap));
  return layout;
}

// Which disc zone a tap falls in, per the user's partition diagram:
//   top third          -> 歌曲清單 / 播放畫面 toggle
//   middle band left   -> previous track, right -> next track
//   centre black disc  -> play / pause (checked first: it straddles
//                         both horizontal boundaries)
//   bottom third       -> volume - left of the centre line, + right
//                         (so tapping 音量 itself also steps volume)
// Taps outside the drawn circle are not disc taps at all.
enum class DiscZone : uint8_t { None, Toggle, Centre, Prev, Next, VolMinus, VolPlus };

DiscZone discZoneAt(const Layout& layout, int x, int y) {
  const int dx = x - layout.discCx;
  const int dy = y - layout.discCy;
  const int dist2 = dx * dx + dy * dy;
  if (dist2 > layout.discR * layout.discR) return DiscZone::None;
  if (dist2 <= layout.centreR * layout.centreR) return DiscZone::Centre;
  if (y < layout.discZoneTopY) return DiscZone::Toggle;
  if (y >= layout.discZoneBottomY) return x < layout.discCx ? DiscZone::VolMinus : DiscZone::VolPlus;
  return x < layout.discCx ? DiscZone::Prev : DiscZone::Next;
}

void drawCentred(const GfxRenderer& renderer, int fontId, const Rect& rect, const char* text,
                 EpdFontFamily::Style style = EpdFontFamily::REGULAR, bool black = true) {
  const std::string shown = renderer.truncatedText(fontId, text, std::max(1, rect.width - 8), style);
  const int tw = renderer.getTextWidth(fontId, shown.c_str(), style);
  const int th = renderer.getLineHeight(fontId);
  renderer.drawText(fontId, rect.x + (rect.width - tw) / 2, rect.y + (rect.height - th) / 2, shown.c_str(), black,
                    style);
}

void drawRightAligned(const GfxRenderer& renderer, int fontId, const Rect& rect, const char* text,
                      EpdFontFamily::Style style = EpdFontFamily::REGULAR, bool black = true) {
  const std::string shown = renderer.truncatedText(fontId, text, std::max(1, rect.width - 4), style);
  const int tw = renderer.getTextWidth(fontId, shown.c_str(), style);
  const int th = renderer.getLineHeight(fontId);
  renderer.drawText(fontId, rect.x + rect.width - tw, rect.y + (rect.height - th) / 2, shown.c_str(), black, style);
}

void drawLeftAligned(const GfxRenderer& renderer, int fontId, const Rect& rect, const char* text,
                     EpdFontFamily::Style style = EpdFontFamily::REGULAR, bool black = true) {
  const std::string shown = renderer.truncatedText(fontId, text, std::max(1, rect.width - 4), style);
  const int th = renderer.getLineHeight(fontId);
  renderer.drawText(fontId, rect.x, rect.y + (rect.height - th) / 2, shown.c_str(), black, style);
}

void drawCircleOutline(const GfxRenderer& renderer, int cx, int cy, int radius, int lineWidth) {
  renderer.drawArc(radius, cx, cy, -1, -1, lineWidth, true);
  renderer.drawArc(radius, cx, cy, 1, -1, lineWidth, true);
  renderer.drawArc(radius, cx, cy, -1, 1, lineWidth, true);
  renderer.drawArc(radius, cx, cy, 1, 1, lineWidth, true);
}

void fillTriangle(const GfxRenderer& renderer, int x1, int y1, int x2, int y2, int x3, int y3, bool black) {
  const int xs[] = {x1, x2, x3};
  const int ys[] = {y1, y2, y3};
  renderer.fillPolygon(xs, ys, 3, black);
}

// |◀◀ / ▶▶| transport glyphs on the disc sides.
void drawPrevGlyph(const GfxRenderer& renderer, int cx, int cy) {
  renderer.fillRect(cx - 34, cy - 20, 5, 40, true);
  fillTriangle(renderer, cx - 26, cy, cx - 4, cy - 20, cx - 4, cy + 20, true);
  fillTriangle(renderer, cx - 2, cy, cx + 20, cy - 20, cx + 20, cy + 20, true);
}

void drawNextGlyph(const GfxRenderer& renderer, int cx, int cy) {
  fillTriangle(renderer, cx - 20, cy - 20, cx - 20, cy + 20, cx + 2, cy, true);
  fillTriangle(renderer, cx + 4, cy - 20, cx + 4, cy + 20, cx + 26, cy, true);
  renderer.fillRect(cx + 29, cy - 20, 5, 40, true);
}

const char* modeLabel(sam::LoopMode mode) {
  switch (mode) {
    case sam::LoopMode::LoopOne:
      return tr(STR_SAM_LOOP_ONE);  // 單曲循環
    case sam::LoopMode::Shuffle:
      return tr(STR_SAM_LOOP_SHUFFLE);  // 隨機播放
    case sam::LoopMode::Sequential:
      return tr(STR_SAM_LOOP_SEQUENTIAL);  // 順序播放
    case sam::LoopMode::LoopAll:
    default:
      return tr(STR_SAM_LOOP_ALL);  // 全部循環
  }
}

// House icon (header-left home button, v3.37).
void drawHouseIcon(const GfxRenderer& renderer, int cx, int cy) {
  // Roof + walls + door, thin-line like the other music icons.
  renderer.drawLine(cx - 20, cy - 2, cx, cy - 20, 3, true);
  renderer.drawLine(cx, cy - 20, cx + 20, cy - 2, 3, true);
  renderer.drawLine(cx - 14, cy - 8, cx - 14, cy + 18, 3, true);
  renderer.drawLine(cx + 14, cy - 8, cx + 14, cy + 18, 3, true);
  renderer.drawLine(cx - 14, cy + 18, cx + 14, cy + 18, 3, true);
  renderer.drawLine(cx - 5, cy + 18, cx - 5, cy + 4, 3, true);
  renderer.drawLine(cx + 5, cy + 18, cx + 5, cy + 4, 3, true);
  renderer.drawLine(cx - 5, cy + 4, cx + 5, cy + 4, 3, true);
}

// Open-book icon (back-to-reading button under the card): curved
// page edges with no angles. v3.38 bowed the top arcs up and the
// bottom arcs down away from the spine, which read as glasses,
// not a book (user photo 2026-12-23: the bottom arc should go
// downward). v3.39: both page edges slope down toward the spine
// -- top edge dips at the spine, bottom edge sags down to the
// spine -- with a gently curved outer edge; same 40 px span /
// 3 px line as the house icon. Host-rendered old vs new before
// shipping.
void drawBookIcon(const GfxRenderer& renderer, int cx, int cy);

// Curved stroke (quadratic Bezier, short line segments) for the
// play-mode icons: black line-drawn arcs per the user's reference
// (standard repeat/shuffle glyphs, no coloured emoji background),
// same position/size as the old straight-line icons. dim=true draws
// a thin dotted stroke (sequential = repeat icon dimmed, per the
// reference's "關閉循環：圖示變暗、取消高亮").
void drawCurvedStroke(const GfxRenderer& renderer, int x0, int y0, int cx, int cy, int x1, int y1,
                      bool dim = false) {
  constexpr int kSegments = 14;
  int prevX = x0;
  int prevY = y0;
  for (int i = 1; i <= kSegments; ++i) {
    const int t = i * 100 / kSegments;  // percent
    const int u = 100 - t;
    const int x = (u * u * x0 + 2 * u * t * cx + t * t * x1) / 10000;
    const int y = (u * u * y0 + 2 * u * t * cy + t * t * y1) / 10000;
    if (!dim || i % 2 == 1) renderer.drawLine(prevX, prevY, x, y, dim ? 1 : 3, true);
    prevX = x;
    prevY = y;
  }
}

void drawBookIcon(const GfxRenderer& renderer, int cx, int cy) {
  // Left page: spine top (dip) -> outer top, outer edge down
  // (slight outward bow), outer bottom -> spine bottom (sagging
  // down to the spine).
  drawCurvedStroke(renderer, cx, cy - 10, cx - 11, cy - 16, cx - 20, cy - 15);
  drawCurvedStroke(renderer, cx - 20, cy - 15, cx - 23, cy - 2, cx - 20, cy + 10);
  drawCurvedStroke(renderer, cx - 20, cy + 10, cx - 11, cy + 16, cx, cy + 15);
  // Right page, mirrored.
  drawCurvedStroke(renderer, cx, cy - 10, cx + 11, cy - 16, cx + 20, cy - 15);
  drawCurvedStroke(renderer, cx + 20, cy - 15, cx + 23, cy - 2, cx + 20, cy + 10);
  drawCurvedStroke(renderer, cx + 20, cy + 10, cx + 11, cy + 16, cx, cy + 15);
  // Spine.
  drawCurvedStroke(renderer, cx, cy - 10, cx, cy + 2, cx, cy + 15);
}

// Music-note icon (pairing face header-left, v3.38: back to the
// music face). Eighth-note pair: two filled note heads, stems and
// a beam, same 40 px span as the house icon.
void drawMusicNoteIcon(const GfxRenderer& renderer, int cx, int cy) {
  renderer.fillRoundedRect(cx - 18, cy + 6, 14, 10, 5, Color::Black);
  renderer.fillRoundedRect(cx + 4, cy + 2, 14, 10, 5, Color::Black);
  renderer.fillRect(cx - 7, cy - 14, 3, 22, true);
  renderer.fillRect(cx + 15, cy - 18, 3, 22, true);
  // Beam joining the stem tops, slanted like the note heads.
  for (int i = 0; i < 5; ++i) {
    renderer.drawLine(cx - 7, cy - 14 + i, cx + 18, cy - 18 + i, 1, true);
  }
}

// Two arrows forming a loop (repeat glyph): upper arc sweeping right, lower
// arc sweeping left. dim renders the sequential (repeat-off) state.
void drawRepeatIcon(const GfxRenderer& renderer, int x, int cy, bool dim) {
  constexpr int w = 40;  // v3.30: same width as house icon
  drawCurvedStroke(renderer, x + 5, cy + 3, x + 7, cy - 16, x + 27, cy - 9, dim);
  drawCurvedStroke(renderer, x + w - 5, cy - 3, x + w - 7, cy + 16, x + 9, cy + 9, dim);
  if (dim) {
    // Small outline arrowheads instead of solid ones.
    renderer.drawLine(x + 24, cy - 14, x + w - 2, cy - 9, 1, true);
    renderer.drawLine(x + 24, cy - 4, x + w - 2, cy - 9, 1, true);
    renderer.drawLine(x + 12, cy + 4, x + 2, cy + 9, 1, true);
    renderer.drawLine(x + 12, cy + 14, x + 2, cy + 9, 1, true);
  } else {
    fillTriangle(renderer, x + 23, cy - 16, x + 23, cy - 2, x + w, cy - 9, true);
    fillTriangle(renderer, x + 13, cy + 2, x + 13, cy + 16, x, cy + 9, true);
  }
}

// Play-mode icon drawn left of its label, per the reference chart:
// 全部循環 = repeat glyph, 單曲循環 = same + "1", 隨機 = crossing
// curved arrows, 順序 = repeat glyph dimmed (repeat off).
void drawModeIcon(const GfxRenderer& renderer, sam::LoopMode mode, int x, int cy) {
  constexpr int w = 40;
  if (mode == sam::LoopMode::Shuffle) {
    drawCurvedStroke(renderer, x + 2, cy - 10, x + 18, cy - 10, x + 28, cy + 9);
    fillTriangle(renderer, x + 24, cy + 2, x + 24, cy + 16, x + w, cy + 10, true);
    drawCurvedStroke(renderer, x + 2, cy + 10, x + 18, cy + 10, x + 28, cy - 9);
    fillTriangle(renderer, x + 24, cy - 16, x + 24, cy - 2, x + w, cy - 10, true);
    return;
  }
  drawRepeatIcon(renderer, x, cy, mode == sam::LoopMode::Sequential);
  if (mode == sam::LoopMode::LoopOne) {
    renderer.drawText(SMALL_FONT_ID, x + w + 3, cy - renderer.getLineHeight(SMALL_FONT_ID) / 2, "1", true,
                      EpdFontFamily::BOLD);
  }
}
}  // namespace

MusicActivity::MusicActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string initialPath,
                             bool returnToCaller, bool autoPlay)
    : Activity("Music", renderer, mappedInput),
      initialPath(std::move(initialPath)),
      returnToCaller(returnToCaller),
      autoPlay(autoPlay) {}

void MusicActivity::onEnter() {
  Activity::onEnter();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  auto& audio = sam::SamAudio::instance();
  // Force a rescan on every entry (like the recorder page always did):
  // the cached list went stale when files were added while the device
  // stayed on -- USB drive, web upload, card swap -- and the page kept
  // showing 尚無音樂 until a reboot.
  audio.scanMusic(true);
  sam::SamRadio::instance().loadStations(true);  // SD samos/radio.tsv, defaults if absent
  radioSelected = audio.kind() == sam::PlayKind::Radio && audio.currentIndex() >= 0
                      ? audio.currentIndex()
                      : 0;
  radioScrollTop = 0;
  const int initialIndex = initialPath.empty() ? -1 : audio.indexOfTrack(initialPath);
  selected = initialIndex >= 0 ? initialIndex
             : audio.kind() == sam::PlayKind::Music && audio.currentIndex() >= 0 ? audio.currentIndex()
                                                                                  : 0;
  // Headphones are manual-only (v3.24, user decision): entering
  // the music page does not auto-connect. Tap 耳機, then a saved
  // headphone, to connect once.
  autoPlayPending = !initialPath.empty() || autoPlay;
  view = View::Playing;
  scrollTop = 0;
  pairingSelected = 0;
  lastShownSecond = UINT32_MAX;
  lastShownIndex = -2;
  lastBtSnapshot.clear();
  partialProgressUpdate = false;
  playingFaceRendered = false;
  requestUpdate();
}

bool MusicActivity::preventAutoSleep() {
  // Pairing/scanning must not be cut off by auto-sleep either.
  return sam::SamAudio::instance().isPlaying() || view == View::Pairing || SamBtAudio::pairing() ||
         SamBtAudio::recovering();
}

void MusicActivity::onReturnFromPushedActivity() {
  // Woke from Standby (or a dialog closed) over this page: the
  // framebuffer no longer holds the music face, so the per-second
  // partial-progress path must not arm until a full render ran.
  partialProgressUpdate = false;
  playingFaceRendered = false;
  lastBtSnapshot.clear();
  lastShownSecond = UINT32_MAX;
}

void MusicActivity::showNotice(std::string text) {
  notice = std::move(text);
  noticeUntil = millis() + 2500;
  requestUpdate();
}

void MusicActivity::playSelected() {
  auto& audio = sam::SamAudio::instance();
  if (audio.tracks().empty()) return;
  // First play after boot runs the module setup (~700 ms); say so first.
  if (audio.state() == sam::PlayState::Idle) {
    showNotice(tr(STR_SAM_AUDIO_STARTING));
    requestUpdateAndWait();
  }
  if (!audio.playTrack(selected)) showNotice(tr(STR_SAM_AUDIO_FAILED));
  lastShownSecond = UINT32_MAX;
  requestUpdate();
}

void MusicActivity::playStation(int index) {
  auto& audio = sam::SamAudio::instance();
  auto& radio = sam::SamRadio::instance();
  radio.loadStations();
  if (index < 0 || index >= static_cast<int>(radio.stations().size())) return;
  radioSelected = index;
  if (audio.kind() == sam::PlayKind::Radio && audio.currentIndex() == index &&
      audio.state() != sam::PlayState::Idle) {
    audio.togglePlayPause();
    requestUpdate();
    return;
  }
  showNotice("電台連線中");
  requestUpdateAndWait();
  if (!audio.playRadio(radio.stations()[index].name, radio.stations()[index].url, index)) {
    showNotice(tr(STR_SAM_AUDIO_FAILED));
  }
  view = View::Playing;
  lastShownSecond = UINT32_MAX;
  requestUpdate();
}

void MusicActivity::togglePlayPauseOrPlaySelected() {
  auto& audio = sam::SamAudio::instance();
  if (view == View::Radio) {
    playStation(radioSelected);
  } else if (audio.kind() == sam::PlayKind::Radio && audio.state() != sam::PlayState::Idle) {
    audio.togglePlayPause();  // centre = pause/resume the live station
    requestUpdate();
  } else if (audio.kind() == sam::PlayKind::Music && selected == audio.currentIndex() &&
      audio.state() != sam::PlayState::Idle) {
    audio.togglePlayPause();
    requestUpdate();
  } else if (audio.state() == sam::PlayState::Paused && audio.kind() == sam::PlayKind::Music) {
    // Disc centre while another row is merely selected: resume the paused
    // track instead of jumping to the selection.
    audio.togglePlayPause();
    requestUpdate();
  } else {
    playSelected();
  }
}

void MusicActivity::cyclePlayMode() {
  // Mockup order: 單曲循環 -> 隨機播放 -> 順序播放 -> 全部循環 -> …
  // SamAudio::cycleLoopMode() walks the persisted enum order instead, so
  // write the target mode directly (one settings save); SamAudio reads
  // SETTINGS.samMusicLoop in loopMode()/nextTrack(), so the new mode
  // applies to the very next automatic advance: LoopOne repeats the
  // track, Shuffle picks at random, Sequential stops after the last
  // track, LoopAll wraps to the first.
  static constexpr sam::LoopMode kOrder[] = {sam::LoopMode::LoopOne, sam::LoopMode::Shuffle,
                                             sam::LoopMode::Sequential, sam::LoopMode::LoopAll};
  const sam::LoopMode current = sam::SamAudio::instance().loopMode();
  int pos = 0;
  for (int i = 0; i < 4; ++i) {
    if (kOrder[i] == current) pos = i;
  }
  SETTINGS.samMusicLoop = static_cast<uint8_t>(kOrder[(pos + 1) % 4]);
  SETTINGS.saveToFile();
  requestUpdate();
}

void MusicActivity::openPairing() {
  viewBeforePairing = view == View::Pairing ? viewBeforePairing : view;
  view = View::Pairing;
  pairingSelected = 0;
  pairingWasConnected = SamBtAudio::connected();
  pairingConnectGeneration = SamBtAudio::diagnostics().connectGeneration;
  SamBtAudio::refreshSaved();  // paired list must always show (v3.21)
  // Manual-only (v3.24): opening this page just shows the saved
  // list and state. Nothing connects or scans until the user taps
  // a saved headphone (direct-connect once) or 重新掃描.
  lastBtSnapshot.clear();
  requestUpdate();
}

void MusicActivity::closePairing() {
  // Leaving the pairing page gives the module back (mode 1, speaker
  // PA on) unless a headphone is connected; v3.13 never disconnected
  // here, so a failed scan left the speaker muted indefinitely.
  SamBtAudio::leavePairing();
  view = viewBeforePairing;
  requestUpdate();
}

void MusicActivity::goBackToPreviousPage() {
  // Pushed over the file browser: pop back to its exact folder/selection.
  // Otherwise this page replaced Apps/home, so go to Apps like the
  // physical Back key always did. Either way music keeps playing.
  if (returnToCaller) {
    activityManager.popActivity();
  } else {
    activityManager.goToApps();
  }
}

void MusicActivity::goBackToReading() {
  // Book icon: straight into the most recent book (same entry as the Apps
  // 讀書 tile); with no recent book, fall back to the previous page.
  // Playback is untouched, so music continues while reading.
  const auto& books = RECENT_BOOKS.getBooks();
  if (!books.empty() && !RecentBooksStore::isMissing(books[0])) {
    activityManager.goToReader(books[0].path);
  } else {
    goBackToPreviousPage();
  }
}

void MusicActivity::loop() {
  auto& audio = sam::SamAudio::instance();
  if (autoPlayPending) {
    // File tapped in the file browser: start it now that this page can
    // paint the "starting" notice first (module setup takes ~700 ms).
    autoPlayPending = false;
    if (initialPath.empty()) {
      // Home tile: play/resume, but never restart a playing track.
      if (!audio.isPlaying()) {
        if (audio.state() == sam::PlayState::Paused) {
          audio.togglePlayPause();
        } else {
          playSelected();
        }
      }
      lastShownSecond = UINT32_MAX;
      lastShownIndex = -2;
      requestUpdate();
      return;
    }
    if (audio.state() == sam::PlayState::Idle) {
      showNotice(tr(STR_SAM_AUDIO_STARTING));
      requestUpdateAndWait();
    }
    if (!audio.playFile(initialPath)) {
      showNotice(tr(STR_SAM_AUDIO_FAILED));
    } else if (audio.currentIndex() >= 0) {
      selected = audio.currentIndex();
    }
    lastShownSecond = UINT32_MAX;
    lastShownIndex = -2;
    requestUpdate();
    return;
  }
  if (!notice.empty() && static_cast<long>(millis() - noticeUntil) >= 0) {
    notice.clear();
    requestUpdate();
  }
  const uint32_t second = audio.positionMs() / 1000;
  if (audio.state() != lastShownState || audio.currentIndex() != lastShownIndex ||
      (audio.isPlaying() && second != lastShownSecond)) {
    // Only the second changed on the playing face: partial redraw.
    if (audio.state() == lastShownState && audio.currentIndex() == lastShownIndex &&
        view == View::Playing && playingFaceRendered && notice.empty() &&
        seekPreviewX10000 < 0) {
      partialProgressUpdate = true;
      partialVolume = audio.volume();
      partialBtSnapshot = lastBtSnapshot;
    }
    if (audio.kind() == sam::PlayKind::Music && audio.currentIndex() >= 0 &&
        audio.currentIndex() != lastShownIndex) {
      selected = audio.currentIndex();
    }
    lastShownState = audio.state();
    lastShownIndex = audio.currentIndex();
    lastShownSecond = second;
    requestUpdate();
  }
  // Headphone state changes (scan results, connect, drop) repaint the
  // header/card/pairing list without waiting for a tap.
  if (millis() - lastBtPollMs >= 400) {
    lastBtPollMs = millis();
    // Headphone connection completed on the pairing page: jump back
    // to the music face automatically. Entering pairing already
    // connected stays (that visit is for status/disconnect), but a
    // NEW connection since entry returns even then: v3.18 keyed only
    // on pairingWasConnected, so a link that dropped and reconnected
    // after several retries never returned (device report). The
    // connect generation changes on every CONNECT SUCCESS.
    if (!SamBtAudio::connected()) pairingWasConnected = false;
    // v3.35: return to the music face on connect (v3.29 timing),
    // but never auto-play: playback stays paused until the user
    // presses play manually.
    if (view == View::Pairing && SamBtAudio::connected() &&
        (!pairingWasConnected ||
         SamBtAudio::diagnostics().connectGeneration != pairingConnectGeneration)) {
      closePairing();
      resumeAfterPairing = false;
      return;
    }
    // Scan/connect ended without a connection: stay paused; the
    // user presses play manually (speaker route).
    if (resumeAfterPairing && view == View::Pairing && !SamBtAudio::pairing() &&
        !SamBtAudio::connected()) {
      resumeAfterPairing = false;
    }
    // Snapshot tiering (v3.40, touch-latency fix): the base fields
    // are what the playing/list/radio faces actually draw; the
    // device/saved lists below are drawn ONLY on the pairing face,
    // so they join the snapshot only there. (v3.50: the pairing
    // scan-diagnostics block and the pause-reason line are no longer
    // drawn, so their fields left the snapshot too -- stepElapsedMs
    // ticked it once a second for a display that is gone. Pause and
    // headphone logic themselves are untouched.)
    std::string snapshot = headphoneStatus();
    snapshot += "|radio:";
    snapshot += sam::SamRadio::instance().stateText();
    snapshot += std::to_string(static_cast<int>(audio.kind()));
    snapshot += '|';
    snapshot += headphoneName();
    if (view == View::Pairing) {
      snapshot += '|';
      snapshot += std::to_string(SamBtAudio::deviceCount());
    for (int i = 0; i < SamBtAudio::deviceCount(); ++i) {
      snapshot += '|';
      snapshot += safeText(SamBtAudio::deviceNameAt(i));
      snapshot += '@';
      snapshot += safeText(SamBtAudio::deviceAddrAt(i));
    }
    snapshot += "|saved:";
    snapshot += safeText(SamBtAudio::deviceAddr());
    for (int i = 0; i < SamBtAudio::savedCount(); ++i) {
      snapshot += '|';
      snapshot += safeText(SamBtAudio::savedNameAt(i));
      snapshot += '@';
      snapshot += safeText(SamBtAudio::savedAddrAt(i));
      snapshot += ':';
      snapshot += savedRowStatus(i);
    }
    }  // pairing-only snapshot fields
    if (snapshot != lastBtSnapshot) {
      lastBtSnapshot = std::move(snapshot);
      partialProgressUpdate = false;  // BT state changed: full redraw
      requestUpdate();
    }
  }

  const Layout layout = layoutFor(renderer);
  const int count = static_cast<int>(audio.tracks().size());

  // Swipe up/down pages the track list (v2.3), list face only.
  if ((view == View::List && count > 0) || view == View::Radio) {
    const auto swipe = mappedInput.wasSwipe();
    if (swipe == MappedInputManager::SwipeDir::Up || swipe == MappedInputManager::SwipeDir::Down) {
      const int delta = swipe == MappedInputManager::SwipeDir::Up ? layout.rowsPerPage : -layout.rowsPerPage;
      if (view == View::Radio) {
        const int stations = static_cast<int>(sam::SamRadio::instance().stations().size());
        if (stations > 0) {
          radioSelected = std::clamp(radioSelected + delta, 0, stations - 1);
          radioScrollTop = (radioSelected / layout.rowsPerPage) * layout.rowsPerPage;
        }
      } else {
        selected = std::clamp(selected + delta, 0, count - 1);
        scrollTop = (selected / layout.rowsPerPage) * layout.rowsPerPage;
      }
      requestUpdate();
      return;
    }
  }

  // Progress-bar seek (playing face): tap jumps, drag previews and
  // release commits. Hit band is taller than the 9 px bar.
  if (view == View::Playing && audio.kind() == sam::PlayKind::Music &&
      audio.state() != sam::PlayState::Idle) {
    const Rect& bar = layout.progressBar;
    const Rect hit{bar.x - 8, bar.y - 26, bar.width + 16, bar.height + 52};
    const auto fractionAt = [&bar](int x) {
      return std::clamp((x - bar.x) * 10000 / std::max(1, bar.width), 0, 10000);
    };
    int downX = 0, downY = 0;
    if (!seekDragging && mappedInput.wasScreenTouchDown(downX, downY) && inRect(downX, downY, hit)) {
      seekDragging = true;
      seekPreviewX10000 = fractionAt(downX);
      requestUpdate();
      return;
    }
    if (seekDragging) {
      int heldX = 0, heldY = 0;
      if (mappedInput.isScreenTouchHeld(heldX, heldY)) {
        const int fraction = fractionAt(heldX);
        if (fraction != seekPreviewX10000) {
          seekPreviewX10000 = fraction;
          requestUpdate();
        }
        return;
      }
      if (mappedInput.wasScreenTouchReleased()) {
        const int fraction = seekPreviewX10000;
        seekDragging = false;
        seekPreviewX10000 = -1;
        if (fraction >= 0 && !audio.seekToFraction(fraction)) showNotice(tr(STR_SAM_AUDIO_FAILED));
        lastShownSecond = UINT32_MAX;
        requestUpdate();
        return;
      }
    }
  }

  int tapX = 0;
  int tapY = 0;
  if (mappedInput.wasScreenTapped(tapX, tapY)) {
    if (inRect(tapX, tapY, layout.headerHome)) {
      if (view == View::Pairing) {
        // Pairing header-left is the music-note icon (v3.38): back
        // to the music face, module handed back by closePairing.
        closePairing();
        return;
      }
      // Home without stopping the music.
      activityManager.goHome();
      return;
    }
    if (view != View::Pairing && inRect(tapX, tapY, layout.btStatus)) {
      // 耳機 opens the pairing face. On the pairing face the
      // header-right is empty (v3.38), so no tap target there.
      openPairing();
      return;
    }
    if (view == View::Pairing) {
      if (inRect(tapX, tapY, layout.pairAction)) {
        if (SamBtAudio::connected()) {
          SamBtAudio::disconnect();
        } else {
          // Explicit rescan overrides any direct-connect/recovery
          // attempt in progress (disconnect cancels the episode,
          // then the scan takes over the module).
          if (SamBtAudio::pairing() || SamBtAudio::recovering()) SamBtAudio::disconnect();
          // Claim headphone-mode ownership BEFORE pausing music
          // (v3.27): pause releases the audio bus, and if ownership
          // is not yet claimed the SDK release can end() UART2 /
          // send MODE=1 under the scan (MODE2 echo seen, INQUIRING
          // lost). Resume when pairing ends (v3.26).
          const bool wasPlaying = audio.isPlaying();
          SamBtAudio::startPairing();
          if (wasPlaying) { audio.pause(); resumeAfterPairing = true; }
        }
        lastBtSnapshot.clear();
        requestUpdate();
        return;
      }
      const int totalRows = pairRowCount();
      const int row = (tapY - layout.pairRowsTop) / (kPairRowH + kRowGap);
      const int index = pairRowWindowStart(totalRows, layout.pairRowsVisible, pairingSelected) + row;
      if (tapY >= layout.pairRowsTop && row < layout.pairRowsVisible && index < totalRows) {
        const PairRow pairRow = pairRowAt(index);
        const Rect rowRect{layout.pairPanel.x + 14, layout.pairRowsTop + row * (kPairRowH + kRowGap),
                           layout.pairPanel.width - 28, kPairRowH};
        // Saved rows carry a 刪除 button at the right edge (>=6 px
        // from the connect zone); one confirm, no cancel option in
        // the dialog, Back/tap-outside still cancels (v3.12 rule).
        const Rect deleteRect{rowRect.x + rowRect.width - 82, rowRect.y + 8, 74, kPairRowH - 16};
        pairingSelected = index;
        if (pairRow.saved && inRect(tapX, tapY, deleteRect)) {
          const std::string addr = safeText(SamBtAudio::savedAddrAt(pairRow.index));
          const std::string name = safeText(SamBtAudio::savedNameAt(pairRow.index));
          startActivityForResultWith<ConfirmationActivity>(
              [this, addr](const ActivityResult& result) {
                if (!result.isCancelled) {
                  for (int i = 0; i < SamBtAudio::savedCount(); ++i) {
                    if (addr == safeText(SamBtAudio::savedAddrAt(i))) {
                      SamBtAudio::forgetSavedAt(i);
                      break;
                    }
                  }
                  pairingSelected = 0;
                  showNotice("已忘記耳機");
                }
                lastBtSnapshot.clear();
                requestUpdate();
              },
              "忘記這台耳機？", name, ConfirmationActivity::BodyPlacement::Page, true);
          return;
        }
        pairingWasConnected = false;
        const bool wasPlaying = audio.isPlaying();
        if (pairRow.saved) {
          if (!SamBtAudio::connectSavedAt(pairRow.index) && !SamBtAudio::connected()) {
            showNotice("連線進行中");
          }
        } else if (pairRow.index >= 0) {
          SamBtAudio::connectAt(pairRow.index);
        }
        if (wasPlaying) { audio.pause(); resumeAfterPairing = true; }
        lastBtSnapshot.clear();
        requestUpdate();
      }
      return;
    }
    if (inRect(tapX, tapY, layout.cardBtName)) {
      openPairing();
      return;
    }
    if (inRect(tapX, tapY, layout.modeButton)) {
      cyclePlayMode();
      return;
    }
    if (inRect(tapX, tapY, layout.readerButton)) {
      goBackToReading();  // book icon: music keeps playing
      return;
    }
    // Control disc: one partitioned circle (see discZoneAt). The
    // play-mode switch above the disc and the header back entry were
    // already handled, so they keep priority outside the circle.
    switch (discZoneAt(layout, tapX, tapY)) {
      case DiscZone::Toggle:
        view = view == View::Playing ? View::List
               : view == View::List  ? View::Radio
                                     : View::Playing;
        if (view == View::List) scrollTop = (selected / layout.rowsPerPage) * layout.rowsPerPage;
        if (view == View::Radio) {
          sam::SamRadio::instance().loadStations(true);
          radioScrollTop = (radioSelected / layout.rowsPerPage) * layout.rowsPerPage;
        }
        requestUpdate();
        return;
      case DiscZone::Centre:
        togglePlayPauseOrPlaySelected();
        return;
      case DiscZone::Prev:
        if (!audio.previousTrack()) showNotice(tr(STR_SAM_AUDIO_FAILED));
        lastShownSecond = UINT32_MAX;
        requestUpdate();
        return;
      case DiscZone::Next:
        if (!audio.nextTrack(true)) showNotice(tr(STR_SAM_AUDIO_FAILED));
        lastShownSecond = UINT32_MAX;
        requestUpdate();
        return;
      case DiscZone::VolMinus:
        audio.volumeStep(-1);
        requestUpdate();
        return;
      case DiscZone::VolPlus:
        audio.volumeStep(+1);
        requestUpdate();
        return;
      case DiscZone::None:
        break;
    }
    if (view == View::Radio) {
      const int stations = static_cast<int>(sam::SamRadio::instance().stations().size());
      if (inRect(tapX, tapY, layout.prevPage) || inRect(tapX, tapY, layout.nextPage)) {
        const int pages = std::max(1, (stations + layout.rowsPerPage - 1) / layout.rowsPerPage);
        int page = radioScrollTop / layout.rowsPerPage + (inRect(tapX, tapY, layout.nextPage) ? 1 : -1);
        page = std::clamp(page, 0, pages - 1);
        radioScrollTop = page * layout.rowsPerPage;
        if (stations > 0) radioSelected = std::min(radioScrollTop, stations - 1);
        requestUpdate();
        return;
      }
      const int row = (tapY - layout.listRowsTop) / (kRowH + kRowGap);
      const int index = radioScrollTop + row;
      if (tapY >= layout.listRowsTop && row < layout.rowsPerPage && index < stations) {
        playStation(index);
        return;
      }
    }
    if (view == View::List) {
      if (inRect(tapX, tapY, layout.prevPage) || inRect(tapX, tapY, layout.nextPage)) {
        const int pages = std::max(1, (count + layout.rowsPerPage - 1) / layout.rowsPerPage);
        int page = scrollTop / layout.rowsPerPage + (inRect(tapX, tapY, layout.nextPage) ? 1 : -1);
        page = std::clamp(page, 0, pages - 1);
        scrollTop = page * layout.rowsPerPage;
        if (count > 0) selected = std::min(scrollTop, count - 1);
        requestUpdate();
        return;
      }
      const int row = (tapY - layout.listRowsTop) / (kRowH + kRowGap);
      const int index = scrollTop + row;
      if (tapY >= layout.listRowsTop && row < layout.rowsPerPage && index < count) {
        if (index == audio.currentIndex() && audio.kind() == sam::PlayKind::Music &&
            audio.state() != sam::PlayState::Idle) {
          selected = index;
          audio.togglePlayPause();
          requestUpdate();
        } else {
          selected = index;
          playSelected();
        }
        return;
      }
    }
  }

  // Physical keys keep their existing meaning on every face.
  if (view == View::Pairing) {
    const int rows = pairRowCount();
    if (rows > 0) {
      pairingSelected = std::clamp(pairingSelected, 0, rows - 1);
      buttonNavigator.onNext([this, rows] {
        pairingSelected = ButtonNavigator::nextIndex(pairingSelected, rows);
        requestUpdate();
      });
      buttonNavigator.onPrevious([this, rows] {
        pairingSelected = ButtonNavigator::previousIndex(pairingSelected, rows);
        requestUpdate();
      });
    }
  } else if (count > 0) {
    buttonNavigator.onNext([this, count, rowsPerPage = layout.rowsPerPage] {
      selected = ButtonNavigator::nextIndex(selected, count);
      scrollTop = (selected / rowsPerPage) * rowsPerPage;
      requestUpdate();
    });
    buttonNavigator.onPrevious([this, count, rowsPerPage = layout.rowsPerPage] {
      selected = ButtonNavigator::previousIndex(selected, count);
      scrollTop = (selected / rowsPerPage) * rowsPerPage;
      requestUpdate();
    });
  }
  // Physical volume keys are Up/Down on this board; Left/Right change track.
  if (mappedInput.wasReleased(MappedInputManager::Button::Up)) {
    audio.volumeStep(+1);
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Down)) {
    audio.volumeStep(-1);
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Left)) {
    if (!audio.previousTrack()) showNotice(tr(STR_SAM_AUDIO_FAILED));
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Right)) {
    if (!audio.nextTrack(true)) showNotice(tr(STR_SAM_AUDIO_FAILED));
    requestUpdate();
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (view == View::Pairing) {
      if (pairingSelected < pairRowCount()) {
        const PairRow pairRow = pairRowAt(pairingSelected);
        pairingWasConnected = false;
        const bool wasPlaying = audio.isPlaying();
        if (pairRow.saved) {
          SamBtAudio::connectSavedAt(pairRow.index);
        } else if (pairRow.index >= 0) {
          SamBtAudio::connectAt(pairRow.index);
        }
        if (wasPlaying) { audio.pause(); resumeAfterPairing = true; }
        lastBtSnapshot.clear();
        requestUpdate();
      }
    } else {
      togglePlayPauseOrPlaySelected();
    }
  } else if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (view == View::Pairing) {
      closePairing();
    } else {
      goBackToPreviousPage();
    }
  }
}

void MusicActivity::render(RenderLock&&) {
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);
  auto& audio0 = sam::SamAudio::instance();
  // Partial progress redraw (v3.36): only the bar + times changed.
  // The framebuffer still holds the last full playing face; clear
  // just that band and redraw it. Any state drift since the tick
  // (tap/volume/view/notice/BT) falls through to the full render.
  if (partialProgressUpdate) {
    partialProgressUpdate = false;
    if (view == View::Playing && playingFaceRendered && audio0.isPlaying() &&
        audio0.currentIndex() == lastShownIndex && audio0.volume() == partialVolume &&
        notice.empty() && seekPreviewX10000 < 0 && lastBtSnapshot == partialBtSnapshot) {
      const Layout layout = layoutFor(renderer);
      const Rect bar = layout.progressBar;
      renderer.fillRect(bar.x - 4, bar.y - 4, bar.width + 8, 62, false);
      renderer.fillRoundedRect(bar.x, bar.y, bar.width, bar.height, 4, Color::LightGray);
      if (audio0.durationMs() > 0) {
        const int filled = static_cast<int>(std::min<uint32_t>(audio0.positionMs(), audio0.durationMs()) *
                                            static_cast<uint32_t>(bar.width) / audio0.durationMs());
        if (filled > 0) {
          renderer.fillRoundedRect(bar.x, bar.y, std::max(filled, bar.height), bar.height, 4, Color::Black);
        }
      }
      char pos[16], dur[16];
      formatTime(audio0.positionMs(), pos, sizeof(pos));
      formatTime(audio0.durationMs(), dur, sizeof(dur));
      drawLeftAligned(renderer, UI_10_FONT_ID, Rect{bar.x, bar.y + 14, 90, 34}, pos);
      drawRightAligned(renderer, UI_10_FONT_ID, Rect{bar.x + bar.width - 90, bar.y + 14, 90, 34}, dur);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      return;
    }
  }
  renderer.clearScreen();
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();
  auto& audio = sam::SamAudio::instance();
  const Layout layout = layoutFor(renderer);
  const auto& tracks = audio.tracks();
  const int count = static_cast<int>(tracks.size());
  const bool hasCurrent = (audio.kind() == sam::PlayKind::Music || audio.kind() == sam::PlayKind::Radio) &&
                            audio.currentIndex() >= 0;

  // Header: house icon | 音樂 | 耳機 on the music faces (house
  // goes home, 耳機 opens pairing). Pairing face (v3.38): music-
  // note icon | 配對耳機 | (empty) -- the note returns to the
  // music face and there is no header-right entry. Connection
  // state lives on the card's first line, not in the header.
  if (view == View::Pairing) {
    drawMusicNoteIcon(renderer, kMargin + 20, kHeaderH / 2);
  } else {
    drawHouseIcon(renderer, kMargin + 20, kHeaderH / 2);
  }
  drawCentred(renderer, NOTOSANS_16_FONT_ID, Rect{sw / 2 - 70, 4, 140, kHeaderH - 8},
              view == View::Pairing ? "配對耳機" : tr(STR_SAM_MUSIC), EpdFontFamily::BOLD);
  if (view != View::Pairing) {
    drawRightAligned(renderer, UI_12_FONT_ID,
                     Rect{layout.btStatus.x, layout.btStatus.y, layout.btStatus.width - kMargin,
                          layout.btStatus.height},
                     "耳機");
  }

  if (view == View::Pairing) {
    const Rect& panel = layout.pairPanel;
    renderer.drawRoundedRect(panel.x, panel.y, panel.width, panel.height, 2, 16, true);
    // Status line + the one action that fits it: disconnect while
    // connected, rescan otherwise. Scanning shows as 掃描中… here.
    // Only a real INQUIRING scan reads 掃描中; a dropped link waiting
    // to reconnect reads 已斷線・重連中, exhausted 重連失敗 (v3.22).
    const std::string statusLine = SamBtAudio::connected() ? headphoneName() : headphoneStatus();
    drawLeftAligned(renderer, UI_12_FONT_ID, Rect{panel.x + 20, panel.y + 14, panel.width - 40, 40},
                    statusLine.c_str(), EpdFontFamily::BOLD);
    const char* actionLabel = SamBtAudio::connected() ? tr(STR_BT_DISCONNECT) : "重新掃描";
    renderer.drawRoundedRect(layout.pairAction.x, layout.pairAction.y, layout.pairAction.width,
                             layout.pairAction.height, 2, 10, true);
    drawCentred(renderer, UI_10_FONT_ID, layout.pairAction, actionLabel, EpdFontFamily::BOLD);
    char pairHint[48];
    if (SamBtAudio::connected()) {
      snprintf(pairHint, sizeof(pairHint), "已連線");
    } else if (SamBtAudio::savedCount() > 0) {
      snprintf(pairHint, sizeof(pairHint), "已配對 %d 台・點了連線", SamBtAudio::savedCount());
    } else {
      snprintf(pairHint, sizeof(pairHint), "點裝置連線");
    }
    drawLeftAligned(renderer, SMALL_FONT_ID, Rect{panel.x + 20, layout.pairAction.y, panel.width - 190, 48},
                    pairHint);
    const int totalRows = pairRowCount();
    if (totalRows <= 0) {
      drawCentred(renderer, UI_10_FONT_ID,
                  Rect{panel.x + 20, layout.pairRowsTop + 40, panel.width - 40, 40},
                  SamBtAudio::scanning() ? tr(STR_SCANNING) : headphoneStatus().c_str());
    }
    // Saved headphones first (name + 已連線/連線中/已配對 + 刪除),
    // then newly scanned devices (name + 掃描到）. Window follows the
    // selection when the combined list exceeds the visible rows.
    const int windowStart = pairRowWindowStart(totalRows, layout.pairRowsVisible, pairingSelected);
    for (int row = 0; row < layout.pairRowsVisible && windowStart + row < totalRows; ++row) {
      const int index = windowStart + row;
      const PairRow pairRow = pairRowAt(index);
      const Rect rect{panel.x + 14, layout.pairRowsTop + row * (kPairRowH + kRowGap), panel.width - 28, kPairRowH};
      const bool isSelected = index == pairingSelected;
      if (isSelected) {
        renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 12, Color::Black);
      } else {
        renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 1, 12, true);
      }
      const bool black = !isSelected;
      const char* name = pairRow.saved ? safeText(SamBtAudio::savedNameAt(pairRow.index))
                                       : safeText(SamBtAudio::deviceNameAt(pairRow.index));
      const char* status = pairRow.saved ? savedRowStatus(pairRow.index) : "掃描到";
      const int deleteW = pairRow.saved ? 82 : 0;
      drawLeftAligned(renderer, UI_10_FONT_ID,
                      Rect{rect.x + 16, rect.y, rect.width - deleteW - 116, rect.height}, name,
                      EpdFontFamily::REGULAR, black);
      drawRightAligned(renderer, SMALL_FONT_ID,
                       Rect{rect.x + rect.width - deleteW - 100, rect.y, 92, rect.height}, status,
                       EpdFontFamily::REGULAR, black);
      if (pairRow.saved) {
        const Rect deleteRect{rect.x + rect.width - 82, rect.y + 8, 74, kPairRowH - 16};
        renderer.drawRoundedRect(deleteRect.x, deleteRect.y, deleteRect.width, deleteRect.height, 1, 8, black);
        drawCentred(renderer, SMALL_FONT_ID, deleteRect, "刪除", EpdFontFamily::REGULAR, black);
      }
    }
  } else {
    // The large card.
    const Rect& card = layout.card;
    renderer.drawRoundedRect(card.x, card.y, card.width, card.height, 2, 16, true);
    if (view == View::Playing) {
      // Headphone name / state / track / progress + times, spread
      // through the card so nothing貼下邊線. Volume % moved below
      // the disc in v3.37.
      drawCentred(renderer, UI_10_FONT_ID, Rect{card.x + 20, card.y + 16, card.width - 40, 36},
                  headphoneName().c_str());
      const bool isRadio = audio.kind() == sam::PlayKind::Radio;
      const char* stateText =
          isRadio ? (audio.isPlaying() ? sam::SamRadio::instance().stateText() : tr(STR_SAM_PAUSE))
                  : count == 0 && !hasCurrent ? tr(STR_SAM_MUSIC_EMPTY)
                  : audio.isPlaying()         ? tr(STR_SAM_PLAYING)
                                              : tr(STR_SAM_PAUSE);
      drawCentred(renderer, NOTOSANS_18_FONT_ID, Rect{card.x + 20, card.y + 64, card.width - 40, 56}, stateText,
                  EpdFontFamily::BOLD);
      const std::string title = hasCurrent ? audio.currentName()
                                : count > 0  ? tracks[std::clamp(selected, 0, count - 1)].name
                                             : std::string(tr(STR_SAM_MUSIC_EMPTY_HINT));
      drawCentred(renderer, UI_12_FONT_ID, Rect{card.x + 24, card.y + 138, card.width - 48, 44}, title.c_str());
      const Rect bar = layout.progressBar;
      renderer.fillRoundedRect(bar.x, bar.y, bar.width, bar.height, 4, Color::LightGray);
      if (hasCurrent && audio.durationMs() > 0) {
        const uint32_t shownMs =
            seekPreviewX10000 >= 0
                ? static_cast<uint32_t>(static_cast<uint64_t>(audio.durationMs()) * seekPreviewX10000 / 10000)
                : audio.positionMs();
        const int filled = static_cast<int>(std::min<uint32_t>(shownMs, audio.durationMs()) *
                                            static_cast<uint32_t>(bar.width) / audio.durationMs());
        if (filled > 0) {
          renderer.fillRoundedRect(bar.x, bar.y, std::max(filled, bar.height), bar.height, 4, Color::Black);
        }
      }
      char pos[16], dur[16];
      formatTime(hasCurrent && seekPreviewX10000 >= 0 && audio.durationMs() > 0
                     ? static_cast<uint32_t>(static_cast<uint64_t>(audio.durationMs()) * seekPreviewX10000 / 10000)
                     : hasCurrent ? audio.positionMs() : 0,
                 pos, sizeof(pos));
      formatTime(hasCurrent ? audio.durationMs() : 0, dur, sizeof(dur));
      drawLeftAligned(renderer, UI_10_FONT_ID, Rect{bar.x, bar.y + 14, 90, 34}, pos);
      drawRightAligned(renderer, UI_10_FONT_ID, Rect{bar.x + bar.width - 90, bar.y + 14, 90, 34},
                       isRadio ? "直播" : dur);
    } else if (view == View::Radio) {
      // Radio face: 電台 n/N + headphone name, station rows like the
      // song list (selected = black, current = bold outline), swipe
      // or pager to scroll. Tap a station to play it.
      auto& radio = sam::SamRadio::instance();
      const int stations = static_cast<int>(radio.stations().size());
      char countText[32];
      snprintf(countText, sizeof(countText), "電台 %d / %d",
               stations == 0 ? 0 : std::clamp(radioSelected, 0, stations - 1) + 1, stations);
      drawLeftAligned(renderer, UI_10_FONT_ID, Rect{card.x + 20, card.y + 10, 150, 40}, countText);
      drawRightAligned(renderer, UI_10_FONT_ID, Rect{card.x + card.width - 230, card.y + 10, 210, 40},
                       headphoneName().c_str());
      for (int row = 0; row < layout.rowsPerPage; ++row) {
        const int index = radioScrollTop + row;
        if (index >= stations) break;
        const Rect rect{card.x + 14, layout.listRowsTop + row * (kRowH + kRowGap), card.width - 28, kRowH};
        const bool isSelected = index == radioSelected;
        const bool isCurrent = audio.kind() == sam::PlayKind::Radio && index == audio.currentIndex();
        if (isSelected) {
          renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 12, Color::Black);
        } else if (isCurrent) {
          renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 12, true);
        }
        drawCentred(renderer, UI_10_FONT_ID, rect, radio.stations()[index].name.c_str(),
                    isCurrent ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR, !isSelected);
      }
      const int pages = std::max(1, (stations + layout.rowsPerPage - 1) / layout.rowsPerPage);
      const int page = std::clamp(radioScrollTop / layout.rowsPerPage, 0, pages - 1);
      drawLeftAligned(renderer, UI_10_FONT_ID,
                      Rect{layout.prevPage.x + 6, layout.prevPage.y, layout.prevPage.width - 6, layout.prevPage.height},
                      tr(STR_SAM_ZONE_PREV));
      char pageText[24];
      snprintf(pageText, sizeof(pageText), "%d / %d", page + 1, pages);
      drawCentred(renderer, UI_10_FONT_ID, Rect{sw / 2 - 50, layout.prevPage.y, 100, layout.prevPage.height},
                  pageText);
      drawRightAligned(renderer, UI_10_FONT_ID,
                       Rect{layout.nextPage.x, layout.nextPage.y, layout.nextPage.width - 6, layout.nextPage.height},
                       tr(STR_SAM_ZONE_NEXT));
    } else {
      // List face: 歌曲 n/N + headphone name, centred rows (selected =
      // black), pager inset from the card edges.
      char countText[32];
      snprintf(countText, sizeof(countText), "歌曲 %d / %d", count == 0 ? 0 : std::clamp(selected, 0, count - 1) + 1,
               count);
      drawLeftAligned(renderer, UI_10_FONT_ID, Rect{card.x + 20, card.y + 10, 150, 40}, countText);
      drawRightAligned(renderer, UI_10_FONT_ID, Rect{card.x + card.width - 230, card.y + 10, 210, 40},
                       headphoneName().c_str());
      if (count == 0) {
        drawCentred(renderer, UI_12_FONT_ID, Rect{card.x + 20, layout.listRowsTop + 30, card.width - 40, 44},
                    tr(STR_SAM_MUSIC_EMPTY), EpdFontFamily::BOLD);
        drawCentred(renderer, SMALL_FONT_ID, Rect{card.x + 20, layout.listRowsTop + 84, card.width - 40, 36},
                    tr(STR_SAM_MUSIC_EMPTY_HINT));
        drawCentred(renderer, SMALL_FONT_ID, Rect{card.x + 20, layout.listRowsTop + 124, card.width - 40, 36},
                    "/music · /Music · SD /");
      }
      for (int row = 0; row < layout.rowsPerPage; ++row) {
        const int index = scrollTop + row;
        if (index >= count) break;
        const Rect rect{card.x + 14, layout.listRowsTop + row * (kRowH + kRowGap), card.width - 28, kRowH};
        const bool isSelected = index == selected;
        const bool isCurrent = hasCurrent && index == audio.currentIndex();
        if (isSelected) {
          renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 12, Color::Black);
        } else if (isCurrent) {
          renderer.drawRoundedRect(rect.x, rect.y, rect.width, rect.height, 2, 12, true);
        }
        drawCentred(renderer, UI_10_FONT_ID, rect, tracks[index].name.c_str(),
                    isCurrent ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR, !isSelected);
      }
      const int pages = std::max(1, (count + layout.rowsPerPage - 1) / layout.rowsPerPage);
      const int page = std::clamp(scrollTop / layout.rowsPerPage, 0, pages - 1);
      drawLeftAligned(renderer, UI_10_FONT_ID,
                      Rect{layout.prevPage.x + 6, layout.prevPage.y, layout.prevPage.width - 6, layout.prevPage.height},
                      tr(STR_SAM_ZONE_PREV));  // 上一頁
      char pageText[24];
      snprintf(pageText, sizeof(pageText), "%d / %d", page + 1, pages);
      drawCentred(renderer, UI_10_FONT_ID, Rect{sw / 2 - 50, layout.prevPage.y, 100, layout.prevPage.height},
                  pageText);
      drawRightAligned(renderer, UI_10_FONT_ID,
                       Rect{layout.nextPage.x, layout.nextPage.y, layout.nextPage.width - 6, layout.nextPage.height},
                       tr(STR_SAM_ZONE_NEXT));  // 下一頁
    }

    // Book icon opposite the play-mode switch, lower left: reading.
    drawBookIcon(renderer, layout.bookIconCx, layout.bookIconCy);
    // Play-mode switch: icon + label outside the card, lower right.
    // v3.30: mode icon right, symmetric with the book (same centre
    // height, same 40px width); label separate, centred between them.
    const sam::LoopMode mode = audio.loopMode();
    const int modeIconCx = sw - layout.bookIconCx;
    drawModeIcon(renderer, mode, modeIconCx - 20, layout.bookIconCy);
    drawCentred(renderer, UI_10_FONT_ID,
                Rect{layout.bookIconCx + 28, layout.bookIconCy - 18,
                     modeIconCx - layout.bookIconCx - 56, 36},
                modeLabel(mode));

    // Control disc.
    drawCircleOutline(renderer, layout.discCx, layout.discCy, layout.discR, 2);
    drawCentred(renderer, UI_12_FONT_ID, layout.discToggle,
                view == View::Playing ? "歌曲清單" : view == View::List ? "電台清單" : "播放畫面");
    drawPrevGlyph(renderer, (layout.discPrev.x + layout.discPrev.x + layout.discPrev.width) / 2, layout.discCy);
    drawNextGlyph(renderer, (layout.discNext.x + layout.discNext.x + layout.discNext.width) / 2, layout.discCy);
    const int cx = layout.discCx;
    const int cy = layout.discCy;
    const int cr = layout.centreR;
    renderer.fillRoundedRect(cx - cr, cy - cr, 2 * cr, 2 * cr, cr, Color::Black);
    if (audio.isPlaying()) {
      renderer.fillRect(cx - 26, cy - 32, 17, 64, false);
      renderer.fillRect(cx + 9, cy - 32, 17, 64, false);
    } else {
      fillTriangle(renderer, cx - 20, cy - 34, cx - 20, cy + 34, cx + 36, cy, false);
    }
    // Volume -/+ drawn as bars, larger than the UI_12 glyphs (too
    // small on device); centres and touch zones unchanged.
    {
      const int minusCx = layout.volMinus.x + layout.volMinus.width / 2;
      const int minusCy = layout.volMinus.y + layout.volMinus.height / 2;
      const int plusCx = layout.volPlus.x + layout.volPlus.width / 2;
      const int plusCy = layout.volPlus.y + layout.volPlus.height / 2;
      constexpr int kVolGlyphHalf = 20;  // 40 px glyphs, - and + same visual size
      constexpr int kVolGlyphBar = 5;
      renderer.fillRect(minusCx - kVolGlyphHalf, minusCy - kVolGlyphBar / 2, 2 * kVolGlyphHalf,
                        kVolGlyphBar, true);
      renderer.fillRect(plusCx - kVolGlyphHalf, plusCy - kVolGlyphBar / 2, 2 * kVolGlyphHalf,
                        kVolGlyphBar, true);
      renderer.fillRect(plusCx - kVolGlyphBar / 2, plusCy - kVolGlyphHalf, kVolGlyphBar,
                        2 * kVolGlyphHalf, true);
    }
    drawCentred(renderer, UI_10_FONT_ID, Rect{cx - 40, cy + layout.discR - 38, 80, 30}, "音量");
    // Volume % outside the disc, centred under 音量 (v3.37).
    char volText[16];
    snprintf(volText, sizeof(volText), "%u%%", static_cast<unsigned>(audio.volume()));
    drawCentred(renderer, UI_10_FONT_ID, Rect{cx - 60, cy + layout.discR + 2, 120, kVolPctH}, volText);
  }

  if (!notice.empty()) {
    const Rect rect{kMargin, sh - kBottomH - 48, sw - 2 * kMargin, 40};
    renderer.fillRoundedRect(rect.x, rect.y, rect.width, rect.height, 10, Color::Black);
    drawCentred(renderer, UI_10_FONT_ID, rect, notice.c_str(), EpdFontFamily::REGULAR, false);
  }

  // Bottom row (v3.37): clock left, battery right, no hint text
  // (v3.50: the centred pause-reason line is gone; pause logic is
  // untouched). Battery reuses the shared right cluster
  // (drawBatteryRight, as on the other surfaces: number without %
  // tight on the glyph's LEFT, glyph with the charging bolt inside
  // it at the right edge, StatusBarSpec geometry). The clock
  // follows the system 12/24 h setting like the other surfaces.
  {
    const int bottomY = sh - kBottomH;
    const int centreY = bottomY + StatusBarSpec::kCentreOffset;
    char clockText[16];
    if (!TimeUtils::formatCurrentTime(clockText, sizeof(clockText), SETTINGS.clockFormat == 1)) {
      snprintf(clockText, sizeof(clockText), "--:--");
    }
    renderer.drawText(StatusBarSpec::kFontId, kMargin,
                      GUI.statusTextY(renderer, StatusBarSpec::kFontId, clockText, centreY), clockText);
    // Glyph right edge at sw - kMargin (same cluster right edge as
    // before the swap); drawBatteryRight puts the number left of it.
    const int battX = sw - kMargin - StatusBarSpec::kBatteryWidth;
    GUI.drawBatteryRight(renderer,
                         Rect{battX, bottomY + StatusBarSpec::kTextTopOffset, StatusBarSpec::kBatteryWidth,
                              StatusBarSpec::kBatteryHeight},
                         true, StatusBarSpec::kPercentFontId);
  }

  playingFaceRendered = (view == View::Playing);
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
}

#endif  // SAMOS_PRODUCT
