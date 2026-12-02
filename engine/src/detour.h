#pragma once

#include <cstddef>
#include <cstdint>

namespace nier {

  // Minimal inline hook: the first instruction(s) of the target must be position independent and exactly match
  // 'expect' (len >= 5 bytes, whole instructions). The target gets a 5-byte jmp to a relay page allocated within
  // 2 GB of it; the relay jumps to 'hook'. *trampoline runs the copied bytes and continues in the target.
  // Install while no other thread can run the target (DllMain, before the game starts its threads).
  bool detourFunction(void* target, const uint8_t* expect, size_t len, void* hook, void** trampoline);

}
