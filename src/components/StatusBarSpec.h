#pragma once

#include "fontIds.h"

// SamOS v2.7 unified status chrome (user report 2026-12-16, seven photos:
// Xiaozhi / reader bottom / Settings / Storage / Apps / Library / Home all
// disagreed, the battery glyph was tiny, and some bands hugged the top
// edge). Every status surface now derives from these constants:
//
//   band height   36 px (top strips only; since v3.0 the reader's bottom
//                 lane is exact-fit instead -- see kReaderLaneHeight below
//                 -- because the unified 36 px left ~9 px of blank under
//                 the status ink at the default UI size)
//   battery glyph 28x17 (the size Home already used since v2.4)
//   status font   UI_10 (clock, reader title/progress and the reader
//                 battery percent -- same size as the reader clock,
//                 which is the standard there; follows the system UI
//                 size remapping in SamUiFont)
//   percent font  SMALL, one step below UI_10 at every system UI size
//                 except small, where both sit on the 8 pt floor
//                 (SamUiFont mapping). Non-reader surfaces only
//                 (v3.1): their percentage reads a touch smaller than
//                 the clock beside it instead of competing with it.
//   edge inset    20 px (Home's existing side padding)
//   text top      band + 3 (rect origin for drawBattery*), battery
//                 glyph at rect top + 8 (v3.0 cluster drop, below), so
//                 the glyph sits 11 px below the band top and 8 px
//                 above its bottom: never flush with the screen edge.
//                 The percentage's visible ink is centred on the glyph,
//                 not drawn at the rect top.
//
// v3.0 alignment (user real-device report on v2.9): v2.9 centred the
// percentage ink on the glyph but left the whole battery cluster
// (glyph + percentage + charging bolt) sitting above the clock row.
// The cluster now drops 2 px and every surface shares one centre
// line, band + 19, for clock ink, percentage ink and glyph:
// at the default UI_10 (ubuntu_10: ascender 20, digit/% glyph top 15,
// ink height 15, ink offset 5 below the drawText origin) that is
// clock ink at band + 12..27, glyph at band + 11..28. Hand-drawn
// clocks reach it via BaseTheme::statusTextY(); the FUI header
// reaches it by centring in a kStripHeight (40 px) strip inside
// the 36 px band (integer centring puts ink/glyph centres at
// band + 19, not 20).
//
// v3.1 reader correction (user real-device report on v3.0): the
// reader bottom lane no longer cancels the cluster drop. v3.0
// subtracted kClusterDropPx there on the theory that the lane text
// already sat on the centre line; on the real device the glyph and
// percentage sat visibly above the clock row. The reader cluster
// now takes the same +2 px drop as every top strip, so glyph and
// percentage move down onto the clock's row (BaseTheme::drawStatusBar
// passes textY unadjusted). The percentage keeps kFontId there --
// exactly the clock's size, per the same report.
//
// Surfaces: InxTheme main-tab bar (Library/Apps/Storage/Settings), the
// FUI header strip (Xiaozhi and every pushed page, incl. upstream-style
// headers), the legacy Inx header, Home's own status row, the Apps title
// row battery, and BaseTheme::drawStatusBar at the reader's bottom.
// The standby/shutdown overlay is deliberately not covered (separate
// task); it keeps its own geometry.
namespace StatusBarSpec {
#ifdef SAMOS_PRODUCT
inline constexpr int kHeight = 36;
inline constexpr int kBatteryWidth = 28;
inline constexpr int kBatteryHeight = 17;
inline constexpr int kFontId = UI_10_FONT_ID;
// v3.1: non-reader battery percentage, one step below kFontId (see
// header comment). The reader percentage stays on kFontId, the
// clock's size. SMALL follows the same SamUiFont family/size
// remapping, so the step holds at medium/large/extra-large.
inline constexpr int kPercentFontId = SMALL_FONT_ID;
// v3.1: percentage-to-glyph gap on every surface. With the external
// bolt slot gone (below) the percentage sits tight against the
// glyph instead of 16+ px away from it.
inline constexpr int kPercentGap = 2;
inline constexpr int kEdgeInset = 20;
inline constexpr int kTextTopOffset = 3;
// v3.0: battery cluster drop vs v2.9, and the shared centre line it
// lands on (see above). drawBatteryLeft/Right add the drop to the
// glyph offset; the percentage ink is centred on the glyph, so it
// follows automatically on every hand-drawn surface (Home, main
// tabs, Apps title row, legacy Inx header, standby overlay, calendar
// face, reader bottom lane -- since v3.1 the reader lane inherits
// the drop via the shared helper too, its clock/title origins are
// untouched).
inline constexpr int kClusterDropPx = 2;
inline constexpr int kCentreOffset = kHeight / 2 + kClusterDropPx;  // 19
// FUI header strip: taller than the band so the library's strip
// centring lands the glyph/clock/percentage on kCentreOffset.
inline constexpr int kStripHeight = kHeight + 2 * kClusterDropPx;  // 40
// Charging bolt (v3.1, reversing v2.8-v3.0): the bolt is back inside
// the battery glyph on every surface, and no external bolt slot is
// reserved anywhere -- the percentage sits tight against the glyph
// (kPercentGap) whether or not the cable is plugged in, so plugging
// in moves nothing. Hand-drawn clusters get the in-glyph bolt from
// fillBatteryIcon (BaseTheme and Lyra both draw theirs again); FUI
// headers get it from batteryIndicator via applyHeaderStatus
// charging=isUsbConnected(). Exactly one bolt per surface.
// Reader bottom lane (v3.0 exact-fit, v3.2 measured ink): the nominal
// lane stays 28 px (metrics.statusBarVerticalMargin, so
// getStatusBarHeight() and every reservation keep their shape), but
// the lift that raises the lane off the bottom edge is the smallest
// lift that keeps the *measured* status ink (BaseTheme::
// readerStatusInk -- clock digit, Han title sample and the battery
// glyph centred on the digit ink) kReaderBottomMarginPx above the
// viewable bottom inset:
//   textY     = H - lane - insetBottom - lift + kTextTopOffset
//   inkBottom = textY + measuredInkBottom <= H - insetBottom - margin
//   => lift >= measuredInkBottom - lane + kTextTopOffset + margin
// v3.0-v3.1 used the font extent (ascender+|descender|) instead,
// which over-reserves the descender space digits/Han never ink:
// at extra-large UI size the lane sat ~8 px higher than the ink
// needed, leaving the blank above the status bar the user reported
// on v3.1, and the fixed cluster offset left the battery above the
// clock. Measured ink bottoms (digit/glyph/title, offsets from
// textY): small/medium 21, large 24, extra-large ~33, so the lift
// is -2 / 1 / ~10 and the whole lane moves down by that reduction;
// renderBook() reserves the same lift, so the content viewport
// grows by exactly the same amount. The -2 floor is the small
// exact fit (ink bottom 2 px above the inset edge there); a progress
// bar in the lane keeps the old >= 1 floor at the call site so the
// bar is never pushed off the bottom edge. Top strips keep the
// 36 px kHeight band and their alignment; only the reader bottom
// (EPUB/TXT via EpubReaderActivity, XTC overlay) uses this.
inline constexpr int kReaderLaneHeight = 28;
inline constexpr int kReaderBottomMarginPx = 1;
inline constexpr int kReaderMinLiftPx = -2;
constexpr int readerBottomLiftPx(const int measuredInkBottom) {
  const int needed = measuredInkBottom - kReaderLaneHeight + kTextTopOffset + kReaderBottomMarginPx;
  return needed > kReaderMinLiftPx ? needed : kReaderMinLiftPx;
}
// Pushed-page header: status strip + the previous 42 px title row.
inline constexpr int kHeaderHeight = kHeight + 42;
#endif
}  // namespace StatusBarSpec
