#include "draws.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "log.h"
#include "bindings.h"
#include "shaders.h"

namespace nier {

  namespace {

    constexpr uint32_t FirstSlot = 45u;
    constexpr uint32_t SlotCount = 6u;
    constexpr uint32_t PrimTypes = 6u;   // Hw primitive types 0..5 (5 = patch list, count from context +0x15C)

    // vf45 / vf46 (ctx, desc), vf47 / vf48 (ctx, desc, instances), vf49 / vf50 (ctx, desc, args buffer, offset):
    // every slot gets all four register arguments forwarded (a hook that drops r8 / r9 breaks the indirect draws)
    using DrawFn = int(__fastcall*)(void* self, const int* desc, uint64_t a3, uint64_t a4);

    DrawFn                 g_original[SlotCount];
    std::atomic<uint64_t>  g_calls[SlotCount];
    std::atomic<uint64_t>  g_byType[PrimTypes];
    std::atomic<uint64_t>  g_prims;
    std::atomic<uint64_t>  g_total;
    std::atomic<uint64_t>  g_leftOut;

    void note(uint32_t slot, const int* desc) {
      g_calls[slot].fetch_add(1, std::memory_order_relaxed);
      g_total.fetch_add(1, std::memory_order_relaxed);

      // Only Draw / DrawIndexed have a known descriptor layout so far
      if (slot <= 1u && desc && uint32_t(desc[0]) < PrimTypes) {
        g_byType[desc[0]].fetch_add(1, std::memory_order_relaxed);
        g_prims.fetch_add(uint32_t(slot == 0u ? desc[2] : desc[4]), std::memory_order_relaxed);
      }
    }

    // The context's state cache (ctx+0xA0) holds the VS / PS impl at +0 / +8 and the input layout impl at +0xA0;
    // Hw_ApplyState sends exactly these to D3D11 inside the draw, so they are the shaders of this draw
    const void* cached(const void* ctx, size_t offset) {
      const void* p;
      std::memcpy(&p, static_cast<const uint8_t*>(ctx) + offset, sizeof(p));
      return p;
    }

    template<uint32_t Slot>
    int __fastcall drawHook(void* self, const int* desc, uint64_t a3, uint64_t a4) {
      note(Slot, desc);

      if (self) {
        uint32_t type = desc && uint32_t(desc[0]) < PrimTypes ? uint32_t(desc[0]) : 3u;
        uint64_t pso = notePipeline(cached(self, 0xA0), cached(self, 0xA8), cached(self, 0x140), self, type);
        bindCensusDraw(self, pso, Slot, desc, a3, a4);

        // The state the game set stays in its cache; its next draw sends it to D3D11
        if (bindGameDrawsOff()) {
          g_leftOut.fetch_add(1, std::memory_order_relaxed);
          return 1;
        }
      }

      return g_original[Slot](self, desc, a3, a4);
    }

    void* const g_hooks[SlotCount] = {
      reinterpret_cast<void*>(&drawHook<0>), reinterpret_cast<void*>(&drawHook<1>),
      reinterpret_cast<void*>(&drawHook<2>), reinterpret_cast<void*>(&drawHook<3>),
      reinterpret_cast<void*>(&drawHook<4>), reinterpret_cast<void*>(&drawHook<5>),
    };

  }


  uint64_t drawTotal() {
    return g_total.load(std::memory_order_relaxed);
  }


  void hookDraws(HookedClass& context) {
    if (!context.original || context.vtable.count < FirstSlot + SlotCount)
      return;

    DWORD old = 0;
    void** slots = context.vtable.slots + FirstSlot;

    if (!::VirtualProtect(slots, SlotCount * sizeof(void*), PAGE_READWRITE, &old))
      return;

    for (uint32_t i = 0; i < SlotCount; i++) {
      g_original[i] = reinterpret_cast<DrawFn>(context.original[FirstSlot + i]);
      slots[i] = g_hooks[i];
    }

    ::VirtualProtect(slots, SlotCount * sizeof(void*), old, &old);
    log("typed hooks: Context vf45-vf50 (draws)");
  }


  void reportDraws(uint32_t seconds) {
    static const char* names[SlotCount] = { "Draw", "DrawIndexed", "Inst", "IdxInst", "Indirect", "IdxIndirect" };
    static const char* types[PrimTypes] = { "t0", "t1", "t2", "t3", "t4", "patch" };

    char line[512];
    int len = snprintf(line, sizeof(line), "%3us draws", seconds);

    for (uint32_t i = 0; i < SlotCount; i++)
      len += snprintf(line + len, sizeof(line) - len, " %s:%llu", names[i],
        static_cast<unsigned long long>(g_calls[i].exchange(0)));

    len += snprintf(line + len, sizeof(line) - len, " | types");

    for (uint32_t t = 0; t < PrimTypes; t++)
      len += snprintf(line + len, sizeof(line) - len, " %s:%llu", types[t],
        static_cast<unsigned long long>(g_byType[t].exchange(0)));

    snprintf(line + len, sizeof(line) - len, " | primitives %llu | not drawn by the game %llu",
      static_cast<unsigned long long>(g_prims.exchange(0)), static_cast<unsigned long long>(g_leftOut.exchange(0)));
    log("%s", line);
  }

}
