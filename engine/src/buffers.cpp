#include "buffers.h"

#include <windows.h>

#include <atomic>
#include <cstring>

#include "detour.h"
#include "bindings.h"
#include "dx12.h"
#include "log.h"

namespace nier {

  namespace {

    constexpr uint32_t VertexSlot = 17u;
    constexpr uint32_t IndexSlot = 20u;

    using CreateVbFn = int(__fastcall*)(void* device, uint8_t* hw, const void* data, const void* layout, uint32_t stream, int count);
    using CreateIbFn = int(__fastcall*)(void* device, uint8_t* hw, const void* data, int indexSize, int count);
    using ReleaseFn = void*(__fastcall*)(void* impl);

    // First instructions of the impl release function in both builds: push rbx ; sub rsp, 0x30
    constexpr uint8_t ReleaseStart[] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x30 };

    CreateVbFn             g_createVb = nullptr;
    CreateIbFn             g_createIb = nullptr;
    ReleaseFn              g_release = nullptr;
    std::atomic<uint64_t>  g_vbCount, g_vbBytes, g_ibCount, g_ibBytes, g_released;

    template<typename T> T field(const uint8_t* obj, size_t offset) {
      T v;
      std::memcpy(&v, obj + offset, sizeof(T));
      return v;
    }

    int __fastcall createVbHook(void* device, uint8_t* hw, const void* data, const void* layout, uint32_t stream, int count) {
      // The game returns 1 even when the D3D11 call failed; a new impl pointer tells success
      void* before = hw ? field<void*>(hw, 0x20) : nullptr;
      int result = g_createVb(device, hw, data, layout, stream, count);

      if (hw && data) {
        void* impl = field<void*>(hw, 0x20);
        uint64_t bytes = uint64_t(field<uint32_t>(hw, 0x14)) * field<uint32_t>(hw, 0x18);

        if (impl && impl != before && field<int>(hw, 0x10) == 1 && bytes && bytes < (1ull << 31)) {
          g_vbCount.fetch_add(1, std::memory_order_relaxed);
          g_vbBytes.fetch_add(bytes, std::memory_order_relaxed);
          dx12MirrorBuffer(impl, data, uint32_t(bytes));
          bindRegister(field<void*>(static_cast<const uint8_t*>(impl), 0), impl, BindKind::StaticBuffer);
        }
      }

      return result;
    }

    int __fastcall createIbHook(void* device, uint8_t* hw, const void* data, int indexSize, int count) {
      int result = g_createIb(device, hw, data, indexSize, count);

      if (result && hw && data) {
        void* impl = field<void*>(hw, 0x18);
        uint64_t bytes = uint64_t(field<uint32_t>(hw, 0xC)) * field<uint32_t>(hw, 0x10);

        if (impl && bytes && bytes < (1ull << 31)) {
          g_ibCount.fetch_add(1, std::memory_order_relaxed);
          g_ibBytes.fetch_add(bytes, std::memory_order_relaxed);
          dx12MirrorBuffer(impl, data, uint32_t(bytes));
          bindRegister(field<void*>(static_cast<const uint8_t*>(impl), 0), impl, BindKind::StaticBuffer);
        }
      }

      return result;
    }

    void* __fastcall releaseHook(void* impl) {
      g_released.fetch_add(1, std::memory_order_relaxed);
      dx12ReleaseBuffer(impl);
      bindUnregisterKey(impl);
      return g_release(impl);
    }

    // Hw::cVertexBufferImpl vtable slot 0 (vector deleting destructor) -> lea r9, [element destructor]
    // -> element destructor: mov rcx, [rcx+0x20] ; test rcx, rcx ; je +5 ; call release
    void* findReleaseFunction() {
      VTable vb = game().findVTable(".?AVcVertexBufferImpl@Hw@@");

      if (!vb.slots || !vb.count)
        return nullptr;

      auto vectorDtor = static_cast<const uint8_t*>(vb.slots[0]);
      const uint8_t* element = nullptr;

      for (size_t i = 0; i < 0x60 && !element; i++) {
        if (vectorDtor[i] == 0x4C && vectorDtor[i + 1] == 0x8D && vectorDtor[i + 2] == 0x0D)
          element = vectorDtor + i + 7 + field<int32_t>(vectorDtor, i + 3);
      }

      if (!element)
        return nullptr;

      static const uint8_t call[] = { 0x48, 0x8B, 0x49, 0x20, 0x48, 0x85, 0xC9, 0x74, 0x05, 0xE8 };

      for (size_t i = 0; i < 0x40; i++) {
        if (!std::memcmp(element + i, call, sizeof(call))) {
          const uint8_t* next = element + i + sizeof(call) + 4;
          return const_cast<uint8_t*>(next + field<int32_t>(element, i + sizeof(call)));
        }
      }

      return nullptr;
    }

    bool patchSlot(HookedClass& cls, uint32_t slot, void* hook) {
      DWORD old = 0;
      void** p = cls.vtable.slots + slot;

      if (!::VirtualProtect(p, sizeof(void*), PAGE_READWRITE, &old))
        return false;

      *p = hook;
      ::VirtualProtect(p, sizeof(void*), old, &old);
      return true;
    }

  }


  void hookBuffers(HookedClass& device) {
    if (!device.original || device.vtable.count <= IndexSlot)
      return;

    // Release first: without it the copies could not be freed, so buffers are not mirrored at all
    void* release = findReleaseFunction();

    if (!release || !detourFunction(release, ReleaseStart, sizeof(ReleaseStart), reinterpret_cast<void*>(&releaseHook),
          reinterpret_cast<void**>(&g_release))) {
      log("buffer release function not found / not hooked: buffers are not mirrored");
      return;
    }

    g_createVb = reinterpret_cast<CreateVbFn>(device.original[VertexSlot]);
    g_createIb = reinterpret_cast<CreateIbFn>(device.original[IndexSlot]);
    patchSlot(device, VertexSlot, reinterpret_cast<void*>(&createVbHook));
    patchSlot(device, IndexSlot, reinterpret_cast<void*>(&createIbHook));
    log("typed hooks: Device vf17 / vf20 (static vertex / index buffers), buffer release %p", release);
  }


  void reportBuffers(uint32_t seconds) {
    uint64_t vb = g_vbCount.exchange(0), ib = g_ibCount.exchange(0), released = g_released.exchange(0);

    if (!vb && !ib && !released)
      return;

    log("%3us static buffers: %llu vertex (%.1f MB), %llu index (%.1f MB), %llu released", seconds,
      static_cast<unsigned long long>(vb), double(g_vbBytes.exchange(0)) / 1048576.0,
      static_cast<unsigned long long>(ib), double(g_ibBytes.exchange(0)) / 1048576.0,
      static_cast<unsigned long long>(released));
  }

}
