#pragma once

#include "hooks.h"

namespace nier {

  // Typed hook on Hw::cGraphicContextDx11 vf2: int SetRenderTarget(context, renderTarget, depth).
  // renderTarget: +0xC width, +0x10 height, +0x68 implementation (its +0x80 holds the D3D11 view); depth may be
  // null (the context keeps the last one at +0x88). The call also clears the context's state cache.
  // Every 30 s the pass list of one whole frame is written to the log.
  void hookPasses(HookedClass& context, const HookedClass& device);
  void reportPasses(uint32_t seconds);

  // vf2 calls since start (only grows; fixedstate.cpp uses it to notice render target changes)
  uint64_t renderTargetChanges();

}
