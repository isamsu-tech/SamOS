#include "FrontlightPanelActivity.h"

#include <FreeInkUIIcon.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalFrontlight.h>
#include <HalGPIO.h>
#include <I18n.h>

#include <algorithm>
#include <cstdio>
#include <iterator>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "components/StatusBarSpec.h"
#include "components/UITheme.h"
#include "components/UIThemeTokens.h"
#include "components/icons/customListIcons.h"
#include "components/icons/listIcons.h"
#ifdef SAMOS_LEGACY_PRODUCT
#include <BleKeyboardHost.h>
#include <WiFi.h>

#include "BleInput.h"
#include "ReadingStatsStore.h"
#include "activities/ActivityManager.h"
#include "activities/RenderLock.h"
#include "activities/apps/standby/StandbyActivity.h"
#include "activities/network/WifiSelectionActivity.h"
#include "activities/settings/BluetoothSettingsActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "components/SamPageUi.h"
#include "components/icons/samPageIcons.h"
#include "util/ScreenshotUtil.h"
#include "util/TimeUtils.h"
#include <esp_system.h>
#endif

namespace fui = freeink::ui;

namespace {
constexpr fui::ActionId ACTION_BRIGHTNESS = 1;
constexpr fui::ActionId ACTION_WARMTH = 2;
constexpr fui::ActionId ACTION_TOGGLE = 3;
constexpr fui::ActionId ACTION_BRIGHTNESS_STEP = 4;
constexpr fui::ActionId ACTION_WARMTH_STEP = 5;
constexpr fui::ActionId ACTION_TILE = 6;  // value = tile index

// iOS-style geometry. The panel is a card hanging from the top of the screen:
// a grabber, full-width slider pills, then a 2-column tile grid. The chrome
// itself is fui::sheet / fui::sliderRow / fui::tileGrid; these constants only
// size the bands, and computePanelBottom() mirrors them.
constexpr int16_t kPanelSideMargin = 16;
constexpr int16_t kGrabberHeight = 5;     // fui::SheetProps default, mirrored here
constexpr int16_t kSliderRowHeight = 56;  // the pill itself (finger-sized)
constexpr int16_t kTileHeight = UiHighDpiProfile::enabled ? UiHighDpiProfile::buttonHeight : 84;
constexpr int16_t kTileGap = UiHighDpiProfile::enabled ? UiHighDpiProfile::controlGap : 16;
constexpr int kTileCols = 2;
// One percent per press, on the -/+ buttons and on the physical Left/Right keys
// alike (both repeat while held), so a level can be set exactly.
constexpr int BRIGHTNESS_STEP = 1;
// The dimmest setting is 1%, not 0: turning the light off is what the lamp
// button next to the slider is for, so a 0% "on" level would only be a second,
// worse way to reach the same place.
constexpr uint8_t MIN_BRIGHTNESS = 1;

uint8_t percentFromPermille(const int16_t permille) {
  int value = (static_cast<int>(permille) * 100 + 500) / 1000;
  if (value < 0) value = 0;
  if (value > 100) value = 100;
  return static_cast<uint8_t>(value);
}
}  // namespace

FrontlightPanelActivity::FrontlightPanelActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                 const bool overReader)
    : Activity("FrontlightPanel", renderer, mappedInput), UiAppHost(renderer, true) {
#ifdef SAMOS_LEGACY_PRODUCT
  this->overReader = overReader;
#else
  (void)overReader;
#endif
}

void FrontlightPanelActivity::onEnter() {
  Activity::onEnter();

  // A stored 0% predates the 1% floor (or came from the web settings): show it
  // as the floor rather than a level the slider can no longer produce. onExit
  // persists that, which is the intent — 0 is not a brightness any more.
  brightness = std::max(MIN_BRIGHTNESS, Frontlight.brightness());
  warmth = Frontlight.warmth();
  lightOn = Frontlight.isOn();
  lightOnChanged = false;
#if FREEINK_DEVICE_EEGO_A4 || defined(SAMOS_PRODUCT)
  // The first frame draws over the screen underneath (the reader's gray AA
  // page, or SamOS Home's big clock); a HALF refresh keeps the overlay clean
  // instead of ghosting the old glyphs through the sheet — on SamOS the FAST
  // differential left the underlying time doubled under the panel's clock.
  // Other boards keep the standard FAST_REFRESH first frame.
  renderer.requestNextRefresh(HalDisplay::HALF_REFRESH);
#endif

  // Seed the touch tile's restore mode from the live setting, so toggling off
  // and back on within this session returns to the mode the user had.
  if (SETTINGS.touchReaderControls != CrossPointSettings::TOUCH_READER_OFF) {
    touchModeRestore = SETTINGS.touchReaderControls;
  }

  resetUi();
  // The host app holds six handlers (UiAppHost); SamOS boards have no frontlight
  // and route every control through the tile action.
#ifdef SAMOS_LEGACY_PRODUCT
  if (!Frontlight.present()) {
    app.on(ACTION_TILE, &FrontlightPanelActivity::onTileEvent, this);
    app.setScreen(&FrontlightPanelActivity::panelScreen, this);
    requestUpdate();
    return;
  }
#endif
  app.on(ACTION_BRIGHTNESS, &FrontlightPanelActivity::onBrightnessEvent, this);
  app.on(ACTION_WARMTH, &FrontlightPanelActivity::onWarmthEvent, this);
  app.on(ACTION_TOGGLE, &FrontlightPanelActivity::onToggleEvent, this);
  app.on(ACTION_BRIGHTNESS_STEP, &FrontlightPanelActivity::onBrightnessStepEvent, this);
  app.on(ACTION_WARMTH_STEP, &FrontlightPanelActivity::onWarmthStepEvent, this);
  app.on(ACTION_TILE, &FrontlightPanelActivity::onTileEvent, this);
  app.setScreen(&FrontlightPanelActivity::panelScreen, this);
  requestUpdate();
}

