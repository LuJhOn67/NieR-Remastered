#include "dynamic.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "bindings.h"
#include "dx12.h"
#include "log.h"
#include "watch.h"
#include "writewatch.h"

namespace nier {

  namespace {

    // Every hooked slot takes at most four arguments, all in registers: forward all four
    using Fn = int(__fastcall*)(void*, uint64_t, uint64_t, uint64_t);

    constexpr uint32_t FrameSlot = 3u;     // Device vf3 runs once per frame

    enum Slot : uint32_t {
      DevDynVb, DevDynIb, DevImmCb, DevDynCb,
      CtxMapTex, CtxUnmapTex, CtxMapVb, CtxUnmapVb, CtxMapIb, CtxUnmapIb, CtxUpdateCb, CtxStructured,
      SlotCount
    };

    Fn               g_original[SlotCount];
    const uint64_t*  g_frameCounter = nullptr;
    std::atomic<uint64_t> g_lastFrame;

    std::mutex                               g_lock;
    std::unordered_map<const void*, uint32_t> g_sizes;     // dynamic VB / IB / CB impl -> size in bytes
    std::unordered_map<const void*, const void*> g_owner;  // impl -> the D3D11 buffer registered with it

    std::atomic<uint64_t> g_vbCreated, g_vbCreatedBytes, g_ibCreated, g_ibCreatedBytes, g_cbDynCreated, g_cbImmCreated;
    std::atomic<uint64_t> g_texMaps, g_vbMaps, g_vbMapBytes, g_ibMaps, g_ibMapBytes, g_vbWritten, g_ibWritten;

    // Dynamic VB / IB maps hand the game our own write-watched memory instead of DXVK's mapping (possibly
    // write-combined, slow to read back). At unmap only the pages it wrote go to DXVK's memory and to the DX12 ring.
    struct Staging {
      uint8_t* memory = nullptr;        // VirtualAlloc MEM_WRITE_WATCH, ByteWidth of the D3D11 buffer
      uint32_t size = 0;
      const ID3D11Buffer* buffer = nullptr;   // the buffer it was made for (a reused impl gets a new block)
      uint8_t* mapped = nullptr;        // DXVK's pointer while the game has the buffer mapped
    };

    std::unordered_map<const void*, Staging> g_staging;   // impl -> staging, guarded by g_lock

    void dropStaging(const void* impl) {   // g_lock held
      auto it = g_staging.find(impl);

      if (it == g_staging.end())
        return;

      ::VirtualFree(it->second.memory, 0, MEM_RELEASE);
      g_staging.erase(it);
    }
    std::atomic<uint64_t> g_cbUpdates, g_cbBytes, g_structUploads, g_structBytes, g_structBusy;

    void noteFrame() {
      uint64_t frame = *reinterpret_cast<const volatile uint64_t*>(g_frameCounter);

      if (g_lastFrame.exchange(frame, std::memory_order_relaxed) != frame)
        dx12FrameEnd();
    }

    constexpr GUID ImplWatchId = { 0x2e7f9a41, 0x0c3b, 0x4d58, { 0xa1, 0x6e, 0x93, 0x2f, 0x5b, 0x07, 0xc4, 0x8d } };

    // The D3D11 buffer (impl+0) is what the context state cache holds. When it is destroyed, its DX12 copy,
    // ring version, binding and size go too (constant buffers have no release hook of their own).
    void registerImpl(void* impl, BindKind kind) {
      if (!impl)
        return;

      auto buffer = *static_cast<ID3D11Buffer* const*>(impl);
      bindRegister(buffer, impl, kind);
      {
        std::lock_guard lock(g_lock);
        g_owner[impl] = buffer;
      }

      // DXVK destroys the buffer a few frames after the game freed the impl, which may be reused by then:
      // act only if the impl still belongs to this buffer
      watchRelease(buffer, ImplWatchId, [impl, buffer] {
        {
          std::lock_guard lock(g_lock);
          auto it = g_owner.find(impl);

          if (it == g_owner.end() || it->second != buffer)
            return;

          g_owner.erase(it);
          g_sizes.erase(impl);
          dropStaging(impl);
        }

        dx12ReleaseBuffer(impl);
        bindUnregisterKey(impl);
      });
    }

