#pragma once

#include "hooks.h"

namespace nier {

  // Typed hook on Hw::cGraphicDeviceDx11 vf15 (thunk: this += 0x98, jmp CreateTextureFromDDS 0x140259D60 in the
  // 2021 build): int (device, Hw texture object* out, desc*), desc { ?, const char* dds, uint32 size, int ?, ?, int mode,
  // int sRGB at +0x24 }. Logs every texture the game creates from a DDS file.
  void hookTextures(HookedClass& device);
  void reportTextures(uint32_t seconds);

}
