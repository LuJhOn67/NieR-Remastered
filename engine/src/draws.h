#pragma once

#include "hooks.h"

namespace nier {

  // Typed hooks on the six draw slots of Hw::cGraphicContextDx11 (from the reverse engineering of the 2021 build):
  //   vf45 Draw(desc)            desc { int primType; int firstVertex; int primCount }
  //   vf46 DrawIndexed(desc)     desc { int primType; int firstIndex; int baseVertex; ?; int primCount }
  //   vf47 / vf48 instanced, vf49 DrawInstancedIndirect, vf50 DrawIndexedInstancedIndirect
  // Each records the call and the primitive type, then calls the game's function.
  void hookDraws(HookedClass& context);
  void reportDraws(uint32_t seconds);
  uint64_t drawTotal();   // draw calls since start

}