    void keepSize(const void* impl, uint32_t size) {
      std::lock_guard lock(g_lock);
      g_sizes[impl] = size;
    }

    uint32_t sizeOf(const void* impl) {
      std::lock_guard lock(g_lock);
      auto it = g_sizes.find(impl);
      return it == g_sizes.end() ? 0u : it->second;
    }

    int __fastcall dynVbHook(void* dev, uint64_t hw, uint64_t size, uint64_t a4) {
      int ok = g_original[DevDynVb](dev, hw, size, a4);

      if (ok && hw) {
        keepSize(field<void*>(hw, 0x20), uint32_t(size));
        registerImpl(field<void*>(hw, 0x20), BindKind::DynamicBuffer);
        g_vbCreated.fetch_add(1, std::memory_order_relaxed);
        g_vbCreatedBytes.fetch_add(uint32_t(size), std::memory_order_relaxed);
      }

      return ok;
    }

    int __fastcall dynIbHook(void* dev, uint64_t hw, uint64_t indexSize, uint64_t count) {
      int ok = g_original[DevDynIb](dev, hw, indexSize, count);

      if (ok && hw) {
        uint32_t size = uint32_t(indexSize) * uint32_t(count);
        keepSize(field<void*>(hw, 0x18), size);
        registerImpl(field<void*>(hw, 0x18), BindKind::DynamicBuffer);
        g_ibCreated.fetch_add(1, std::memory_order_relaxed);
        g_ibCreatedBytes.fetch_add(size, std::memory_order_relaxed);
      }

      return ok;
    }

    int __fastcall immCbHook(void* dev, uint64_t hw, uint64_t data, uint64_t size) {
      int ok = g_original[DevImmCb](dev, hw, data, size);

      if (ok && hw && data && uint32_t(size)) {
        dx12MirrorBuffer(field<void*>(hw, 0x60), reinterpret_cast<const void*>(data), uint32_t(size));
        registerImpl(field<void*>(hw, 0x60), BindKind::ImmutableCB);
        g_cbImmCreated.fetch_add(1, std::memory_order_relaxed);
      }

      return ok;
    }

    int __fastcall dynCbHook(void* dev, uint64_t hw, uint64_t size, uint64_t a4) {
      int ok = g_original[DevDynCb](dev, hw, size, a4);

      if (ok && hw) {
        keepSize(field<void*>(hw, 0x60), (uint32_t(size) + 15u) & ~15u);
        registerImpl(field<void*>(hw, 0x60), BindKind::DynamicCB);
        g_cbDynCreated.fetch_add(1, std::memory_order_relaxed);
      }

      return ok;
    }

    int __fastcall mapTexHook(void* ctx, uint64_t tex, uint64_t a3, uint64_t a4) {
      int ok = g_original[CtxMapTex](ctx, tex, a3, a4);

      if (ok)
        g_texMaps.fetch_add(1, std::memory_order_relaxed);

      return ok;
    }

    int __fastcall unmapTexHook(void* ctx, uint64_t tex, uint64_t a3, uint64_t a4) {
      return g_original[CtxUnmapTex](ctx, tex, a3, a4);
    }

    // vf7 / vf9 only do Map(WRITE_DISCARD) and store pData in *out (2021 0x140255970 / 0x140255A00), so swapping
    // *out is all the game sees
    void redirectMap(const void* impl, uint64_t out) {
      if (!impl || !out)
        return;

      auto buffer = *static_cast<ID3D11Buffer* const*>(impl);
      D3D11_BUFFER_DESC desc;
      buffer->GetDesc(&desc);
      std::lock_guard lock(g_lock);
      auto it = g_staging.find(impl);

      // The game may free an impl and reuse its address for another buffer before DXVK destroys the old one
      if (it != g_staging.end() && (it->second.buffer != buffer || it->second.size != desc.ByteWidth))
        dropStaging(impl);

      Staging& st = g_staging[impl];

      if (!st.memory) {
        st.size = desc.ByteWidth;
        st.buffer = buffer;
        st.memory = static_cast<uint8_t*>(::VirtualAlloc(nullptr, st.size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH,
          PAGE_READWRITE));

        if (!st.memory) {
          g_staging.erase(impl);
          return;
        }
      } else {
        ::ResetWriteWatch(st.memory, st.size);
      }

      auto slot = reinterpret_cast<uint8_t**>(out);
      st.mapped = *slot;
      *slot = st.memory;
    }

