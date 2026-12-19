#pragma once
#ifdef SAMOS_LEGACY_PRODUCT

#include <I18n.h>

#include <cstdint>

#include "activities/UiListActivity.h"
#include "components/OptionPopup.h"

// One row of a SamOS settings sub-page: an on/off switch (options == nullptr) or a
// choice from a list, bound to a CrossPointSettings field. A section caption is drawn
// above the row when `section` is set.
struct SamOptionRow {
  StrId label;
  uint8_t* field;
  const StrId* options = nullptr;
  uint8_t optionCount = 0;
  StrId section = StrId::STR_NONE_OPT;
};

struct SamOptionList {
  StrId title;
  const SamOptionRow* rows;
  int count;
};

namespace SamOptionLists {
// Settings -> System -> Gestures: every touch gesture in one place.
const SamOptionList& gestures();
// Settings -> System -> Keys: the strip keys under the screen and the power key.
const SamOptionList& keys();
}  // namespace SamOptionLists

// A settings sub-page of switches and choices (Gestures, Keys). Each change is saved
// as soon as it is made.
class SamOptionListActivity final : public UiListActivity {
 public:
  SamOptionListActivity(GfxRenderer& renderer, MappedInputManager& input, const SamOptionList& list)
      : UiListActivity("SamOptionList", renderer, input), list(list) {}

 protected:
  int listCount() const override { return list.count; }
  const char* headerTitle() const override;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  bool handleCustomInput() override;
  void render(RenderLock&& lock) override;

 private:
  const SamOptionList& list;
  OptionPopup optionPopup;
};

#endif
