#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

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

  // Points one vtable slot at a typed hook (the game's function stays in cls.original)
  bool patchSlot(HookedClass& cls, uint32_t slot, void* hook);

  // A value at a byte offset inside a game object (memcpy: no alignment or aliasing assumptions)
  template<typename T> T field(const void* p, size_t offset) {
    T v;
    std::memcpy(&v, static_cast<const uint8_t*>(p) + offset, sizeof(T));
    return v;
  }

  template<typename T> T field(uint64_t p, size_t offset) {
    return field<T>(reinterpret_cast<const void*>(p), offset);
  }
  void startReporter(HookedClass* classes, uint32_t count);

}