    // Before the original unmap: written pages -> DXVK's mapping + DX12 ring. Returns the bytes copied.
    uint64_t flushMap(const void* impl) {
      if (!impl)
        return 0;

      std::lock_guard lock(g_lock);
      auto it = g_staging.find(impl);

      if (it == g_staging.end() || !it->second.mapped)
        return 0;

      Staging& st = it->second;
      thread_local std::vector<ByteRange> ranges;
      writtenRanges(st.memory, st.size, ranges);
      uint64_t copied = 0;

      for (const auto& r : ranges) {
        std::memcpy(st.mapped + r.offset, st.memory + r.offset, r.size);
        copied += r.size;
      }

      noteFrame();
      dx12DynamicWriteRanges(impl, st.memory, st.size, ranges.data(), ranges.size());
      st.mapped = nullptr;
      return copied;
    }

    int __fastcall mapVbHook(void* ctx, uint64_t out, uint64_t vb, uint64_t a4) {
      int ok = g_original[CtxMapVb](ctx, out, vb, a4);

      if (ok && vb) {
        g_vbMaps.fetch_add(1, std::memory_order_relaxed);
        g_vbMapBytes.fetch_add(sizeOf(field<void*>(vb, 0x20)), std::memory_order_relaxed);
        redirectMap(field<void*>(vb, 0x20), out);
      }

      return ok;
    }

    int __fastcall unmapVbHook(void* ctx, uint64_t vb, uint64_t a3, uint64_t a4) {
      if (vb)
        g_vbWritten.fetch_add(flushMap(field<void*>(vb, 0x20)), std::memory_order_relaxed);

      return g_original[CtxUnmapVb](ctx, vb, a3, a4);
    }

    int __fastcall mapIbHook(void* ctx, uint64_t out, uint64_t ib, uint64_t a4) {
      int ok = g_original[CtxMapIb](ctx, out, ib, a4);

      if (ok && ib) {
        g_ibMaps.fetch_add(1, std::memory_order_relaxed);
        g_ibMapBytes.fetch_add(sizeOf(field<void*>(ib, 0x18)), std::memory_order_relaxed);
        redirectMap(field<void*>(ib, 0x18), out);
      }

      return ok;
    }

    int __fastcall unmapIbHook(void* ctx, uint64_t ib, uint64_t a3, uint64_t a4) {
      if (ib)
        g_ibWritten.fetch_add(flushMap(field<void*>(ib, 0x18)), std::memory_order_relaxed);

      return g_original[CtxUnmapIb](ctx, ib, a3, a4);
    }

    int __fastcall updateCbHook(void* ctx, uint64_t cb, uint64_t data, uint64_t size) {
      int ok = g_original[CtxUpdateCb](ctx, cb, data, size);

      if (ok && cb && data && uint32_t(size)) {
        noteFrame();
        dx12DynamicWrite(field<void*>(cb, 0x60), reinterpret_cast<const void*>(data), uint32_t(size));
        g_cbUpdates.fetch_add(1, std::memory_order_relaxed);
        g_cbBytes.fetch_add(uint32_t(size), std::memory_order_relaxed);
      }

      return ok;
    }

    int __fastcall structuredHook(void* ctx, uint64_t stage, uint64_t slot, uint64_t ring) {
      // Read before the original: it clears the ready flag when it uploads
      if (ring) {
        uint64_t impl = field<uint64_t>(ring, 0x38);
        int32_t state = field<int32_t>(ring, 0);

        if (impl && field<int32_t>(ring, 0x10) == 2) {
          if (state == 1) {
            uint64_t data = field<uint64_t>(impl, 0x30);
            uint32_t size = uint32_t(field<int32_t>(ring, 0x18)) * uint32_t(field<int32_t>(ring, 0x14));

            if (data && size) {
              noteFrame();
              dx12DynamicWrite(reinterpret_cast<const void*>(impl), reinterpret_cast<const void*>(data), size);
              bindRegister(field<void*>(impl, 8), reinterpret_cast<const void*>(impl), BindKind::Structured);
              g_structUploads.fetch_add(1, std::memory_order_relaxed);
              g_structBytes.fetch_add(size, std::memory_order_relaxed);
            }
          }
          else if (state != 0) {
            g_structBusy.fetch_add(1, std::memory_order_relaxed);    // another thread is still writing it
          }
        }
      }

      return g_original[CtxStructured](ctx, stage, slot, ring);
    }

