#pragma once

#include <cstdint>

#include "game.h"

namespace nier {

  // Stage 1: every slot of a vtable is redirected to a small thunk that counts the call and jumps to the game's
  // function, so nothing changes in the game and no signature has to be known yet.
  struct HookedClass {
    const char*  label = nullptr;          // short name for the log, e.g. "Device"
    VTable       vtable;
    void**       original = nullptr;       // copy of the game's slots
    uint64_t*    counts = nullptr;         // calls per slot since start (only grow)
    uint64_t*    totals = nullptr;         // snapshot of counts at the last report (reporter thread only)
  };

  bool hookClass(HookedClass& cls);
  void startReporter(HookedClass* classes, uint32_t count);

}