void FrontlightPanelActivity::persistLightSettings() {
  // brightness/warmth are always restored unconditionally on boot (see
  // main.cpp), so they never diverge from SETTINGS at onEnter() — comparing
  // against SETTINGS here only fires on a genuine user change. lightOn has
  // no such guarantee (see lightOnChanged's declaration), so it's gated on
  // the user actually having touched it this session instead.
  const bool changed = SETTINGS.frontlightBrightness != brightness || SETTINGS.frontlightWarmth != warmth ||
                       (lightOnChanged && SETTINGS.frontlightOn != (lightOn ? 1 : 0));
  if (changed) {
    SETTINGS.frontlightBrightness = brightness;
    SETTINGS.frontlightWarmth = warmth;
    if (lightOnChanged) SETTINGS.frontlightOn = lightOn ? 1 : 0;
    SETTINGS.saveToFile();
  }
}

void FrontlightPanelActivity::onExit() {
  persistLightSettings();
  Activity::onExit();
#if FREEINK_DEVICE_EEGO_A4
  // The overlay pops back to the reader's gray AA page; force a clean first
  // frame so the panel's white region does not ghost over the text.
  renderer.requestNextFullRefresh();
#elif defined(SAMOS_PRODUCT)
  // Same ghosting on SamOS: the screen underneath repaints with a FAST
  // differential (Home's full redraw included), which does not clear the
  // panel's clock/tiles — the old time stayed doubled over Home's. Hand the
  // repaint a HALF waveform, unless the refresh tile already promoted FULL.
  if (!fullRefreshPromoted) renderer.promoteNextRefresh(HalDisplay::HALF_REFRESH);
#endif
}

void FrontlightPanelActivity::onBrightnessEvent(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<FrontlightPanelActivity*>(user);
  if (event.dragPermille < 0) return;
  self->brightness = std::max(MIN_BRIGHTNESS, percentFromPermille(event.dragPermille));
  Frontlight.setBrightness(self->brightness);
  if (!self->lightOn) {
    self->lightOn = true;
    self->lightOnChanged = true;
    Frontlight.setOn(true);
  }
}

void FrontlightPanelActivity::onWarmthEvent(const fui::ActionEvent& event, void* user) {
  auto* self = static_cast<FrontlightPanelActivity*>(user);
  if (event.dragPermille < 0) return;
  self->warmth = percentFromPermille(event.dragPermille);
  Frontlight.setWarmth(self->warmth);
}

void FrontlightPanelActivity::onToggleEvent(const fui::ActionEvent&, void* user) {
  static_cast<FrontlightPanelActivity*>(user)->toggleLight();
}

void FrontlightPanelActivity::onBrightnessStepEvent(const fui::ActionEvent& event, void* user) {
  static_cast<FrontlightPanelActivity*>(user)->adjustBrightness(event.value);
}

void FrontlightPanelActivity::onWarmthStepEvent(const fui::ActionEvent& event, void* user) {
  static_cast<FrontlightPanelActivity*>(user)->adjustWarmth(event.value);
}

void FrontlightPanelActivity::onTileEvent(const fui::ActionEvent& event, void* user) {
  static_cast<FrontlightPanelActivity*>(user)->runTile(event.value);
}

void FrontlightPanelActivity::runTile(const int idx) {
#ifdef SAMOS_LEGACY_PRODUCT
  runSamTile(static_cast<Tile>(idx));
  return;
#endif
  switch (idx) {
    case 0:  // Night mode (inverted output polarity, applied to the whole UI)
      SETTINGS.screenInverted = SETTINGS.screenInverted ? 0 : 1;
      SETTINGS.saveToFile();
      // Inversion rewrites every pixel; take the clean waveform so the panel
      // does not keep a ghost of the old polarity.
      cleanRefreshPending = true;
      requestUpdate();
      break;
    case 1:  // Ghost-cleanup refresh of the whole frame
      // Refreshing with the panel still up would clean a frame the user is
      // about to dismiss anyway: drop the panel first and let the repaint of
      // the screen underneath carry the clean waveform instead.
      renderer.promoteNextRefresh(HalDisplay::FULL_REFRESH);
      fullRefreshPromoted = true;
      close();
      break;
    case 2:  // Cycle the reading orientation
      SETTINGS.orientation = static_cast<uint8_t>((SETTINGS.orientation + 1) % 4);
      SETTINGS.saveToFile();
      // Only the setting changes: turning the renderer cropped the portrait-only
      // screens the panel opens over. The reader reflows on its next loop().
      requestUpdate();
      break;
    case 3:  // Touch reader controls (for reading with the palm on the glass)
      // Toggles the existing Settings -> Controls option, nothing lower-level:
      // that setting only governs the reader's tap/swipe handling, so the
      // panel's own gestures (including the swipe that reopens it) keep
      // working while it is off. Off remembers the mode (Tap/Swipe/Inverted
      // Tap) so toggling back does not stomp the user's choice.
      if (SETTINGS.touchReaderControls != CrossPointSettings::TOUCH_READER_OFF) {
        touchModeRestore = SETTINGS.touchReaderControls;
        SETTINGS.touchReaderControls = CrossPointSettings::TOUCH_READER_OFF;
      } else {
        SETTINGS.touchReaderControls = touchModeRestore;
      }
      SETTINGS.saveToFile();
      requestUpdate();
      break;
    default:
      break;
  }
}