    struct Patch {
      Slot      index;
      bool      device;
      uint32_t  slot;
      void*     hook;
    };

    const Patch g_patches[] = {
      { DevDynVb,     true,  18u, reinterpret_cast<void*>(&dynVbHook) },
      { DevDynIb,     true,  21u, reinterpret_cast<void*>(&dynIbHook) },
      { DevImmCb,     true,  26u, reinterpret_cast<void*>(&immCbHook) },
      { DevDynCb,     true,  27u, reinterpret_cast<void*>(&dynCbHook) },
      { CtxMapTex,    false,  5u, reinterpret_cast<void*>(&mapTexHook) },
      { CtxUnmapTex,  false,  6u, reinterpret_cast<void*>(&unmapTexHook) },
      { CtxMapVb,     false,  7u, reinterpret_cast<void*>(&mapVbHook) },
      { CtxUnmapVb,   false,  8u, reinterpret_cast<void*>(&unmapVbHook) },
      { CtxMapIb,     false,  9u, reinterpret_cast<void*>(&mapIbHook) },
      { CtxUnmapIb,   false, 10u, reinterpret_cast<void*>(&unmapIbHook) },
      { CtxUpdateCb,  false, 29u, reinterpret_cast<void*>(&updateCbHook) },
      { CtxStructured, false, 30u, reinterpret_cast<void*>(&structuredHook) },
    };

  }


  void hookDynamic(HookedClass& device, HookedClass& context) {
    if (!device.original || !context.original || device.vtable.count <= 27u || context.vtable.count <= 30u)
      return;

    g_frameCounter = &device.counts[FrameSlot];

    for (const auto& p : g_patches) {
      HookedClass& cls = p.device ? device : context;
      g_original[p.index] = reinterpret_cast<Fn>(cls.original[p.slot]);
      patchSlot(cls, p.slot, p.hook);
    }

    log("typed hooks: Device vf18 / vf21 / vf26 / vf27 (dynamic VB / IB, constant buffers), Context vf5-vf10 (maps), "
      "vf29 (constant buffer update), vf30 (structured buffer upload)");
  }


  void forgetImpl(const void* impl) {
    std::lock_guard lock(g_lock);
    g_owner.erase(impl);
    g_sizes.erase(impl);
    dropStaging(impl);
  }


  void reportDynamic(uint32_t seconds) {
    auto take = [](std::atomic<uint64_t>& a) { return static_cast<unsigned long long>(a.exchange(0)); };
    auto mb = [](unsigned long long b) { return double(b) / 1048576.0; };

    unsigned long long vbc = take(g_vbCreated), vbcb = take(g_vbCreatedBytes), ibc = take(g_ibCreated);
    unsigned long long ibcb = take(g_ibCreatedBytes), cbd = take(g_cbDynCreated), cbi = take(g_cbImmCreated);
    unsigned long long tm = take(g_texMaps), vm = take(g_vbMaps), vmb = take(g_vbMapBytes), im = take(g_ibMaps);
    unsigned long long imb = take(g_ibMapBytes), cu = take(g_cbUpdates), cub = take(g_cbBytes);
    unsigned long long su = take(g_structUploads), sub = take(g_structBytes), busy = take(g_structBusy);
    unsigned long long vw = take(g_vbWritten), iw = take(g_ibWritten);

    if (vbc || ibc || cbd || cbi)
      log("%3us dynamic buffers created: %llu VB (%.1f MB), %llu IB (%.1f MB), %llu dynamic CB, %llu immutable CB",
        seconds, vbc, mb(vbcb), ibc, mb(ibcb), cbd, cbi);

    if (tm || vm || im || cu || su)
      log("%3us dynamic writes: CB updates %llu (%.1f MB), structured uploads %llu (%.1f MB, busy %llu) | maps: VB %llu "
        "(buffers %.1f MB, written %.1f MB), IB %llu (%.1f MB, written %.1f MB), texture %llu", seconds, cu, mb(cub), su,
        mb(sub), busy, vm, mb(vmb), mb(vw), im, mb(imb), mb(iw), tm);
  }

}
