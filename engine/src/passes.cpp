#include "passes.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <mutex>
#include <vector>

#include "bindings.h"
#include "dynamic.h"
#include "draws.h"
#include "log.h"

namespace nier {

  namespace {

    constexpr uint32_t Slot = 2u;
    constexpr uint32_t ClearSlot = 11u;   // Clear(ctx, {ARGB, depth, stencil, flags}) on the bound targets
    constexpr uint32_t TargetsSlot = 16u; // SetTargets(ctx, targets, screen): resolves the multisampled ones it takes off
    constexpr uint32_t CopySlot = 18u;    // CopyTarget(ctx, dst target, bound target index, {x, y, w, h}, ?)
    constexpr uint32_t FrameSlot = 3u;   // Device vf3 runs once per frame

    using SetTargetFn = int(__fastcall*)(void* context, const uint8_t* target, void* depth);

    struct Pass {
      const void* target;
      uint32_t    width, height;
      bool        depth;
      uint64_t    firstDraw;
    };

    using ClearFn = int(__fastcall*)(void* context, const uint32_t* desc);
    using CopyFn = int(__fastcall*)(void* context, void* dst, int index, const int* rect, uint8_t flag);
    CopyFn                 g_copyOriginal = nullptr;
    using TargetsFn = uint64_t(__fastcall*)(void* context, void* targets, void* screen);
    TargetsFn              g_targetsOriginal = nullptr;

    SetTargetFn            g_original = nullptr;
    ClearFn                g_clearOriginal = nullptr;
    const HookedClass*     g_device = nullptr;
    std::mutex             g_lock;
    std::vector<Pass>      g_frame;
    uint64_t               g_frameId = 0;
    std::atomic<bool>      g_capture = false;
    std::atomic<uint64_t>  g_targetChanges;
    std::atomic<uint64_t>  g_clearsLeft, g_copiesLeft;   // not done by the game: its drawing is off

    uint64_t frameId() {
      return *reinterpret_cast<volatile uint64_t*>(&g_device->counts[FrameSlot]);
    }

    void writeFrame(uint64_t endDraw) {
      log("frame %llu: %zu passes, %llu draws", static_cast<unsigned long long>(g_frameId), g_frame.size(),
        static_cast<unsigned long long>(g_frame.empty() ? 0 : endDraw - g_frame.front().firstDraw));

      for (size_t i = 0; i < g_frame.size(); i++) {
        const Pass& p = g_frame[i];
        uint64_t next = i + 1 < g_frame.size() ? g_frame[i + 1].firstDraw : endDraw;

        log("  pass %2zu: target %p %ux%u%s, %llu draws", i, p.target, p.width, p.height,
          p.depth ? " +depth" : "", static_cast<unsigned long long>(next - p.firstDraw));
      }
    }

    int __fastcall setTargetHook(void* context, const uint8_t* target, void* depth) {
      g_targetChanges.fetch_add(1, std::memory_order_relaxed);

      if (target) {
        std::lock_guard lock(g_lock);
        uint64_t id = frameId();
        uint64_t draw = drawTotal();

        if (id != g_frameId) {
          // The previous frame is complete: write it if a capture was asked for
          if (!g_frame.empty() && g_capture.exchange(false))
            writeFrame(draw);

          g_frame.clear();
          g_frameId = id;
        }

        if (g_frame.size() < 512u) {
          g_frame.push_back({ target, *reinterpret_cast<const uint32_t*>(target + 0xC),
            *reinterpret_cast<const uint32_t*>(target + 0x10), depth != nullptr, draw });
        }
      }

      return g_original(context, target, depth);
    }

    int __fastcall copyHook(void* context, void* dst, int index, const int* rect, uint8_t flag) {
      const bool ours = bindCensusCopy(context, dst, index, rect);
      // Between different formats the game draws the copy: it binds dst, draws, then binds the old targets again.
      g_targetChanges.fetch_add(1, std::memory_order_relaxed);
      keepContextHooks();   // a copy out of a multisampled target is a resolve
      int result = 1;

      // Our picture has this copy and the game's targets hold nothing to copy. Conversions and resolves still run:
      // ours are recorded from the draw and the resolve they make
      if (ours && bindGameDrawsOff())
        g_copiesLeft.fetch_add(1, std::memory_order_relaxed);
      else
        result = g_copyOriginal(context, dst, index, rect, flag);

      g_targetChanges.fetch_add(1, std::memory_order_relaxed);
      return result;
    }

    uint64_t __fastcall targetsHook(void* context, void* targets, void* screen) {
      keepContextHooks();
      return g_targetsOriginal(context, targets, screen);
    }

    int __fastcall clearHook(void* context, const uint32_t* desc) {
      // Ours before the game's: a compared target is copied with what was drawn on it.
      // Depth / stencil are still cleared: the game's compute work runs on D3D11, and those clears cost next to nothing
      if (bindCensusClear(context, desc) && bindGameDrawsOff() && !(desc[3] & 6u)) {
        g_clearsLeft.fetch_add(1, std::memory_order_relaxed);
        return 1;
      }

      return g_clearOriginal(context, desc);
    }

  }


  void hookPasses(HookedClass& context, const HookedClass& device) {
    if (!context.original || context.vtable.count <= CopySlot || !device.counts)
      return;

    DWORD old = 0;
    void** slot = context.vtable.slots + Slot;

    if (!::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
      return;

    g_device = &device;
    g_original = reinterpret_cast<SetTargetFn>(context.original[Slot]);
    *slot = reinterpret_cast<void*>(&setTargetHook);
    ::VirtualProtect(slot, sizeof(void*), old, &old);

    void** clear = context.vtable.slots + ClearSlot;

    if (::VirtualProtect(clear, sizeof(void*), PAGE_READWRITE, &old)) {
      g_clearOriginal = reinterpret_cast<ClearFn>(context.original[ClearSlot]);
      *clear = reinterpret_cast<void*>(&clearHook);
      ::VirtualProtect(clear, sizeof(void*), old, &old);
    }

    void** copy = context.vtable.slots + CopySlot;

    if (::VirtualProtect(copy, sizeof(void*), PAGE_READWRITE, &old)) {
      g_copyOriginal = reinterpret_cast<CopyFn>(context.original[CopySlot]);
      *copy = reinterpret_cast<void*>(&copyHook);
      ::VirtualProtect(copy, sizeof(void*), old, &old);
    }

    void** targets = context.vtable.slots + TargetsSlot;

    if (::VirtualProtect(targets, sizeof(void*), PAGE_READWRITE, &old)) {
      g_targetsOriginal = reinterpret_cast<TargetsFn>(*targets);   // the counting thunk, not the game's function: fixedstate.cpp watches the count
      *targets = reinterpret_cast<void*>(&targetsHook);
      ::VirtualProtect(targets, sizeof(void*), old, &old);
    }

    log("typed hooks: Context vf2 (render target), vf11 (clear), vf16 (render targets), vf18 (target copy)");
  }


  uint64_t renderTargetChanges() {
    return g_targetChanges.load(std::memory_order_relaxed);
  }


  void reportPasses(uint32_t seconds) {
    static uint64_t last = 0;
    uint64_t now = renderTargetChanges();
    log("%3us render target changes %llu (+2 per target copy) | not cleared / not copied by the game %llu / %llu",
      seconds, static_cast<unsigned long long>(now - last), static_cast<unsigned long long>(g_clearsLeft.exchange(0)),
      static_cast<unsigned long long>(g_copiesLeft.exchange(0)));
    last = now;

    if (seconds % 30u == 0u)
      g_capture = true;
  }

}