void FrontlightPanelActivity::adjustBrightness(const int delta) {
  int next = static_cast<int>(brightness) + delta;
  if (next < MIN_BRIGHTNESS) next = MIN_BRIGHTNESS;
  if (next > 100) next = 100;
  if (next == brightness) return;
  brightness = static_cast<uint8_t>(next);
  Frontlight.setBrightness(brightness);
  if (!lightOn) {
    lightOn = true;
    lightOnChanged = true;
    Frontlight.setOn(true);
  }
  requestUpdate();
}

void FrontlightPanelActivity::adjustWarmth(const int delta) {
  int next = static_cast<int>(warmth) + delta;
  if (next < 0) next = 0;
  if (next > 100) next = 100;
  if (next == warmth) return;
  warmth = static_cast<uint8_t>(next);
  Frontlight.setWarmth(warmth);
  requestUpdate();
}

void FrontlightPanelActivity::toggleLight() {
  lightOn = !lightOn;
  lightOnChanged = true;
  Frontlight.setOn(lightOn);
  requestUpdate();
}

void FrontlightPanelActivity::close() { finish(); }

bool FrontlightPanelActivity::handleHomeGesture() {
  close();
  return true;
}

void FrontlightPanelActivity::loop() {
#ifdef SAMOS_LEGACY_PRODUCT
  if (overReader && pollPageTurner()) return;  // connected: panel closed itself
#endif
  const auto touch = routeTouch(mappedInput, false, /*routeHeld=*/true);
  if (touch.routed) {
    if (app.invalidated()) requestUpdate();
    if (touch) {
      if (touch.event.dragPermille >= 0) draggingSlider = true;
      return;
    }
    // Swipe up dismisses the sheet, the way it was pulled down from the top
    // edge. draggingSlider keeps a fast slider flick from closing it.
    if (!draggingSlider && mappedInput.wasSwipe() == MappedInputManager::SwipeDir::Up) {
      close();
      return;
    }
    // panelBottom > 0 guards the frame the sheet opens in: the release that
    // opened it (a status-bar tap) is still in the input snapshot when the panel
    // runs its first loop(), and panelBottom is only known once render() has
    // measured the layout — so at 0 that release read as "tapped below the
    // sheet" and closed it again before it was ever drawn.
    if (touch.snap.touchReleased && !draggingSlider && panelBottom > 0 && touch.snap.touchY >= panelBottom) {
      close();
      return;
    }
  }
  if (draggingSlider) {
    if (!touch.snap.touchHeld) draggingSlider = false;
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    close();
    return;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    toggleLight();
    return;
  }

  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left},
                                       [this] { adjustBrightness(-BRIGHTNESS_STEP); });
  buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right},
                                       [this] { adjustBrightness(BRIGHTNESS_STEP); });
}

int FrontlightPanelActivity::computePanelBottom() const {
#ifdef SAMOS_LEGACY_PRODUCT
  if (!Frontlight.present()) return samPanelHeight();
#endif
  const auto tokens = uiThemeTokens(uiTarget, true);
  const auto& metrics = uiThemeMetrics(true);
  const int16_t lineHeight = uiTarget.lineHeight(tokens.smallText.font);
  // Slim battery band + the air around it (mirrors buildPanelScreen).
  const int y0 = std::max<int>(metrics.batteryHeight, lineHeight);
  int y = tokens.spaceMd + y0 + tokens.spaceMd;
  if (Frontlight.present()) {
    // Screen::sliderRow reserves caption + spaceMd + control band, then a
    // spaceMd gap; addSliderRow() adds one more spaceMd of air after each row.
    y += lineHeight + tokens.spaceMd + kSliderRowHeight + 2 * tokens.spaceMd;  // brightness
    if (Frontlight.hasColorTemperature()) {
      y += lineHeight + tokens.spaceMd + kSliderRowHeight + 2 * tokens.spaceMd;  // warmth
    }
    y += tokens.spaceSm;
  }
  // Tiles are touch targets, so a buttons-only board gets no grid and the
  // sheet is exactly the frontlight controls.
  const int tileCount = mappedInput.hasTouch() ? kTileCount : 0;
  y += fui::tileGridHeight(static_cast<uint16_t>(tileCount), kTileCols, kTileHeight, kTileGap);
  // The sheet's grabber band: content margin + grabber + air to the edge.
  // buildPanelScreen() feeds the same theme spacings into SheetProps.
  y += tokens.spaceLg + kGrabberHeight + tokens.spaceLg + tokens.spaceMd;
  return y;
}

void FrontlightPanelActivity::panelScreen(UiScreen& screen, void* user) {
  static_cast<FrontlightPanelActivity*>(user)->buildPanelScreen(screen);
}

