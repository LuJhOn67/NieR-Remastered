#pragma once

#include <atomic>

#include "frame.h"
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

  // Whether the game's own D3D11 draws can be left out this frame: only while our picture keeps coming (`shown` = pictures
  // shown so far), so that the game's is back on screen a few frames after ours stops
  struct GameDraws {
    static constexpr uint32_t Grace = 8u;
    uint64_t last = 0;
    uint32_t still = Grace;
    std::atomic<bool> off = false;

    // Once a frame
    void step(bool wanted, uint64_t shown) {
      still = shown != last ? 0u : still < Grace ? still + 1u : Grace;
      last = shown;
      off = wanted && still < Grace;
    }

    // Any thread, each draw. After a GPU hang or a lost device no frame of ours comes to step any more
    bool leftOut() const {
      return off.load(std::memory_order_relaxed) && !frameStopped();
    }
  };

}
