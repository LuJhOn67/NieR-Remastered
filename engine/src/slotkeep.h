#pragma once

#include <windows.h>
#include <cstdint>

namespace nier {

  // A hook in a vtable slot of an object of Windows' own D3D11. The runtime puts its function back into such a slot
  // (at each Flush, at the first clear or draw after it, and UpdateSubresource on every call), so ours has to go in again: keep() after the original and
  // wherever a Flush may have been. DXVK's table never changes. Only d3d11.dll's own functions are taken over: another
  // tool's hook there would call ours back, forever
  struct KeptSlot {
    void**         slot = nullptr;
    void*          hook = nullptr;
    void*          original = nullptr;
    const uint8_t* module = nullptr;
    size_t         size = 0;

    bool install(void** at, void* mine) {
      DWORD old = 0;

      if (!::VirtualProtect(at, sizeof(void*), PAGE_READWRITE, &old))
        return false;

      // Not the module of *at: that may already be another tool's hook
      if (HMODULE m = ::GetModuleHandleW(L"d3d11.dll")) {
        module = reinterpret_cast<const uint8_t*>(m);
        auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
        size = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew)->OptionalHeader.SizeOfImage;
      }

      original = *at;
      hook = mine;
      slot = at;
      *at = mine;
      ::VirtualProtect(at, sizeof(void*), old, &old);
      return true;
    }

    void keep() {
      if (!slot)
        return;

      void* now = *slot;

      if (now == hook || size_t(static_cast<const uint8_t*>(now) - module) >= size)
        return;

      original = now;
      *slot = hook;   // writable: the runtime has just written it
    }
  };

}