void FrontlightPanelActivity::addSliderRow(UiScreen& screen, const char* label, const uint8_t value,
                                           const fui::ActionId sliderAction, const fui::ActionId stepAction,
                                           const bool showToggle) {
  // Live percentage readout. The row draws before this call returns
  // (immediate mode), so borrowing a stack buffer is safe.
  char pct[8];
  snprintf(pct, sizeof(pct), "%u%%", static_cast<unsigned>(value));

  // rowProps is a member (fui::SliderRowProps embeds a 324-byte StyleSet, well
  // past the 256-byte budget a local gets — AGENTS.md). Every field that
  // varies between the two rows is reassigned here; the rest keep their
  // constructed defaults, which already match the panel's card language.
  rowProps.label = label;
  rowProps.value = pct;
  rowProps.sliderValue = value;
  rowProps.sliderAction = sliderAction;
  rowProps.decrement = stepAction;
  rowProps.increment = stepAction;
  rowProps.decrementValue = -BRIGHTNESS_STEP;
  rowProps.incrementValue = BRIGHTNESS_STEP;
  if (showToggle) {
    // Lamp on/off after the +: the sliders set the level, this kills the light
    // outright. Filled glyph = on, outline = off.
    rowProps.toggleAction = ACTION_TOGGLE;
    rowProps.toggleIcon = fui::bitmapFromIcon(lightOn ? icon_sun_filled_32 : icon_sun_32);
  } else {
    rowProps.toggleAction = fui::NO_ACTION;
    rowProps.toggleIcon = fui::BitmapRef{};
  }
  screen.sliderRow(rowProps, kSliderRowHeight);
  // The wrapper's own trailing gap is one spaceMd; double it so the rows
  // breathe — a control band this tall reads cramped at the list cadence.
  screen.spacer(screen.theme().spaceMd);
}

void FrontlightPanelActivity::buildPanelScreen(UiScreen& screen) {
#ifdef SAMOS_LEGACY_PRODUCT
  buildSamPanel(screen);
  return;
#endif
  const auto& theme = screen.theme();

  // Sheet chrome first: the card body, the 2px rule along its bottom edge, and
  // the grabber on the edge the sheet is dragged from. Screen::sheet() also
  // clamps the content area to the sheet, so every band below lays out inside
  // it. (No header: the panel is a floating card, and its own grabber says
  // what it is.)
  fui::SheetProps sheetProps;
  // A roomy band above the bottom rule: the grabber gets a full spaceLg of
  // air on both sides so the last row of content never crowds the sheet edge.
  sheetProps.grabberMargin = theme.spaceLg;
  sheetProps.grabberInset = static_cast<int16_t>(theme.spaceLg + theme.spaceMd);
  screen.sheet(sheetProps, static_cast<int16_t>(panelBottom));
  screen.insetContent(fui::Insets{0, kPanelSideMargin, 0, kPanelSideMargin});

  // Reuse the exact battery renderer and header rectangle used by Home. Call
  // the base implementation directly because RoundedRaff suppresses its
  // untitled Home header.
  {
    const auto& metrics = uiThemeMetrics(true);
    screen.spacer(theme.spaceMd);
    const int16_t bandH = std::max<int16_t>(static_cast<int16_t>(metrics.batteryHeight),
                                            screen.target().lineHeight(theme.smallText.font));
    screen.takeTop(bandH, theme.spaceMd);
    GUI.drawHeaderWithStyle(
        renderer, Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.homeTopPadding - metrics.topPadding},
        nullptr, nullptr, true, true);
  }

  if (Frontlight.present()) {
    addSliderRow(screen, tr(STR_BRIGHTNESS), brightness, ACTION_BRIGHTNESS, ACTION_BRIGHTNESS_STEP,
                 /*showToggle=*/true);
    if (Frontlight.hasColorTemperature()) {
      addSliderRow(screen, tr(STR_WARMTH), warmth, ACTION_WARMTH, ACTION_WARMTH_STEP, /*showToggle=*/false);
    }
    screen.spacer(theme.spaceSm);
  }

  // Quick-setting tiles. Two columns of finger-sized cards; a tile whose
  // setting is currently on draws filled (StateChecked -> selected style).
  // Touch boards only — the tiles are touch targets.
  if (mappedInput.hasTouch()) {
    static constexpr StrId kOrientNames[4] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW,
                                              StrId::STR_ORIENTATION_INVERTED, StrId::STR_LANDSCAPE_CCW};
    // The orientation tile is labelled with just the current mode ("Portrait"):
    // the mode names say what the tile is about on their own.
    const char* orientLabel = I18N.get(kOrientNames[SETTINGS.orientation % 4]);
    const bool touchOn = SETTINGS.touchReaderControls != CrossPointSettings::TOUCH_READER_OFF;

    const char* labels[kTileCount] = {tr(STR_NIGHT_MODE), tr(STR_FORCE_REFRESH), orientLabel, tr(STR_TOUCH_TOGGLE)};
    const fui::State states[kTileCount] = {SETTINGS.screenInverted ? fui::StateChecked : fui::StateNormal,
                                           fui::StateNormal, fui::StateNormal,
                                           // Filled when touch reader controls are OFF — the non-default,
                                           // attention-worthy state.
                                           touchOn ? fui::StateNormal : fui::StateChecked};

    for (int id = 0; id < kTileCount; ++id) {
      gridItems[id].label = labels[id];
      gridItems[id].value = static_cast<int16_t>(id);
      gridItems[id].state = states[id];
      gridItems[id].icon = id == 3 ? GUI.checkboxIcon(touchOn) : fui::BitmapRef{};
    }
    gridProps.items = gridItems;
    gridProps.count = static_cast<uint16_t>(kTileCount);
    gridProps.action = ACTION_TILE;
    gridProps.tileHeight = kTileHeight;
    gridProps.gap = kTileGap;
    gridProps.iconOnRight = true;
    screen.tileGrid(gridProps);
  }
}

