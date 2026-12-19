#pragma once
#ifdef SAMOS_PRODUCT
#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// SamOS reader 3x3 touch-zone settings: pick a preset layout, or tap a
// cell to cycle its action (none / previous page / next page / reader
// menu / bookmark / dictionary). Every change persists immediately to
// CrossPointSettings (samTouchZonePreset + samTouchZones). Buttons work
// too: Up/Down move between the preset row and the cells, Left/Right (or
// Confirm) cycle the selected row/cell.
class SamTouchZoneActivity final : public Activity {
 public:
  SamTouchZoneActivity(GfxRenderer& renderer, MappedInputManager& mappedInput);
  void onEnter() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  // Selection 0 is the preset row; 1..9 are the grid cells (row-major).
  static constexpr int kSelectionCount = 10;
  int selected = 0;
  ButtonNavigator buttonNavigator;
  void cyclePreset(int delta);
  void cycleCell(int cell, int delta);
};
#endif  // SAMOS_PRODUCT
