#pragma once

#include <cstddef>
#include <cstdint>

#include "hooks.h"

namespace nier {

  // Minimal inline hook: the first instruction(s) of the target must be position independent and exactly match
  // 'expect' (len >= 5 bytes, whole instructions). The target gets a 5-byte jmp to a relay page allocated within
  // 2 GB of it; the relay jumps to 'hook'. *trampoline runs the copied bytes and continues in the target.
  // Install while no other thread can run the target (DllMain, before the game starts its threads).
  bool detourFunction(void* target, const uint8_t* expect, size_t len, void* hook, void** trampoline);

  // Hooks the function a class's slot jumps to ("add rcx, imm32 ; jmp maker") instead of the slot: the game also calls its
  // makers directly, past the vtable (the shaders and vertex buffer of its format converting copy). A slot that is not
  // such a jump, or a maker that does not begin with 'start', is hooked in the vtable as before.
  void hookMaker(HookedClass& cls, uint32_t slot, const uint8_t (&start)[5], void* hook, void** original);

}