#ifdef SAMOS_LEGACY_PRODUCT
namespace {
// Round actions: a circle per column, the label under it.
constexpr int16_t kActionDiameter = 96;
constexpr int16_t kActionLabelGap = 10;
constexpr int kActionColumns = 4;
// Clean-refresh choices in REFRESH_FREQUENCY order (pages between clean refreshes; 0 = never).
constexpr int kRefreshPages[] = {1, 5, 10, 15, 30, 0};
}  // namespace

void FrontlightPanelActivity::runSamTile(const Tile tile) {
  // v3.9: every tile retracts the panel once its action is done (the user
  // had to dismiss it by hand after each tap). Tiles that open a sub-page
  // (Standby, WiFi picker, Bluetooth pairing) close on return instead of
  // landing back on the panel; Transfer replaces the panel outright and
  // Reboot restarts, so those never showed it again either. The one
  // deliberate exception is the page-turner tile while a connect is in
  // flight or has just failed: it stays so the tile can show
  // connecting/failed, and closes the moment the remote connects.
  switch (tile) {
    case Tile::Night:
      SETTINGS.screenInverted = SETTINGS.screenInverted ? 0 : 1;
      SETTINGS.saveToFile();
      // Inversion rewrites every pixel; onExit() already promotes the
      // repaint underneath to HALF, which re-drives the flipped frame.
      close();
      break;
    case Tile::Refresh:
      renderer.promoteNextRefresh(HalDisplay::FULL_REFRESH);
      fullRefreshPromoted = true;
      close();
      break;
    case Tile::Standby:
      // Standby goes on top of the panel, so waking returns to whatever the panel
      // opened over (a book stays open); the panel then closes itself.
      startActivityForResultWith<StandbyActivity>([this](const ActivityResult&) { close(); });
      break;
    case Tile::Transfer:
      activityManager.goToFileTransfer();
      break;
    case Tile::Screenshot:
      // Arm the capture, then close: ActivityManager waits for the screen
      // underneath to repaint after the pop and captures that frame, so
      // the panel itself is not in the image.
      ScreenshotUtil::requestDeferredScreenshot();
      close();
      break;
    case Tile::Wifi:
      // WiFi switch (v3.8), mirroring the Home Wi-Fi tile: on -> off here
      // (and hand the radio back to the BLE page turner if it is enabled);
      // off -> the scan screen with auto-connect on top of the panel. The
      // picker completes by itself once connected (or cancelled), and
      // v3.9 closes the panel on return either way, so joining a network
      // lands straight back on the screen underneath.
      if (WiFi.getMode() != WIFI_MODE_NULL) {
        WiFi.disconnect(true);
        WiFi.mode(WIFI_OFF);
        if (SETTINGS.bluetoothEnabled) {
          RenderLock lock;
          bleinput::ensureStarted(renderer, bleinput::StartContext::Explicit);
        }
        close();
      } else {
        startActivityForResultWith<WifiSelectionActivity>([this](const ActivityResult&) { close(); },
                                                          /*autoConnect=*/true);
      }
      break;
    case Tile::Bluetooth:
      // Bluetooth (page turner) switch (v3.8), mirroring the Bluetooth
      // settings toggle: the setting persists, on starts the BLE host
      // (main.cpp keeps it down while Wi-Fi is up), off stops it outright.
      SETTINGS.bluetoothEnabled = SETTINGS.bluetoothEnabled ? 0 : 1;
      SETTINGS.saveToFile();
      if (SETTINGS.bluetoothEnabled) {
        RenderLock lock;
        bleinput::ensureStarted(renderer, bleinput::StartContext::Explicit);
      } else {
        bleConnectPending = false;
        bleConnectFailed = false;
        bleinput::stop();
      }
      close();
      break;
    case Tile::Orientation:
      SETTINGS.orientation = static_cast<uint8_t>((SETTINGS.orientation + 1) % 4);
      SETTINGS.saveToFile();
      close();
      break;
    case Tile::Clean:
      cycleCleanRefresh();
      close();
      break;
    case Tile::AutoPage:
      samAutoPageTurnRequested() = true;
      close();
      break;
    case Tile::PageTurner:
      connectPageTurner();
      break;
    case Tile::Reboot:
      // Quick reboot (v3.4, confirm added v3.25): tap shows a
      // confirmation first; only 確認 restarts, 取消/Back returns
      // to the panel. Reading progress is saved on every page turn
      // and settings on every change, so a plain software reset
      // loses neither; the splash shows again like a power-on.
      startActivityForResultWith<ConfirmationActivity>(
          [this](const ActivityResult& result) {
            if (!result.isCancelled) {
              persistLightSettings();
              esp_restart();
            }
            requestUpdate();
          },
          "重開機？", "閱讀進度與設定已保存", ConfirmationActivity::BodyPlacement::Page, false);
      break;
    case Tile::Shutdown:
      startActivityForResultWith<ConfirmationActivity>(
          [this](const ActivityResult& result) {
            if (!result.isCancelled) activityManager.requestPowerOff();
            requestUpdate();
          },
          "關機？", "閱讀進度與設定已保存", ConfirmationActivity::BodyPlacement::Page, false);
      break;
  }
}

