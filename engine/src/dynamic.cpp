#include "dynamic.h"

#include "drawpath.h"
#include "occlusion.h"
#include "slotkeep.h"

#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <wrl/client.h>

#include "bindings.h"
#include "dds.h"
#include "dx12.h"
#include "log.h"
#include "watch.h"
#include "writewatch.h"

using Microsoft::WRL::ComPtr;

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
    std::atomic<uint64_t> g_texMirrored, g_texMirroredBytes, g_texSkipped, g_unhookedWrites, g_resolvesLeft;

    // Texture maps (vf5 WRITE_DISCARD): the game writes into DXVK's mapping itself (swapping the pointer like VB / IB
    // maps broke textures some callers write through another copy of it); at unmap that image goes, as a one-mip DDS,
    // to the DX12 mirror of the texture. Reading DXVK's memory may be slow, but these maps are rare (boot, menus).
    struct TexStaging {
      const uint8_t* mapped = nullptr;    // DXVK's pointer
      uint32_t       pitch = 0;
    };

    std::unordered_map<const void*, TexStaging>      g_texStaging;   // Hw texture -> mapping while mapped, g_lock
    std::unordered_map<const void*, const void*>     g_texOwner;     // Hw texture -> its watched ID3D11Texture2D
    struct TexRate { ULONGLONG window = 0, last = 0; uint32_t maps = 0; };
    std::unordered_map<const void*, TexRate>         g_texRate;      // Hw texture -> how often it is mapped, g_lock
    constexpr GUID TexWatchId = { 0x6b1f3c27, 0x8a44, 0x4e09, { 0xb2, 0x71, 0x0d, 0x5c, 0xe8, 0x39, 0x14, 0xa6 } };

    // Dynamic buffers no Hw hook saw (made outside vf18 / vf21 / vf27), handed over by the census: their writes are
    // caught on the D3D11 immediate context's Map / Unmap (vtable slots 14 / 15, patched on first use)
    using D3dMapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
      D3D11_MAPPED_SUBRESOURCE*);
    using D3dUnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
    D3dMapFn                 g_d3dMap = nullptr;
    D3dUnmapFn               g_d3dUnmap = nullptr;
    using D3dUpdateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
    KeptSlot                 g_update;      // UpdateSubresource, context slot 48
    using D3dResolveFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*, UINT, DXGI_FORMAT);
    KeptSlot                 g_resolve;     // ResolveSubresource, context slot 57
    std::once_flag           g_d3dPatched;
    std::atomic<uint32_t>    g_watchedCount;
    struct Watched { const void* mapped = nullptr; uint32_t size = 0; };
    std::unordered_map<const void*, Watched> g_watched;   // ID3D11Buffer -> pData while mapped, g_lock
    // The game maps ~1500 times a frame: those calls check these slots without the lock (all watched buffers are in
    // them unless more than 8 are watched, then every call takes the lock)
    std::atomic<const void*> g_watchedFast[8];
    std::atomic<bool>        g_watchedOverflow;

    bool maybeWatched(const void* res) {
      if (!g_watchedCount.load(std::memory_order_relaxed))
        return false;

      if (g_watchedOverflow.load(std::memory_order_relaxed))
        return true;

      for (auto& slot : g_watchedFast) {
        if (slot.load(std::memory_order_relaxed) == res)
          return true;
      }

      return false;
    }
    constexpr GUID DynWatchId = { 0x3d90a6e2, 0x51c7, 0x4f3b, { 0x9e, 0x08, 0x7a, 0x2b, 0xc4, 0x6d, 0x11, 0xf5 } };

    void noteFrame() {
      keepContextHooks();   // called at every write of the game: after its Present, the first one puts our hooks back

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

    // impl at tex+0x68 = { ID3D11Texture2D*, SRV }; while mapped tex+0x20 = pData, tex+0x28 = row pitch
    ID3D11Texture2D* textureOf(uint64_t tex, D3D11_TEXTURE2D_DESC& td) {
      auto impl = field<const uint8_t*>(tex, 0x68);
      auto res = impl ? field<ID3D11Resource*>(impl, 0) : nullptr;
      D3D11_RESOURCE_DIMENSION dim;

      if (!res || (res->GetType(&dim), dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D))
        return nullptr;

      auto t2d = static_cast<ID3D11Texture2D*>(res);
      t2d->GetDesc(&td);
      return t2d;
    }

    int __fastcall mapTexHook(void* ctx, uint64_t tex, uint64_t a3, uint64_t a4) {
      int ok = g_original[CtxMapTex](ctx, tex, a3, a4);
      D3D11_TEXTURE2D_DESC td = { };

      if (!ok || !tex || !textureOf(tex, td) || !field<uint8_t*>(tex, 0x20))
        return ok;

      g_texMaps.fetch_add(1, std::memory_order_relaxed);
      std::lock_guard lock(g_lock);
      g_texStaging[reinterpret_cast<const void*>(tex)] = { field<const uint8_t*>(tex, 0x20), field<uint32_t>(tex, 0x28) };
      return ok;
    }

    void watchTexture(const void* tex, ID3D11Texture2D* t2d) {   // once per texture; frees the mirror with it
      {
        std::lock_guard lock(g_lock);
        auto& owner = g_texOwner[tex];

        if (owner == t2d)
          return;

        owner = t2d;
      }

      watchRelease(t2d, TexWatchId, [tex, t2d] {
        {
          std::lock_guard lock(g_lock);
          auto it = g_texOwner.find(tex);

          if (it == g_texOwner.end() || it->second != t2d)
            return;                               // the Hw texture address now belongs to another texture

          g_texOwner.erase(it);
          g_texRate.erase(tex);
        }

        dx12ReleaseTexture(tex);
        bindUnregisterKey(tex);
      });
    }

    int __fastcall unmapTexHook(void* ctx, uint64_t tex, uint64_t a3, uint64_t a4) {
      TexStaging st;
      {
        std::lock_guard lock(g_lock);
        auto it = tex ? g_texStaging.find(reinterpret_cast<const void*>(tex)) : g_texStaging.end();

        if (it != g_texStaging.end()) {
          st = std::move(it->second);
          g_texStaging.erase(it);
        }
      }

      D3D11_TEXTURE2D_DESC td = { };
      ID3D11Texture2D* t2d = st.mapped ? textureOf(tex, td) : nullptr;

      if (t2d && !bcBlockBytes(td.Format) && !pixelBytesOf(td.Format)) {
        if (g_texSkipped.fetch_add(1, std::memory_order_relaxed) < 4u)
          log("dynamic: mapped texture %ux%u format %u not mirrored (size of the format unknown)", td.Width, td.Height,
            uint32_t(td.Format));

        t2d = nullptr;
      }

      // Movies map their 3 planes every frame (942 maps, 650 MB in the first 10 s): a texture mapped more than 4 times
      // in a second is mirrored at most twice a second; the others on every map, so a menu texture written twice in a
      // row keeps its last image. shortcut: the DX12 copy lags up to 0.5 s, and the last image of a burst is lost when
      // no map follows it (a UI texture written every frame for a moment, then left); stage 4 uploads these per frame
      if (t2d) {
        ULONGLONG now = ::GetTickCount64();
        std::lock_guard lock(g_lock);
        TexRate& r = g_texRate[reinterpret_cast<const void*>(tex)];

        if (now - r.window >= 1000u) {
          r.window = now;
          r.maps = 0;
        }

        if (++r.maps > 4u && now - r.last < 500u)
          t2d = nullptr;
        else
          r.last = now;
      }

      if (t2d) {
        auto dds = makeDds(td.Format, td.Width, td.Height, st.mapped, st.pitch);

        if (!dds.empty()) {
          // shortcut: mip 0 only and a new DX12 texture per map; a texture mapped every frame (movies) should
          // update one upload in place in stage 4
          auto key = reinterpret_cast<const void*>(tex);
          dx12MirrorTexture(key, dds.data(), uint32_t(dds.size()), false);
          bindRegister(field<void*>(field<const uint8_t*>(tex, 0x68), 8), key, BindKind::Texture);
          watchTexture(key, t2d);
          g_texMirrored.fetch_add(1, std::memory_order_relaxed);
          g_texMirroredBytes.fetch_add(dds.size(), std::memory_order_relaxed);
        }
      }

      return g_original[CtxUnmapTex](ctx, tex, a3, a4);
    }

    HRESULT STDMETHODCALLTYPE d3dMapHook(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub, D3D11_MAP type, UINT flags,
        D3D11_MAPPED_SUBRESOURCE* out) {
      HRESULT hr = g_d3dMap(ctx, res, sub, type, flags, out);

      if (SUCCEEDED(hr) && out && type != D3D11_MAP_READ && maybeWatched(res)) {
        std::lock_guard lock(g_lock);
        auto it = g_watched.find(res);

        if (it != g_watched.end())
          it->second.mapped = out->pData;
      }

      return hr;
    }

    // Each write goes to the DX12 dynamic ring like the Hw dynamic CBs (the one seen at the title is written every frame)
    void STDMETHODCALLTYPE d3dUnmapHook(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub) {
      if (maybeWatched(res)) {
        Watched w;
        {
          std::lock_guard lock(g_lock);
          auto it = g_watched.find(res);

          if (it != g_watched.end()) {
            w = it->second;
            it->second.mapped = nullptr;
          }
        }

        if (w.mapped) {
          noteFrame();
          dx12DynamicWrite(res, w.mapped, w.size);
          g_unhookedWrites.fetch_add(1, std::memory_order_relaxed);
        }
      }

      g_d3dUnmap(ctx, res, sub);
    }

    void STDMETHODCALLTYPE d3dUpdateHook(ID3D11DeviceContext* ctx, ID3D11Resource* res, UINT sub, const D3D11_BOX* box,
        const void* data, UINT rowPitch, UINT depthPitch) {
      bindTextureUpdate(res, sub, box, data, rowPitch);
      reinterpret_cast<D3dUpdateFn>(g_update.original)(ctx, res, sub, box, data, rowPitch, depthPitch);
      g_update.keep();
    }

    void STDMETHODCALLTYPE d3dResolveHook(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub,
        DXGI_FORMAT format) {
      if (bindResolve(ctx, dst, dstSub, src, srcSub, format) && bindGameDrawsOff()) {
        g_resolvesLeft.fetch_add(1, std::memory_order_relaxed);
        g_resolve.keep();
        return;
      }

      reinterpret_cast<D3dResolveFn>(g_resolve.original)(ctx, dst, dstSub, src, srcSub, format);
      g_resolve.keep();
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

    // The stride of the structured buffer behind an SRV (its ring version must start at a whole element)
    uint32_t structuredStride(ID3D11ShaderResourceView* view) {
      if (!view)
        return 0;

      ComPtr<ID3D11Resource> res;
      ComPtr<ID3D11Buffer> buffer;
      view->GetResource(&res);
      D3D11_BUFFER_DESC bd = { };

      if (res && SUCCEEDED(res.As(&buffer)))
        buffer->GetDesc(&bd);

      return (bd.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) ? bd.StructureByteStride : 0u;
    }

    void structuredUpload(uint64_t ring) {
      if (ring) {
        uint64_t impl = field<uint64_t>(ring, 0x38);
        int32_t state = field<int32_t>(ring, 0);

        if (impl && field<int32_t>(ring, 0x10) == 2) {
          if (state == 1) {
            uint64_t data = field<uint64_t>(impl, 0x30);
            uint32_t size = uint32_t(field<int32_t>(ring, 0x18)) * uint32_t(field<int32_t>(ring, 0x14));

            if (data && size) {
              noteFrame();
              dx12DynamicWrite(reinterpret_cast<const void*>(impl), reinterpret_cast<const void*>(data), size,
                structuredStride(field<ID3D11ShaderResourceView*>(impl, 8)));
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
    }

    int __fastcall structuredHook(void* ctx, uint64_t stage, uint64_t slot, uint64_t ring) {
      structuredUpload(ring);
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


  void dynamicStructured(const void* buffer) {
    structuredUpload(reinterpret_cast<uint64_t>(buffer));
  }


  void dynamicNoteFrame() {
    if (g_frameCounter)
      noteFrame();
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


  void keepContextHooks() {
    g_update.keep();
    g_resolve.keep();
    occlusionKeep();
    drawPathCountKeep();
  }


  void watchContext(ID3D11DeviceContext* immediate) {
    static std::once_flag once;

    if (!immediate || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return;

    std::call_once(once, [immediate] {
      occlusionWatch(immediate, &bindDrawsEveryFrame, &bindGameDrawsOff);
      drawPathCountWatch(immediate);

      if (!g_resolve.install(*reinterpret_cast<void***>(immediate) + 57, reinterpret_cast<void*>(&d3dResolveHook)))
        log("dynamic: D3D11 ResolveSubresource could NOT be hooked: no picture with MSAA");

      if (!g_update.install(*reinterpret_cast<void***>(immediate) + 48, reinterpret_cast<void*>(&d3dUpdateHook)))
        return log("dynamic: D3D11 UpdateSubresource could NOT be hooked: light maps stay as they were first read");

      log("dynamic: D3D11 UpdateSubresource hooked for textures made outside the Hw hooks");
    });
  }


  bool watchUnhookedDynamic(ID3D11DeviceContext* immediate, ID3D11Buffer* buffer) {
    if (!immediate || !buffer || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return false;

    std::call_once(g_d3dPatched, [immediate] {
      auto vt = *reinterpret_cast<void***>(immediate);
      DWORD old = 0;

      if (!::VirtualProtect(vt + 14, 2 * sizeof(void*), PAGE_READWRITE, &old))
        return;

      g_d3dMap = reinterpret_cast<D3dMapFn>(vt[14]);
      g_d3dUnmap = reinterpret_cast<D3dUnmapFn>(vt[15]);
      vt[14] = reinterpret_cast<void*>(&d3dMapHook);
      vt[15] = reinterpret_cast<void*>(&d3dUnmapHook);
      ::VirtualProtect(vt + 14, 2 * sizeof(void*), old, &old);
      log("dynamic: D3D11 Map / Unmap hooked for dynamic buffers made outside the Hw hooks");
    });

    if (!g_d3dUnmap)
      return false;

    D3D11_BUFFER_DESC bd;
    buffer->GetDesc(&bd);
    {
      std::lock_guard lock(g_lock);

      if (!g_watched.emplace(buffer, Watched{ nullptr, bd.ByteWidth }).second)
        return true;
    }

    bool slotted = false;

    for (auto& slot : g_watchedFast) {
      const void* empty = nullptr;

      if (slot.compare_exchange_strong(empty, buffer)) {
        slotted = true;
        break;
      }
    }

    if (!slotted)
      g_watchedOverflow = true;

    g_watchedCount.fetch_add(1, std::memory_order_relaxed);
    watchRelease(buffer, DynWatchId, [buffer] {
      for (auto& slot : g_watchedFast) {
        const void* mine = buffer;
        slot.compare_exchange_strong(mine, nullptr);
      }

      std::lock_guard lock(g_lock);

      if (g_watched.erase(buffer))
        g_watchedCount.fetch_sub(1, std::memory_order_relaxed);
    });
    return true;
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
    unsigned long long txm = take(g_texMirrored), txb = take(g_texMirroredBytes), uw = take(g_unhookedWrites);
    unsigned long long rl = take(g_resolvesLeft);

    if (rl)
      log("%3us MSAA resolves not done by the game: %llu", seconds, rl);

    if (txm || uw)
      log("%3us dynamic mirrors: %llu mapped textures (%.1f MB), %llu writes to %u buffers made outside the Hw hooks",
        seconds, txm, mb(txb), uw, g_watchedCount.load());

    if (vbc || ibc || cbd || cbi)
      log("%3us dynamic buffers created: %llu VB (%.1f MB), %llu IB (%.1f MB), %llu dynamic CB, %llu immutable CB",
        seconds, vbc, mb(vbcb), ibc, mb(ibcb), cbd, cbi);

    if (tm || vm || im || cu || su)
      log("%3us dynamic writes: CB updates %llu (%.1f MB), structured uploads %llu (%.1f MB, busy %llu) | maps: VB %llu "
        "(buffers %.1f MB, written %.1f MB), IB %llu (%.1f MB, written %.1f MB), texture %llu", seconds, cu, mb(cub), su,
        mb(sub), busy, vm, mb(vmb), mb(vw), im, mb(imb), mb(iw), tm);
  }

}
