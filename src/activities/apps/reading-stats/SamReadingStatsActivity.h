#pragma once
#ifdef SAMOS_LEGACY_PRODUCT

#include <cstdint>

#include "activities/UiListActivity.h"

// SamOS reading statistics: one page, no menu. Today against the daily goal with
// the logo's dog reacting to it, this week's days, three totals and one small fact
// that changes daily, all from ReadingStatsStore.
class SamReadingStatsActivity final : public UiListActivity {
 public:
  SamReadingStatsActivity(GfxRenderer& renderer, MappedInputManager& input)
      : UiListActivity("SamReadingStats", renderer, input) {}

 protected:
  int listCount() const override { return 0; }
  const char* headerTitle() const override;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int) override {}
};

#endif