FrontlightPanelActivity::BleTileState FrontlightPanelActivity::bleTileState() const {
#if FREEINK_CAP_BLE_HID_HOST
  if (BleHid.isConnected()) return BleTileState::Connected;
  if (bleConnectPending || BleHid.isConnecting()) return BleTileState::Connecting;
#endif
  return bleConnectFailed ? BleTileState::Failed : BleTileState::Idle;
}

void FrontlightPanelActivity::connectPageTurner() {
#if FREEINK_CAP_BLE_HID_HOST
  if (BleHid.isConnected()) {
    close();  // already connected: the tap just returns to the book
    return;
  }
  if (bleConnectPending) return;  // a connect from this tile is already running
  bleConnectFailed = false;
  // Same lifecycle rules as the reader/Bluetooth settings: BLE only runs with
  // Wi-Fi down (main.cpp stops it otherwise), so don't start a doomed attempt.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    bleConnectFailed = true;
    requestUpdate();
    return;
  }
  if (!SETTINGS.bluetoothEnabled) {
    SETTINGS.bluetoothEnabled = 1;
    SETTINGS.saveToFile();
  }
  bleinput::StartResult result;
  {
    RenderLock lock;
    result = bleinput::ensureStarted(renderer, bleinput::StartContext::Explicit);
  }
  if (result != bleinput::StartResult::Started && result != bleinput::StartResult::AlreadyRunning) {
    bleConnectFailed = true;
    requestUpdate();
    return;
  }
  if (BleHid.isConnected()) {
    close();
    return;
  }
  if (BleHid.pairedCount() == 0) {
    // Nothing paired yet: first pairing needs the scan list, so reuse the
    // existing Bluetooth settings screen on top of the panel (like Standby);
    // v3.9 closes the panel on return either way, back to the book.
    startActivityForResultWith<BluetoothSettingsActivity>([this](const ActivityResult&) { close(); });
    return;
  }
  // Bonded remote: reconnect now instead of waiting out the auto-reconnect
  // backoff. An attempt already in flight (auto-reconnect) is left alone;
  // either way pollPageTurner() watches for the result.
  bleConnectPending = true;
  bleWaitUntil = millis() + 20000;
  if (!BleHid.isConnecting() && !BleHid.connect(BleHid.paired(0).addr)) {
    bleConnectPending = false;
    bleConnectFailed = true;
  }
  requestUpdate();
#else
  bleConnectFailed = true;
  requestUpdate();
#endif
}

bool FrontlightPanelActivity::pollPageTurner() {
#if FREEINK_CAP_BLE_HID_HOST
  if (bleConnectPending) {
    if (BleHid.isConnected()) {
      bleConnectPending = false;
      close();
      return true;
    }
    char reason[48];
    if (BleHid.takeConnectFailure(reason, sizeof(reason)) || millis() > bleWaitUntil) {
      // Auto-reconnect keeps cycling the bonds in the background; the tile
      // flips to Connected on its own if a later attempt lands.
      bleConnectPending = false;
      bleConnectFailed = true;
      requestUpdate();
    }
  }
#endif
  // Repaint only when the tile's shown state actually changed (e.g. an
  // auto-reconnect landing while the panel is open); bleShownState is seeded
  // by buildSamPanel() on every render.
  const int state = static_cast<int>(bleTileState());
  if (bleShownState >= 0 && state != bleShownState) requestUpdate();
  return false;
}

void FrontlightPanelActivity::cycleCleanRefresh() {
  const int count = static_cast<int>(std::size(kRefreshPages));
  SETTINGS.refreshFrequency = static_cast<uint8_t>((std::min<int>(SETTINGS.refreshFrequency, count - 1) + 1) % count);
  SETTINGS.saveToFile();
  // No requestUpdate: the tile closes the panel right after cycling (v3.9),
  // so the new interval shows on the next pull-down instead.
}

// Mirrors buildSamPanel() band by band so the sheet is sized before it is drawn.
int FrontlightPanelActivity::samPanelHeight() const {
  const auto tokens = uiThemeTokens(uiTarget, true);
  const auto& metrics = uiThemeMetrics(true);
  const int small = uiTarget.lineHeight(tokens.smallText.font);
  const int title = uiTarget.lineHeight(tokens.titleText.font);
  const int actionRow = kActionDiameter + kActionLabelGap + small;
#ifdef SAMOS_PRODUCT
  // Unified 36 px status band (StatusBarSpec.h); applyHeaderStatus
  // forces the glyph/strip, this reserves the matching height.
  int y = tokens.spaceMd + std::max<int>({metrics.batteryHeight, title, StatusBarSpec::kHeight}) + tokens.spaceXs;
#else
  int y = tokens.spaceMd + std::max<int>(metrics.batteryHeight, title) + tokens.spaceXs;  // clock and battery
#endif
  y += small;                                                                             // date line
  if (mappedInput.hasTouch()) {
    y += 2 * tokens.spaceLg + actionRow;       // common actions (rule + row)
    y += tokens.spaceLg + actionRow;           // screenshot row
    if (overReader) y += 2 * tokens.spaceLg + small + tokens.spaceMd + actionRow;
  }
  y += tokens.spaceLg + kGrabberHeight + tokens.spaceLg + tokens.spaceMd;  // grabber band
  return y;
}

