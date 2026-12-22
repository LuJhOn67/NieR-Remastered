#include "buffers.h"

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstring>

#include "detour.h"
#include "bindings.h"
#include "dx12.h"
#include "dynamic.h"
#include "log.h"

namespace nier {

  namespace {

    constexpr uint32_t VertexSlot = 17u;
    constexpr uint32_t IndexSlot = 20u;
    constexpr uint32_t ViewVbSlot = 16u, ViewIbSlot = 19u, StructuredSlot = 28u;   // buffers that can carry an SRV / UAV

    using CreateVbFn = int(__fastcall*)(void* device, uint8_t* hw, const void* data, const void* layout, uint32_t stream, int count);
    using CreateIbFn = int(__fastcall*)(void* device, uint8_t* hw, const void* data, int indexSize, int count);
    using ReleaseFn = void*(__fastcall*)(void* impl);
    using CreateDescFn = int(__fastcall*)(void* device, uint8_t* hw, const void* desc, void* r9);   // vf16 / vf19: desc+0 = data; r9 forwarded as is
    using CreateStructuredFn = int(__fastcall*)(void* device, uint8_t* hw, const void* data, void* heap, const int* desc);

    // First instructions of the impl release function in both builds: push rbx ; sub rsp, 0x30
    constexpr uint8_t ReleaseStart[] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x30 };

    CreateVbFn             g_createVb = nullptr;
    CreateIbFn             g_createIb = nullptr;
    ReleaseFn              g_release = nullptr;
    CreateDescFn           g_createViewVb = nullptr;
    CreateDescFn           g_createViewIb = nullptr;
    CreateStructuredFn     g_createStructured = nullptr;
    std::atomic<uint64_t>  g_vbCount, g_vbBytes, g_ibCount, g_ibBytes, g_released, g_madeCount, g_madeBytes;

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

    // impl+0 = ID3D11Buffer*, impl+viewAt = its SRV. Only IMMUTABLE ones: their data never changes after creation;
    // DEFAULT ones are written on the GPU (UAV) and the census makes their DX12 copies.
    // The light lists are structured ones made anew every frame (3, ~4 KB): on the copy thread they came too late in some
    // frames, and every draw of the scene was skipped
    // shortcut: one committed resource per buffer (~180/s in gameplay for vf28's per-frame buffers), move them to the
    // dynamic ring in stage 4
    void mirrorMade(const uint8_t* hw, size_t implAt, const void* before, size_t viewAt, const void* data) {
      void* impl = hw ? field<void*>(hw, implAt) : nullptr;

      if (!impl || impl == before || !data)       // the game returns 1 even when D3D11 failed: a new impl tells success
        return;

      auto buffer = field<ID3D11Buffer*>(static_cast<const uint8_t*>(impl), 0);

      if (!buffer)
        return;

      D3D11_BUFFER_DESC bd;
      buffer->GetDesc(&bd);

      if (bd.Usage != D3D11_USAGE_IMMUTABLE)
        return;

      g_madeCount.fetch_add(1, std::memory_order_relaxed);
      g_madeBytes.fetch_add(bd.ByteWidth, std::memory_order_relaxed);
      ((bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) && bd.ByteWidth <= 65536u ? dx12MirrorBufferNow : dx12MirrorBuffer)
        (buffer, data, bd.ByteWidth);
      bindRegisterBuffer(buffer, field<void*>(static_cast<const uint8_t*>(impl), viewAt));
    }

    // vf16 / vf19 / vf28 impls (from the 2021 decompile): VB hw+0x20, IB hw+0x18, structured hw+0x38;
    // SRV at impl+0x10 (VB / IB) / impl+8 (structured)
    int __fastcall createViewVbHook(void* device, uint8_t* hw, const void* desc, void* r9) {
      void* before = hw ? field<void*>(hw, 0x20) : nullptr;
      int result = g_createViewVb(device, hw, desc, r9);
      mirrorMade(hw, 0x20, before, 0x10, desc ? field<const void*>(static_cast<const uint8_t*>(desc), 0) : nullptr);
      return result;
    }

    int __fastcall createViewIbHook(void* device, uint8_t* hw, const void* desc, void* r9) {
      void* before = hw ? field<void*>(hw, 0x18) : nullptr;
      int result = g_createViewIb(device, hw, desc, r9);
      mirrorMade(hw, 0x18, before, 0x10, desc ? field<const void*>(static_cast<const uint8_t*>(desc), 0) : nullptr);
      return result;
    }

    int __fastcall createStructuredHook(void* device, uint8_t* hw, const void* data, void* heap, const int* desc) {
      void* before = hw ? field<void*>(hw, 0x38) : nullptr;
      int result = g_createStructured(device, hw, data, heap, desc);
      mirrorMade(hw, 0x38, before, 0x8, data);
      return result;
    }

    void* __fastcall releaseHook(void* impl) {
      g_released.fetch_add(1, std::memory_order_relaxed);
      dx12ReleaseBuffer(impl);
      bindUnregisterKey(impl);
      forgetImpl(impl);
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

    if (device.vtable.count > StructuredSlot) {
      g_createViewVb = reinterpret_cast<CreateDescFn>(device.original[ViewVbSlot]);
      g_createViewIb = reinterpret_cast<CreateDescFn>(device.original[ViewIbSlot]);
      g_createStructured = reinterpret_cast<CreateStructuredFn>(device.original[StructuredSlot]);
      patchSlot(device, ViewVbSlot, reinterpret_cast<void*>(&createViewVbHook));
      patchSlot(device, ViewIbSlot, reinterpret_cast<void*>(&createViewIbHook));
      patchSlot(device, StructuredSlot, reinterpret_cast<void*>(&createStructuredHook));
      log("typed hooks: Device vf16 / vf19 / vf28 (immutable buffers with views)");
    }
  }


  void reportBuffers(uint32_t seconds) {
    uint64_t vb = g_vbCount.exchange(0), ib = g_ibCount.exchange(0), released = g_released.exchange(0);

    uint64_t made = g_madeCount.exchange(0);

    if (!vb && !ib && !released && !made)
      return;

    log("%3us static buffers: %llu vertex (%.1f MB), %llu index (%.1f MB), %llu with views (%.1f MB), %llu released",
      seconds, static_cast<unsigned long long>(vb), double(g_vbBytes.exchange(0)) / 1048576.0,
      static_cast<unsigned long long>(ib), double(g_ibBytes.exchange(0)) / 1048576.0,
      static_cast<unsigned long long>(made), double(g_madeBytes.exchange(0)) / 1048576.0,
      static_cast<unsigned long long>(released));
  }

}
