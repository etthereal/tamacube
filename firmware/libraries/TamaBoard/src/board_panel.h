// The AMOLED panel as the three apps start it: Arduino_CO5300, except after a software restart with the loading screen up
// (boardLoadingSurvivedRestart), when its start leaves the panel alone: no reset, no init commands (it is still set up from before the
// restart), so the picture stays. Include only where the Arduino_GFX library is used.
#pragma once
#include <Arduino_GFX_Library.h>

#include "board_loading.h"

class BoardPanel : public Arduino_CO5300 {
 public:
  using Arduino_CO5300::Arduino_CO5300;

 protected:
  void tftInit() override {
    if (!boardPanelKeepPicture())
      Arduino_CO5300::tftInit();
  }
};