void FrontlightPanelActivity::roundActionRow(UiScreen& screen, const RoundAction* actions, const int count) {
  const auto& theme = screen.theme();
  auto& target = screen.target();
  auto label = theme.smallText;
  label.maxLines = 1;
  label.align = fui::TextAlign::Center;
  const int16_t labelHeight = target.lineHeight(theme.smallText.font);
  const auto row = screen.takeTop(static_cast<int16_t>(kActionDiameter + kActionLabelGap + labelHeight), 0);
  const int16_t column = static_cast<int16_t>(row.width / kActionColumns);
  for (int i = 0; i < count; ++i) {
    const RoundAction& action = actions[i];
    const fui::Rect cell{static_cast<int16_t>(row.x + i * column), row.y, column, row.height};
    const fui::Rect circle{static_cast<int16_t>(cell.x + (column - kActionDiameter) / 2), cell.y, kActionDiameter,
                           kActionDiameter};
    constexpr uint8_t radius = kActionDiameter / 2;
    // On = a filled disc with the icon knocked out in white; off = a hairline ring.
    if (action.on) {
      target.fill(circle, fui::Paint::solid(fui::Color::Black), radius);
    } else {
      target.fill(circle, fui::Paint::solid(fui::Color::White), radius);
      target.stroke(circle, fui::Paint::solid(fui::Color::Black), 2, radius);
    }
    const freeink::Icon& icon = *action.icon;
    target.bitmap(fui::Rect{static_cast<int16_t>(circle.x + (kActionDiameter - icon.w) / 2),
                            static_cast<int16_t>(circle.y + kActionDiameter / 2 - icon.opticalCenterY),
                            static_cast<int16_t>(icon.w), static_cast<int16_t>(icon.h)},
                  fui::bitmapFromIcon(icon), fui::BitmapMode::Center,
                  fui::Paint::solid(action.on ? fui::Color::White : fui::Color::Black));
    target.text(fui::Rect{cell.x, static_cast<int16_t>(circle.bottom() + kActionLabelGap), cell.width, labelHeight},
                action.label, label);
    // The whole column (disc and label) is the touch target.
    screen.frame().hit(cell, ACTION_TILE, static_cast<int16_t>(action.tile), fui::InputTouch);
  }
}

