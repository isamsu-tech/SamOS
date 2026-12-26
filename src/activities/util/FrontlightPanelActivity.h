#pragma once

#include <Icon.h>

#include "CrossPointSettings.h"
#include "activities/Activity.h"
#include "components/UiAppHost.h"
#include "util/ButtonNavigator.h"

// Top-anchored control center opened by a top-edge down-swipe, a status-bar tap,
// or a button bound to "Control Center" (iOS Control Center style): a grabber,
// the frontlight brightness/warmth sliders (on boards with a light), and a grid
// of quick-setting tiles — night mode, ghost-cleanup refresh, reading
// orientation, and reader touch controls on/off. The
// frontlight controls are always there: they are what the panel is for. Pure
// 1-bit: no dithered fills, selection reads as a filled tile. The grabber sits
// along the panel's bottom edge, the edge the sheet is dragged from.
inline bool& samAutoPageTurnRequested() { static bool v=false; return v; }
class FrontlightPanelActivity final : public Activity, private UiAppHost {
  ButtonNavigator buttonNavigator;

  uint8_t brightness = 60;
  uint8_t warmth = 50;
  bool lightOn = false;
  // lightOn is seeded from the live hardware state (Frontlight.isOn()), which
  // legitimately diverges from the saved SETTINGS.frontlightOn preference —
  // e.g. after a wake with frontlightRestoreOnWake off, the light stays off
  // live while the saved "was on" preference is deliberately kept (see
  // main.cpp's restoreLightOn). brightness/warmth have no such divergence
  // (always restored unconditionally on boot), so only lightOn needs a
  // touched-by-the-user flag: onExit() must not persist a mirror that never
  // reflected user intent in the first place.
  bool lightOnChanged = false;
  bool draggingSlider = false;
  // The touch tile toggles SETTINGS.touchReaderControls between off and this
  // remembered mode, so a Swipe or Inverted Tap user gets their mode back
  // rather than the Tap default. Seeded from the setting in onEnter().
  uint8_t touchModeRestore = CrossPointSettings::TOUCH_READER_ON;
  int panelBottom = 0;

  // Quick-setting tiles, in grid order (2 columns): night mode, refresh,
  // orientation, touch. Fixed set — shown on touch boards, absent elsewhere.
  static constexpr int kTileCount = 4;
#ifdef SAMOS_LEGACY_PRODUCT
  // SamOS: a clock header, a row of round actions that work anywhere, and a
  // reading row (orientation, clean-refresh interval) only over a book, so no
  // control is shown where it has nothing to change.
  enum class Tile : uint8_t {
    Night,
    Refresh,
    Standby,
    Transfer,
    Screenshot,
    Wifi,
    Bluetooth,
    Orientation,
    Clean,
    PageTurner,
    Reboot,
    Shutdown,
    AutoPage
  };
  struct RoundAction {
    Tile tile;
    const freeink::Icon* icon;
    const char* label;
    bool on;
  };
  bool overReader = false;
  char timeText[12] = {};
  char infoText[80] = {};
  char refreshText[24] = {};
  void runSamTile(Tile tile);
  void cycleCleanRefresh();
  // Reading-row page-turner tile (SamOS): tap connects/pairs the BLE page
  // turner through the existing flow (bleinput::ensureStarted + reconnect to
  // a bonded remote, or the Bluetooth settings scan/pair screen when nothing
  // is paired yet); the tile label/fill show the live state and a connect the
  // user asked for here closes the panel back to the book.
  enum class BleTileState : uint8_t { Idle, Connecting, Connected, Failed };
  bool bleConnectPending = false;  // user tapped the tile; close on connect
  bool bleConnectFailed = false;
  unsigned long bleWaitUntil = 0;  // safety bound if no failure event arrives
  int bleShownState = -1;          // last rendered BleTileState, for loop() repaint
  BleTileState bleTileState() const;
  void connectPageTurner();
  bool pollPageTurner();  // true when it closed the panel (connected)
  int samPanelHeight() const;
  void buildSamPanel(UiScreen& screen);
  void roundActionRow(UiScreen& screen, const RoundAction* actions, int count);
#endif

  // fui::SliderRowProps and fui::TileGridProps embed a 324-byte fui::StyleSet,
  // so the props the render path fills in live here instead of on the stack
  // (AGENTS.md: locals stay under 256 bytes). The components take them by
  // const reference and draw immediately, so one instance per call site is
  // enough — every field either is reassigned on each use or keeps its
  // constructed default.
  freeink::ui::SliderRowProps rowProps;
  freeink::ui::TileGridProps gridProps;
  freeink::ui::TileGridItem gridItems[kTileCount];

  static void panelScreen(UiScreen& screen, void* user);
  static void onBrightnessEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onWarmthEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onToggleEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onBrightnessStepEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onWarmthStepEvent(const freeink::ui::ActionEvent& event, void* user);
  static void onTileEvent(const freeink::ui::ActionEvent& event, void* user);

  void buildPanelScreen(UiScreen& screen);
  // One slider row: a caption line (name + live percentage) above
  // [-] [draggable 1-bit capsule] [+], plus a lamp on/off button after the +
  // when showToggle is set (the brightness row).
  void addSliderRow(UiScreen& screen, const char* label, uint8_t value, freeink::ui::ActionId sliderAction,
                    freeink::ui::ActionId stepAction, bool showToggle);
  int computePanelBottom() const;
  void adjustBrightness(int delta);
  void adjustWarmth(int delta);
  void toggleLight();
  void runTile(int idx);
  // Copy the panel's live brightness/warmth/lightOn into SETTINGS and save if
  // anything actually changed. onExit() runs it on every way out.
  void persistLightSettings();
  void close();

  // One-shot: a tile that rewrote the whole frame (night mode) re-drives it
  // with the ghost-cleanup waveform on the next render. The "refresh" tile does
  // not use this — it closes the panel and promotes the repaint underneath
  // instead (GfxRenderer::promoteNextRefresh).
  bool cleanRefreshPending = false;
  // SamOS: onExit() promotes a HALF refresh for the repaint underneath so the
  // panel's clock/tiles do not ghost over it (the FAST differential left a
  // doubled "15:34" over Home). The refresh tile already promoted FULL;
  // this flag keeps onExit() from downgrading that to HALF.
  bool fullRefreshPromoted = false;

 public:
  explicit FrontlightPanelActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, bool overReader = false);
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool handleHomeGesture() override;
};
