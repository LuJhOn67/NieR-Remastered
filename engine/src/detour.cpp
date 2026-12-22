#include "detour.h"

#include <windows.h>

#include <cstring>

#include "log.h"

namespace nier {

  namespace {

    // jmp qword ptr [rip+0] ; dq address  (14 bytes, position independent)
    uint8_t* writeAbsJump(uint8_t* at, const void* to) {
      at[0] = 0xFF; at[1] = 0x25;
      std::memset(at + 2, 0, 4);
      std::memcpy(at + 6, &to, 8);
      return at + 14;
    }

    // A page within +-2 GB of 'near', so a rel32 jmp from 'near' reaches it
    uint8_t* allocNear(const void* nearAddr) {
      SYSTEM_INFO si;
      ::GetSystemInfo(&si);
      const uintptr_t gran = si.dwAllocationGranularity;
      const uintptr_t origin = reinterpret_cast<uintptr_t>(nearAddr);
      const uintptr_t range = 0x70000000u;
      uintptr_t lo = origin > range ? origin - range : gran;
      uintptr_t hi = origin + range;

      // Search upwards and downwards from the target, nearest first
      for (uintptr_t step = 0; step < range; step += gran) {
        for (int dir = 0; dir < 2; dir++) {
          uintptr_t addr = dir ? (origin + step) : (origin - step);
          addr &= ~(gran - 1);

          if (addr < lo || addr > hi)
            continue;

          MEMORY_BASIC_INFORMATION mbi;

          if (!::VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) || mbi.State != MEM_FREE)
            continue;

          void* p = ::VirtualAlloc(reinterpret_cast<void*>(addr), si.dwPageSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);

          if (p)
            return static_cast<uint8_t*>(p);
        }
      }

      return nullptr;
    }

  }


  bool detourFunction(void* target, const uint8_t* expect, size_t len, void* hook, void** trampoline) {
    auto code = static_cast<uint8_t*>(target);

    if (len < 5u || len > 32u || std::memcmp(code, expect, len)) {
      log("detour %p: unexpected code, not hooked", target);
      return false;
    }

    uint8_t* page = allocNear(target);

    if (!page) {
      log("detour %p: no memory within 2 GB, not hooked", target);
      return false;
    }

    // page+0: relay to the hook; page+16: trampoline = original first instructions + jump back
    writeAbsJump(page, hook);
    uint8_t* tramp = page + 16;
    std::memcpy(tramp, code, len);
    writeAbsJump(tramp + len, code + len);
    ::FlushInstructionCache(::GetCurrentProcess(), page, 64);

    DWORD old = 0;

    if (!::VirtualProtect(code, len, PAGE_EXECUTE_READWRITE, &old))
      return false;

    int32_t rel = int32_t(page - (code + 5));
    code[0] = 0xE9;
    std::memcpy(code + 1, &rel, 4);

    for (size_t i = 5; i < len; i++)
      code[i] = 0x90;

    ::VirtualProtect(code, len, old, &old);
    ::FlushInstructionCache(::GetCurrentProcess(), code, len);

    *trampoline = tramp;
    return true;
  }


  void hookMaker(HookedClass& cls, uint32_t slot, const uint8_t (&start)[5], void* hook, void** original) {
    auto code = static_cast<uint8_t*>(cls.original[slot]);

    if (code[0] == 0x48 && code[1] == 0x81 && code[2] == 0xC1 && code[7] == 0xE9
     && detourFunction(code + 12 + field<int32_t>(code, 8), start, sizeof(start), hook, original))
      return;

    log("%s vf%u: hooked in the vtable only, direct calls are not seen", cls.label ? cls.label : "", slot);
    *original = code;
    patchSlot(cls, slot, hook);
  }

}
