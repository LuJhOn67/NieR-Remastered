#pragma once

#include <cstdint>

namespace nier {

  // Diagnostics for "the game sits on a black screen": every report logs whether the game window has the
  // foreground, the game's own window flags (WM_ACTIVATE inactive, WM_SIZE minimized), its platform state word
  // (bit 2 inactive, 4 minimized, 0x20 overlay: input is dropped and the pause menu opens while any is set,
  // unless the game's background option is on), the main loop's pause flag and the two scene-ready flags that
  // select "UI only" or the full scene. Addresses are per build (2021 60D3A8D2, 2026 6AC89519).
  void reportState(uint32_t seconds);

}