void FrontlightPanelActivity::buildSamPanel(UiScreen& screen) {
  const auto& theme = screen.theme();
  fui::SheetProps sheetProps;
  sheetProps.grabberMargin = theme.spaceLg;
  sheetProps.grabberInset = static_cast<int16_t>(theme.spaceLg + theme.spaceMd);
  screen.sheet(sheetProps, static_cast<int16_t>(panelBottom));
  screen.insetContent(fui::Insets{0, theme.spaceLg, 0, theme.spaceLg});
  auto& target = screen.target();
  SamPageUi::Bold bold(renderer, 1);
  auto small = theme.smallText;
  small.maxLines = 1;
  const int16_t smallHeight = target.lineHeight(theme.smallText.font);

  // Clock on the left of the status band, battery on the right where Home draws it.
  const auto& metrics = uiThemeMetrics(true);
  screen.spacer(theme.spaceMd);
#ifdef SAMOS_PRODUCT
  const auto band = screen.takeTop(
      std::max<int16_t>({static_cast<int16_t>(metrics.batteryHeight), target.lineHeight(theme.titleText.font),
                         static_cast<int16_t>(StatusBarSpec::kHeight)}),
      theme.spaceXs);
#else
  const auto band = screen.takeTop(
      std::max<int16_t>(static_cast<int16_t>(metrics.batteryHeight), target.lineHeight(theme.titleText.font)),
      theme.spaceXs);
#endif
  // Battery only: this panel draws its own big clock in the same band, so
  // the header clock (SETTINGS.clockShowInHeader) must not double it.
  GUI.drawHeaderWithStyle(
      renderer, Rect{0, metrics.topPadding, renderer.getScreenWidth(), metrics.homeTopPadding - metrics.topPadding},
      nullptr, nullptr, true, true, /*showClock=*/false);
  std::tm local{};
  const bool haveTime = halClock.localTime(local);
  if (!haveTime || !TimeUtils::formatCurrentTime(timeText, sizeof(timeText), SETTINGS.clockFormat == 1)) {
    snprintf(timeText, sizeof(timeText), "--:--");
  }
  auto clock = theme.titleText;
  clock.bold = true;
  clock.maxLines = 1;
  target.text(fui::Rect{band.x, band.y, static_cast<int16_t>(band.width / 2), band.height}, timeText, clock);
  char date[40] = {};
  if (haveTime) {
    static constexpr StrId weekdays[] = {
        StrId::STR_CAL_WEEKDAY_SUN, StrId::STR_CAL_WEEKDAY_MON, StrId::STR_CAL_WEEKDAY_TUE, StrId::STR_CAL_WEEKDAY_WED,
        StrId::STR_CAL_WEEKDAY_THU, StrId::STR_CAL_WEEKDAY_FRI, StrId::STR_CAL_WEEKDAY_SAT};
    snprintf(date, sizeof(date), tr(STR_SAM_LEGACY_HOME_DATE), static_cast<unsigned>(local.tm_mon + 1),
             static_cast<unsigned>(local.tm_mday), I18N.get(weekdays[std::clamp(local.tm_wday, 0, 6)]));
  }
  char today[40];
  snprintf(today, sizeof(today), tr(STR_SAM_HOME_TODAY),
           static_cast<unsigned>(READING_STATS.getTodayReadingMs() / 60000));
  snprintf(infoText, sizeof(infoText), haveTime ? "%s · %s" : "%s%s", date, today);
  target.text(screen.takeTop(smallHeight, 0), infoText, small);

  // Round actions are touch targets; a buttons-only board keeps just the clock.
  if (!mappedInput.hasTouch()) return;
  const auto rule = [&] {
    screen.spacer(theme.spaceLg);
    const auto line = screen.takeTop(1, 0);
    target.fill(line, fui::Paint::solid(fui::Color::Black));
    screen.spacer(theme.spaceLg);
  };

  rule();
  const bool night = SETTINGS.screenInverted != 0;
  const RoundAction common[] = {
      {Tile::Night, &icon_sam_night_40, tr(STR_NIGHT_MODE), night},
      {Tile::Refresh, &icon_sam_refresh_40, "刷新", false},  // v3.30 rename
      {Tile::Transfer, &icon_sam_transfer_40, tr(STR_FILE_TRANSFER), false},
      {Tile::Standby, &icon_sam_standby_40, tr(STR_SAM_STANDBY_NOW), false},
  };
  roundActionRow(screen, common, static_cast<int>(std::size(common)));
  screen.spacer(theme.spaceLg);
  // Screenshot, then the WiFi / Bluetooth switches, then quick reboot last
  // (v3.8): a filled disc means the radio is on.
  const RoundAction capture[] = {
      {Tile::Screenshot, &icon_sam_images_40, tr(STR_SCREENSHOT_BUTTON), false},
      {Tile::Wifi, &icon_sam_network_40, tr(STR_SAM_WIFI), WiFi.getMode() != WIFI_MODE_NULL},
      {Tile::Reboot, &icon_sam_power_40, "重開機", false},
      {Tile::Shutdown, &icon_sam_power_40, "關機", false},
  };
  roundActionRow(screen, capture, static_cast<int>(std::size(capture)));

  if (!overReader) return;
  // Reading: only over a book, where each of these changes the page underneath.
  rule();
  target.text(screen.takeTop(smallHeight, theme.spaceMd), tr(STR_SAM_CC_READING), small);
  static constexpr StrId kOrientNames[4] = {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW,
                                            StrId::STR_ORIENTATION_INVERTED, StrId::STR_LANDSCAPE_CCW};
  const uint8_t orientation = SETTINGS.orientation % 4;
  const bool portrait = orientation == 0 || orientation == 2;
  const int refreshIndex = std::min<int>(SETTINGS.refreshFrequency, static_cast<int>(std::size(kRefreshPages)) - 1);
  if (kRefreshPages[refreshIndex] == 0) {
    snprintf(refreshText, sizeof(refreshText), "%s", tr(STR_SAM_CC_FULL_REFRESH_OFF));
  } else {
    snprintf(refreshText, sizeof(refreshText), tr(STR_SAM_CC_FULL_REFRESH), kRefreshPages[refreshIndex]);
  }
  // Page turner: the label carries the live state (connect / connecting /
  // connected / failed) and the disc fills once connected.
  const BleTileState bleState = bleTileState();
  bleShownState = static_cast<int>(bleState);
  const char* bleLabel = tr(STR_SAM_CONNECT_PAGE_TURNER);
  if (bleState == BleTileState::Connecting)
    bleLabel = tr(STR_CONNECTING);
  else if (bleState == BleTileState::Connected)
    bleLabel = tr(STR_SAM_CONNECTED);
  else if (bleState == BleTileState::Failed)
    bleLabel = tr(STR_BT_CONNECTION_FAILED);
  const RoundAction reading[] = {
      {Tile::Orientation, portrait ? &icon_sam_portrait_40 : &icon_sam_landscape_40,
       I18N.get(kOrientNames[orientation]), false},
      {Tile::Clean, &icon_sam_clean_40, refreshText, false},
      {Tile::PageTurner, &icon_sam_bluetooth_40, bleLabel, bleState == BleTileState::Connected},
      {Tile::AutoPage, &icon_sam_refresh_40, "自動翻頁", false},
  };
  roundActionRow(screen, reading, static_cast<int>(std::size(reading)));
}
#endif

void FrontlightPanelActivity::render(RenderLock&&) {
  panelBottom = computePanelBottom();

  // fui::sheet draws the card body, its bottom rule, and the grabber during
  // renderUi(); the battery band at the card's top is part of the screen build.
  renderUi();

  // A tile that rewrote the whole frame (night mode) re-drives every pixel
  // once; ordinary repaints stay on the fast path. HALF: strong enough to
  // flip the whole frame's polarity without the FULL waveform's blackout
  // flash. Any faint residue clears with the panel's dedicated refresh tile
  // or the next scheduled clean refresh.
#if FREEINK_DEVICE_EEGO_A4
  renderer.displayBuffer(cleanRefreshPending ? HalDisplay::FULL_REFRESH : HalDisplay::FAST_REFRESH);
#else
  renderer.displayBuffer(cleanRefreshPending ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
#endif
  cleanRefreshPending = false;
}
