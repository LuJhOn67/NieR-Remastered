#include "textures.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include "detour.h"
#include "bindings.h"
#include "dx12.h"
#include "log.h"

namespace nier {

  namespace {

    constexpr uint32_t Slot = 15u;

    using CreateFn = int(__fastcall*)(void* device, void* texture, const uint64_t* desc);

    // Hw::cTextureImpl destructor (primary vtable slot 0): void* (this, flags); bit 0 of flags = delete
    using DestroyFn = void*(__fastcall*)(void* self, uint32_t flags);

    // Its first instruction in the 2021 and the 2026 build: mov [rsp+8], rbx
    constexpr uint8_t DestructorStart[] = { 0x48, 0x89, 0x5C, 0x24, 0x08 };

    CreateFn               g_original = nullptr;
    DestroyFn              g_destroy = nullptr;
    const void*            g_textureVtable = nullptr;
    std::atomic<uint64_t>  g_created, g_failed, g_bytes, g_texels, g_destroyed, g_otherClass;
    std::atomic<uint32_t>  g_detailed;

    // "DXT1" / "DXT5" / DX10 DXGI number, from the DDS header the game passes in
    const char* ddsFormat(const uint8_t* dds, char* buf, size_t len) {
      if (!std::memcmp(dds + 84, "DX10", 4)) {
        uint32_t dxgi;
        std::memcpy(&dxgi, dds + 128, 4);
        snprintf(buf, len, "dxgi%u", dxgi);
      } else if (dds[84]) {
        snprintf(buf, len, "%.4s", reinterpret_cast<const char*>(dds + 84));
      } else {
        snprintf(buf, len, "rgb%u", dds[88]);   // uncompressed: bit count at +88
      }
      return buf;
    }

    int __fastcall createHook(void* device, void* texture, const uint64_t* desc) {
      int ok = g_original(device, texture, desc);

      auto dds = desc ? reinterpret_cast<const uint8_t*>(desc[1]) : nullptr;
      uint32_t size = desc ? uint32_t(desc[2]) : 0u;

      if (!ok) {
        g_failed.fetch_add(1, std::memory_order_relaxed);
        return ok;
      }

      g_created.fetch_add(1, std::memory_order_relaxed);
      g_bytes.fetch_add(size, std::memory_order_relaxed);

      // The mirror is keyed by this object and freed by the cTextureImpl destructor: check it is one
      if (g_textureVtable && *static_cast<void* const*>(texture) != g_textureVtable
       && g_otherClass.fetch_add(1, std::memory_order_relaxed) == 0)
        log("texture object %p is not a Hw::cTextureImpl (vtable %p)", texture, *static_cast<void* const*>(texture));

      if (dds && size >= 128u && !std::memcmp(dds, "DDS ", 4)) {
        // Stage 2: the same texture on our DX12 device (copied on a worker thread)
        dx12MirrorTexture(texture, dds, size, *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(desc) + 0x24) != 0);

        // Its views (impl at +0x68: +8 SRV of all mips, +0x18 one SRV per mip) stand for this texture at draw time
        if (auto impl = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(texture) + 0x68)) {
          bindRegister(*reinterpret_cast<void* const*>(impl + 8), texture, BindKind::Texture);

          for (uint32_t m = 0; m < 16u; m++)
            bindRegister(*reinterpret_cast<void* const*>(impl + 0x18 + 8u * m), texture, BindKind::Texture);
        }

        uint32_t height, width, mips;
        std::memcpy(&height, dds + 12, 4);
        std::memcpy(&width, dds + 16, 4);
        std::memcpy(&mips, dds + 28, 4);
        g_texels.fetch_add(uint64_t(width) * height, std::memory_order_relaxed);

        // The first textures in full, then every 500th
        uint32_t n = g_detailed.fetch_add(1, std::memory_order_relaxed);

        if (n < 40u || !(n % 500u)) {
          char fmt[16];
          int srgb = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(desc) + 0x24);
          log("texture #%u: %ux%u %s mips %u srgb %d (%u bytes) -> Hw object %p", n, width, height,
            ddsFormat(dds, fmt, sizeof(fmt)), mips, srgb, size, texture);
        }
      }

      return ok;
    }

    void* __fastcall destroyHook(void* self, uint32_t flags) {
      g_destroyed.fetch_add(1, std::memory_order_relaxed);
      dx12ReleaseTexture(self);
      bindUnregisterKey(self);
      return g_destroy(self, flags);
    }

  }


  void hookTextures(HookedClass& device) {
    if (!device.original || device.vtable.count <= Slot)
      return;

    DWORD old = 0;
    void** slot = device.vtable.slots + Slot;

    if (!::VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
      return;

    g_original = reinterpret_cast<CreateFn>(device.original[Slot]);
    *slot = reinterpret_cast<void*>(&createHook);
    ::VirtualProtect(slot, sizeof(void*), old, &old);
    log("typed hooks: Device vf15 (texture from DDS)");

    // Texture release: inline hook on the Hw::cTextureImpl destructor (reached through both of its vtables)
    VTable impl = game().findVTable(".?AVcTextureImpl@Hw@@");

    if (!impl.slots || !impl.count) {
      log("Hw::cTextureImpl vtable NOT FOUND, texture release not tracked");
      return;
    }

    g_textureVtable = impl.slots;
    void* destructor = impl.slots[0];

    if (detourFunction(destructor, DestructorStart, sizeof(DestructorStart), reinterpret_cast<void*>(&destroyHook),
          reinterpret_cast<void**>(&g_destroy)))
      log("typed hooks: Hw::cTextureImpl destructor %p (texture release)", destructor);
  }


  void reportTextures(uint32_t seconds) {
    uint64_t created = g_created.exchange(0), failed = g_failed.exchange(0), destroyed = g_destroyed.exchange(0);

    if (!created && !failed && !destroyed)
      return;

    log("%3us textures created %llu (failed %llu), destroyed %llu, %.1f MB of DDS, %.1f Mtexels", seconds,
      static_cast<unsigned long long>(created), static_cast<unsigned long long>(failed),
      static_cast<unsigned long long>(destroyed), double(g_bytes.exchange(0)) / 1048576.0,
      double(g_texels.exchange(0)) / 1.0e6);
  }

}
