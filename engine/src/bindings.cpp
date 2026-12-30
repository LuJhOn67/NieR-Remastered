#include "bindings.h"
#include "shaders.h"

#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <wrl/client.h>

#include "drawpath.h"
#include "draws.h"
#include "dx12.h"
#include "dynamic.h"
#include "frame.h"
#include "grass.h"
#include "log.h"
#include "occlusion.h"
#include "preview.h"
#include "tables.h"
#include "watch.h"

namespace nier {

  namespace {

    using Microsoft::WRL::ComPtr;

    constexpr uint32_t FrameSlot = 3u;     // Device vf3 runs once per frame

    // Offsets in the Hw context (state cache at +0xA0); stage 0 = VS, 1 = PS
    constexpr size_t VertexBuffers = 0xC0;         // ID3D11Buffer*[8]
    constexpr size_t IndexBufferImpl = 0x148;      // impl {ID3D11Buffer*, DXGI_FORMAT}
    constexpr size_t ConstantBuffers[2] = { 0x168, 0x1E0 };   // ID3D11Buffer*[14]
    constexpr size_t ShaderResources[2] = { 0x258, 0x360 };   // ID3D11ShaderResourceView*[32]
    constexpr size_t Samplers[2] = { 0x468, 0x4F0 };          // ID3D11SamplerState*[16]

    struct Entry {
      const void* key;
      BindKind    kind;
    };

    // Keys of destroyed objects, not forgotten yet. D3D11 runs the release watchers under its own lock, and we call D3D11
    // with g_lock held: a watcher that waited for g_lock froze the game. So it only leaves the key here
    std::mutex                                                g_goneLock;
    std::vector<const void*>                                  g_gone;
    std::atomic<bool>                                         g_anyGone;
    void forgetGone();

    // Whoever takes it first forgets the destroyed objects, so an address used again never finds the old one. Recursive:
    // the draw path looks objects up (bindFind) with the lock held
    class BindingsLock {
    public:
      void lock() {
        m_mutex.lock();

        if (!m_depth++ && g_anyGone.load(std::memory_order_acquire))
          forgetGone();
      }

      void unlock() { m_depth--; m_mutex.unlock(); }

    private:
      std::recursive_mutex m_mutex;
      uint32_t             m_depth = 0;
    };

    BindingsLock                                              g_lock;
    constexpr GUID BindWatchId = { 0x91d40c6a, 0x5f2e, 0x47b3, { 0x8c, 0x0d, 0x6a, 0xe1, 0x24, 0x9b, 0x3f, 0x70 } };
    std::unordered_map<const void*, Entry>                    g_objects;   // D3D11 object -> DX12 copy
    std::unordered_multimap<const void*, const void*>         g_byKey;     // key -> D3D11 objects

    // Census results, sorted by category
    enum Category : uint32_t { CatVb, CatIb, CatCb, CatSrv, CatSampler, CatCount };
    const char* const CategoryName[CatCount] = { "VB", "IB", "CB", "SRV", "sampler" };

    enum Missing : uint32_t { MissRenderTarget, MissTexture, MissBuffer, MissUnknown, MissReadQueued, MissNotImmediate,
      MissGpuFailed, MissCount };
    const char* const MissingName[MissCount] = { "render target", "other texture", "other buffer", "unknown",
      "buffer (read back next frame)", "buffer (drawn on a deferred context, not read)", "GPU buffer (copy FAILED)" };
    constexpr uint32_t SampleLines = 6u;

    // Why a census draw could not be sent to DX12 as it is (stage 3 step 4b: the check before the draw path)
    enum DrawMiss : uint32_t { DmPsoPending, DmPsoFailed, DmVb, DmIb, DmTarget, DmCount };
    const char* const DrawMissName[DmCount] = { "no PSO yet", "PSO FAILED", "vertex buffer without copy",
      "index buffer without copy", "render target / depth without copy" };

    struct Census {
      uint64_t draws = 0, timed = 0, ticks = 0;      // ticks: QueryPerformanceCounter time inside the hook of the timed draws (timed of draws)
      uint64_t lap[3] = { };                         // of which: counting the bindings, building the tables, checkDraw (the rest is drawPathDraw)
      uint64_t dispatches = 0, indirect = 0, csUnknown = 0, uavs = 0, uavMissing = 0;
      uint64_t ready = 0;                            // draws with PSO, buffers and targets on the DX12 side
      uint64_t drawMiss[DmCount] = { };
      uint64_t refs[CatCount] = { };
      uint64_t byKind[CatCount][size_t(BindKind::Count)] = { };
      uint64_t missing[CatCount][MissCount] = { };
      uint64_t made[CatCount] = { };                 // DX12 GPU resources created during this census
      uint64_t read[CatCount] = { };                 // buffers with CPU-made contents read back during this census
      std::unordered_set<const void*> distinct[CatCount];
      std::unordered_map<const void*, Missing> classified;
      std::vector<std::string> samples;              // descs of buffers still missing, first SampleLines
    };

    // Buffers made with data the creation hooks did not see: copied to a staging buffer during the census frame,
    // read on the first draw of the next frame on the same (immediate) context, so the GPU waits only once
    struct Readback {
      ComPtr<ID3D11Buffer> buffer, staging;
      std::vector<const void*> objs;                  // what the state cache holds (the buffer and / or views of it)
    };

    std::vector<Readback>         g_reads;
    ID3D11DeviceContext*          g_d3d = nullptr;     // the D3D11 context of the draw being counted
    ID3D11DeviceContext*          g_readCtx = nullptr;

    const uint64_t*        g_frame = nullptr;
    std::atomic<bool>      g_request;
    uint64_t               g_contFrames = 0;
    bool                   g_compared = false;         // drawing every frame: this frame's pictures are compared (it was asked for)
    std::atomic<bool>      g_noDraw;                   // nier_engine\nodraw exists: the game's own draws are not wanted
    GameDraws              g_gameDraws;
    std::atomic<bool>      g_continuous;               // nier_engine\continuous exists: a census on every frame, compared only when asked
    uint64_t               g_censusFrame = ~0ull;      // frame being checked
    bool                   g_armed = false;
    Census                 g_census;
    std::vector<std::string> g_results;                // lines for the reporter
    std::mutex             g_resultLock;

    const char* const KindName[size_t(BindKind::Count)] = { "texture", "static", "immutable CB", "dynamic CB (ring)",
      "dynamic VB/IB", "structured (ring)", "GPU resource", "texture outside the hooks" };

    // g_lock held
    void forgetGone() {
      std::vector<const void*> gone;
      {
        std::lock_guard lock(g_goneLock);
        gone.swap(g_gone);
        g_anyGone = false;
      }

      for (auto key : gone) {
        auto range = g_byKey.equal_range(key);

        for (auto it = range.first; it != range.second; ++it) {
          auto obj = g_objects.find(it->second);

          if (obj != g_objects.end() && obj->second.key == key)
            g_objects.erase(obj);
        }

        g_byKey.erase(range.first, range.second);
      }

      g_copyVersion++;
    }

    // g_lock held
    void enroll(const void* obj, const void* key, BindKind kind) {
      // Uploads register the same view every time: nothing new, and the caches stay
      if (auto it = g_objects.find(obj); it != g_objects.end() && it->second.key == key && it->second.kind == kind)
        return;

      g_objects[obj] = { key, kind };
      g_copyVersion++;
      g_byKey.emplace(key, obj);
    }

    // g_lock held. One watcher per resource: a second one on a later view would release the first, which looks like
    // a destruction and unregisters every view of it.
    void remember(const void* obj, ID3D11Resource* res, BindKind kind) {
      bool first = g_byKey.find(res) == g_byKey.end();
      enroll(obj, res, kind);

      if (first)
        watchRelease(res, BindWatchId, [res] { dx12ReleaseBuffer(res); bindUnregisterKey(res); });
    }

    // Extra grass (nier_mod.ini, grassDensity 2 or 3, as in our DXVK fork). The game draws plants instanced, with one matrix
    // each in VS cb11; the extra ones are drawn right after with matrices of ours, written to the upload ring like the game's
    constexpr uint32_t GrassCb = 11u, GrassMaxIndices = 1000u, GrassMaxMatrices = 1024u;   // a cbuffer holds 1024
    std::atomic<uint32_t>                  g_grassDensity{ 1u };
    std::atomic<uint64_t>                  g_grassDraws;
    char                                   g_grassCb;       // its address stands for our own constant buffer

    void readGrassDensity() {
      uint32_t density = 1u;
      FILE* f = nullptr;

      if (!engineDir().empty() && !_wfopen_s(&f, (engineDir() + L"..\\nier_mod.ini").c_str(), L"r") && f) {
        for (char line[128]; fgets(line, sizeof(line), f); )
          sscanf_s(line, "grassDensity=%u", &density);

        fclose(f);
      }

      density = std::clamp(density, 1u, 3u);

      if (g_grassDensity.exchange(density) != density)
        log("engine: grass density %u", density);
    }

    // g_lock held. Writes the matrices of copy `copy` of these plants and returns the object to bind in place of the
    // game's constant buffer; null when these are not plants
    const void* grassBuffer(const std::vector<uint8_t>& rows, uint32_t instances, uint32_t copy) {
      auto extra = grassCopies(reinterpret_cast<const float*>(rows.data()), instances, copy);

      if (extra.empty())
        return nullptr;

      dx12ReleaseBuffer(&g_grassCb);      // a write that does not fit must not leave the last set's matrices
      dx12DynamicWrite(&g_grassCb, extra.data(), uint32_t(extra.size() * sizeof(float)));
      enroll(&g_grassCb, &g_grassCb, BindKind::DynamicCB);
      return &g_grassCb;
    }

    // The buffer's contents now, on g_d3d's timeline
    ComPtr<ID3D11Buffer> stagingCopy(ID3D11Buffer* buffer, const D3D11_BUFFER_DESC& bd) {
      ComPtr<ID3D11Device> device;
      buffer->GetDevice(&device);
      D3D11_BUFFER_DESC sd = { };
      sd.ByteWidth = bd.ByteWidth;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ComPtr<ID3D11Buffer> staging;

      if (SUCCEEDED(device->CreateBuffer(&sd, nullptr, &staging)))
        g_d3d->CopyResource(staging.Get(), buffer);

      return staging;
    }

    // shortcut: one copy at first sight; a DEFAULT buffer the game later rewrites with UpdateSubresource goes stale
    // (none seen so far), hook ID3D11DeviceContext::UpdateSubresource if a pass shows old data
    Missing queueReadback(ID3D11Buffer* buffer, const D3D11_BUFFER_DESC& bd, const void* obj, Category cat) {
      if (!g_d3d || g_d3d->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || (g_readCtx && g_readCtx != g_d3d))
        return MissNotImmediate;                  // Map READ needs the immediate context, on its own thread

      for (auto& r : g_reads) {
        if (r.buffer.Get() == buffer) {           // bound directly and through a view: one copy, both registered
          r.objs.push_back(obj);
          return MissReadQueued;                  // not a new read (the census count)
        }
      }

      Readback r;
      r.staging = stagingCopy(buffer, bd);

      if (!r.staging)
        return MissBuffer;

      r.buffer = buffer;
      r.objs.push_back(obj);
      g_readCtx = g_d3d;
      g_reads.push_back(std::move(r));
      g_census.read[cat]++;
      return MissReadQueued;
    }

    // g_lock held: what a texture without a DX12 copy holds now, onto our new copy of it (one wait for the game's GPU).
    // Also render targets: Enlighten's light maps may be made as such, and only the CPU writes them
    void fillTexture(ID3D11Resource* res) {
      ComPtr<ID3D11Texture2D> tex, staging;
      D3D11_TEXTURE2D_DESC td;

      if (FAILED(res->QueryInterface(IID_PPV_ARGS(&tex))) || !g_d3d || g_d3d->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return;

      tex->GetDesc(&td);

      if (td.SampleDesc.Count != 1u || (td.BindFlags & D3D11_BIND_DEPTH_STENCIL))
        return;                                   // cannot be copied like this; our own draws fill it

      td.Usage = D3D11_USAGE_STAGING;
      td.BindFlags = td.MiscFlags = 0u;
      td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ComPtr<ID3D11Device> device;
      res->GetDevice(&device);

      if (FAILED(device->CreateTexture2D(&td, nullptr, &staging)))
        return;

      g_d3d->CopyResource(staging.Get(), res);

      for (UINT sub = 0; sub < td.MipLevels * td.ArraySize; sub++) {
        D3D11_MAPPED_SUBRESOURCE m;

        if (SUCCEEDED(g_d3d->Map(staging.Get(), sub, D3D11_MAP_READ, 0, &m))) {
          drawPathTexture(res, sub, nullptr, m.pData, m.RowPitch, true);
          g_d3d->Unmap(staging.Get(), sub);
        }
      }
    }

    constexpr UINT FillMax = 4u << 20;   // bigger ones (the 118 MB light lists) are all written by compute

    // g_lock held, before the game's call that uses it: our copy of a GPU-written resource. A new copy of a buffer is zero,
    // the game's may already hold something (indirect args, particle data made by the CPU). That is read here and now,
    // one wait for the game's GPU per new buffer: a frame later it would land on top of what our dispatches wrote
    bool ensureGpu(ID3D11Resource* res) {
      DxCopy copy;

      if (dx12FindCopy(BindKind::GpuResource, res, copy) != DxFind::NoCopy && copy.resource)
        return true;

      if (!dx12EnsureGpuResource(res))
        return false;

      fillTexture(res);
      ComPtr<ID3D11Buffer> buffer, staging;
      D3D11_BUFFER_DESC bd;

      if (FAILED(res->QueryInterface(IID_PPV_ARGS(&buffer))) || !g_d3d || g_d3d->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
        return true;

      buffer->GetDesc(&bd);
      D3D11_MAPPED_SUBRESOURCE m;

      if (bd.ByteWidth <= FillMax)
        staging = stagingCopy(buffer.Get(), bd);

      if (!staging || FAILED(g_d3d->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
        return true;

      // All zero is what our copy holds already. Not marked written: a light list without its end mark hangs the GPU
      auto bytes = static_cast<const uint8_t*>(m.pData);

      if (std::any_of(bytes, bytes + bd.ByteWidth, [](uint8_t v) { return v != 0u; }))
        drawPathFill(buffer.Get(), m.pData, bd.ByteWidth);

      g_d3d->Unmap(staging.Get(), 0);
      return true;
    }

    // g_lock held, on g_readCtx's thread: contents -> static DX12 mirror keyed by the D3D11 buffer
    void finishReadbacks() {
      for (auto& r : g_reads) {
        D3D11_MAPPED_SUBRESOURCE m;

        if (FAILED(g_readCtx->Map(r.staging.Get(), 0, D3D11_MAP_READ, 0, &m)))
          continue;

        D3D11_BUFFER_DESC bd;
        r.staging->GetDesc(&bd);

        dx12MirrorBuffer(r.buffer.Get(), m.pData, bd.ByteWidth);

        g_readCtx->Unmap(r.staging.Get(), 0);

        for (auto obj : r.objs)
          remember(obj, r.buffer.Get(), BindKind::StaticBuffer);
      }

      g_reads.clear();
      g_readCtx = nullptr;
    }

    // One log line per buffer found missing, so the next fix knows what they are (misc 0x40 structured / 0x20 raw
    // tells which Device creator made it: vf16 / vf19 / vf28)
    void sample(Category cat, Missing m, const D3D11_BUFFER_DESC& bd) {
      if (g_census.samples.size() >= SampleLines)
        return;

      char line[200];
      snprintf(line, sizeof(line), "    missing %s: %s, %u bytes, usage %u, bind %X, cpu %X, misc %X, stride %u", CategoryName[cat],
        MissingName[m], bd.ByteWidth, uint32_t(bd.Usage), bd.BindFlags, bd.CPUAccessFlags, bd.MiscFlags, bd.StructureByteStride);
      g_census.samples.push_back(line);
    }

    void sampleTexture(Category cat, const D3D11_TEXTURE2D_DESC& td, D3D11_RESOURCE_DIMENSION dim) {
      if (g_census.samples.size() >= SampleLines)
        return;

      char line[200];

      if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)   // td is only filled for 2D textures
        snprintf(line, sizeof(line), "    outside the hooks, %s: texture of dimension %u (not 2D, copied empty)", CategoryName[cat], uint32_t(dim));
      else
        snprintf(line, sizeof(line), "    outside the hooks, %s: texture %ux%u, format %u, mips %u, usage %u, bind %X, cpu %X, misc %X",
        CategoryName[cat], td.Width, td.Height, uint32_t(td.Format), td.MipLevels, uint32_t(td.Usage), td.BindFlags,
        td.CPUAccessFlags, td.MiscFlags);
      g_census.samples.push_back(line);
    }

    // What an unregistered SRV / buffer points at (asked once per object per census)
    Missing classify(const void* obj, Category cat) {
      auto it = g_census.classified.find(obj);

      if (it != g_census.classified.end())
        return it->second;

      Missing m = MissUnknown;
      ID3D11Resource* res = nullptr;
      D3D11_TEXTURE2D_DESC td = { };

      if (cat == CatSrv)
        static_cast<ID3D11View*>(const_cast<void*>(obj))->GetResource(&res);
      else
        static_cast<ID3D11Resource*>(const_cast<void*>(obj))->AddRef(), res = static_cast<ID3D11Resource*>(const_cast<void*>(obj));

      if (res) {
        D3D11_RESOURCE_DIMENSION dim;
        res->GetType(&dim);

        if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
          m = MissBuffer;
        } else {
          m = MissTexture;
          ID3D11Texture2D* tex = nullptr;

          if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex)))) {
            tex->GetDesc(&td);

            if (td.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS))
              m = MissRenderTarget;

            tex->Release();
          }
        }

        // Buffers not written on the GPU got their contents from the CPU at creation: read them back once
        ComPtr<ID3D11Buffer> buffer;

        if (m == MissBuffer && SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&buffer)))) {
          D3D11_BUFFER_DESC bd;
          buffer->GetDesc(&bd);

          if (!(bd.BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT))) {
            // DYNAMIC: written through D3D11 Map, so its writes go to the ring from now on (a read back registered
            // after its first write would turn it into a stale static copy)
            if (bd.Usage == D3D11_USAGE_DYNAMIC && watchUnhookedDynamic(g_d3d, buffer.Get()))
              remember(obj, res, BindKind::DynamicCB);
            else
              m = queueReadback(buffer.Get(), bd, obj, cat);
            sample(cat, m, bd);
            res->Release();
            g_census.classified.emplace(obj, m);
            return m;
          }
        }

        // Render targets, depth buffers and buffers written on the GPU: make the DX12 copy now, so the next census
        // (and the draw path) finds it
        // ...and other textures (filled by GPU copies, e.g. the pause menu's picture of the frame)
        if ((m == MissRenderTarget || m == MissTexture || m == MissBuffer) && ensureGpu(res)) {
          remember(obj, res, m == MissTexture ? BindKind::OutsideTexture : BindKind::GpuResource);
          g_census.made[cat]++;

          if (m == MissTexture)
            sampleTexture(cat, td, dim);
        } else if (m == MissBuffer && buffer) {
          m = MissGpuFailed;
          D3D11_BUFFER_DESC bd;
          buffer->GetDesc(&bd);
          sample(cat, m, bd);
        }

        res->Release();
      }

      g_census.classified.emplace(obj, m);
      return m;
    }

    // g_lock held. The game makes some SRVs anew each frame: a new view of a resource we already copied (read back
    // or GPU resource, keyed by the D3D11 resource) shares that copy instead of reading it again.
    // shortcut: the old view pointers stay in g_objects until their resource dies; key SRVs by resource in the
    // stage 4 draw path, so a reused view address cannot point at the wrong copy
    std::unordered_map<const void*, Entry>::iterator adoptView(const void* obj, Category cat) {
      if (cat != CatSrv)
        return g_objects.end();

      ComPtr<ID3D11Resource> res;
      static_cast<ID3D11View*>(const_cast<void*>(obj))->GetResource(&res);
      auto known = g_byKey.find(res.Get());

      if (!res || known == g_byKey.end())
        return g_objects.end();

      auto entry = g_objects.find(known->second);

      if (entry == g_objects.end() || entry->second.key != res.Get())
        return g_objects.end();

      remember(obj, res.Get(), entry->second.kind);
      return g_objects.find(obj);
    }

    void count(Category cat, const void* obj) {
      if (!obj)
        return;

      // Every-frame drawing keeps no statistics (a set insert per binding): only what makes the DX12 copies
      bool stats = !g_continuous.load(std::memory_order_relaxed);

      if (stats) {
        g_census.refs[cat]++;
        g_census.distinct[cat].insert(obj);
      }

      if (cat == CatSampler)
        return;                                   // samplers are made from their D3D11 desc, nothing to look up

      auto it = g_objects.find(obj);

      if (it == g_objects.end())
        it = adoptView(obj, cat);

      if (it != g_objects.end()) {
        if (stats)
          g_census.byKind[cat][size_t(it->second.kind)]++;

        return;
      }

      Missing m = classify(obj, cat);
      it = g_objects.find(obj);                   // classify may have made the GPU copy just now: not missing

      if (!stats)
        return;

      if (it != g_objects.end())
        g_census.byKind[cat][size_t(it->second.kind)]++;
      else
        g_census.missing[cat][m]++;
    }

    bool hasCopy(const void* obj) {
      const void* key;
      BindKind kind;
      DxCopy copy;
      return bindFind(obj, key, kind) && dx12FindCopy(kind, key, copy) == DxFind::Ok;
    }

    // g_lock held, census frame: PSO, vertex / index buffers and render targets of this draw on the DX12 side
    bool checkDraw(const void* ctx, uint64_t pso) {
      bool ready = true;
      auto miss = [&](DrawMiss m) {
        g_census.drawMiss[m]++;
        ready = false;
      };

      switch (dx12FindPipeline(pso)) {
        case DxPso::Ok:      break;
        case DxPso::Pending: miss(DmPsoPending); break;
        case DxPso::Failed:  miss(DmPsoFailed); break;
      }

      for (uint32_t i = 0; i < 8u; i++) {
        auto vb = field<const void*>(ctx, VertexBuffers + 8u * i);

        if (vb && !hasCopy(vb)) {
          miss(DmVb);
          break;
        }
      }

      if (auto impl = field<const void*>(ctx, IndexBufferImpl)) {
        auto ib = field<const void*>(impl, 0);

        if (ib && !hasCopy(ib))
          miss(DmIb);
      }

      ID3D11RenderTargetView* rtv[8] = { };
      ID3D11DepthStencilView* dsv = nullptr;

      if (g_d3d)
        g_d3d->OMGetRenderTargets(8, rtv, &dsv);
      bool targets = true;

      for (uint32_t i = 0; i < 9u; i++) {
        ID3D11View* view = i < 8u ? static_cast<ID3D11View*>(rtv[i]) : dsv;

        if (!view)
          continue;

        ComPtr<ID3D11Resource> res;
        view->GetResource(&res);
        targets = targets && res && dx12EnsureGpuResource(res.Get());
        view->Release();
      }

      if (!targets)
        miss(DmTarget);

      if (ready)
        g_census.ready++;

      return ready;
    }

    void publish() {
      std::vector<std::string> lines;
      char buf[700];
      LARGE_INTEGER freq;
      ::QueryPerformanceFrequency(&freq);
      double scale = double(g_census.draws) / double(std::max<uint64_t>(g_census.timed, 1u));   // 1 when every draw was timed
      auto ms = [&](uint64_t t) { return scale * 1000.0 * double(t) / double(freq.QuadPart); };
      snprintf(buf, sizeof(buf), "binding census frame %llu: %llu draws, %.2f ms in the draw hook (%.1f us per draw): counting %.2f, "
        "tables %.2f, checkDraw %.2f, recording %.2f ms", static_cast<unsigned long long>(g_censusFrame),
        static_cast<unsigned long long>(g_census.draws), ms(g_census.ticks),
        1e6 * double(g_census.ticks) / double(freq.QuadPart) / double(std::max<uint64_t>(g_census.timed, 1u)), ms(g_census.lap[0]),
        ms(g_census.lap[1]), ms(g_census.lap[2]),
        ms(g_census.ticks - g_census.lap[0] - g_census.lap[1] - g_census.lap[2]));
      lines.push_back(buf);

      if (g_census.dispatches) {
        snprintf(buf, sizeof(buf), "  compute: %llu dispatches (%llu indirect, CS bytecode unknown %llu), UAV bindings %llu (without DX12 copy %llu); "
          "their CB / SRV / sampler bindings are counted below", static_cast<unsigned long long>(g_census.dispatches), static_cast<unsigned long long>(g_census.indirect),
          static_cast<unsigned long long>(g_census.csUnknown), static_cast<unsigned long long>(g_census.uavs),
          static_cast<unsigned long long>(g_census.uavMissing));
        lines.push_back(buf);
      }

      for (uint32_t c = 0; c < CatCount; c++) {
        int n = snprintf(buf, sizeof(buf), "  %-7s %7llu bindings, %5zu objects |", CategoryName[c],
          static_cast<unsigned long long>(g_census.refs[c]), g_census.distinct[c].size());

        for (size_t k = 0; k < size_t(BindKind::Count); k++) {
          if (g_census.byKind[c][k])
            n += snprintf(buf + n, sizeof(buf) - n, " %s %llu,", KindName[k], static_cast<unsigned long long>(g_census.byKind[c][k]));
        }

        for (uint32_t m = 0; m < MissCount; m++) {
          if (g_census.missing[c][m])
            n += snprintf(buf + n, sizeof(buf) - n, " MISSING %s %llu,", MissingName[m], static_cast<unsigned long long>(g_census.missing[c][m]));
        }

        if (g_census.made[c])
          n += snprintf(buf + n, sizeof(buf) - n, " (made %llu GPU resources)", static_cast<unsigned long long>(g_census.made[c]));

        if (g_census.read[c])
          snprintf(buf + n, sizeof(buf) - n, " (read back %llu CPU-made buffers)", static_cast<unsigned long long>(g_census.read[c]));

        lines.push_back(buf);
      }

      lines.insert(lines.end(), g_census.samples.begin(), g_census.samples.end());

      if (!g_continuous.load(std::memory_order_relaxed)) {   // checkDraw did not run: "draws on DX12" says what was skipped
        int n = snprintf(buf, sizeof(buf), "  draws for DX12: %llu of %llu ready |", static_cast<unsigned long long>(g_census.ready),
          static_cast<unsigned long long>(g_census.draws));

        for (uint32_t m = 0; m < DmCount; m++) {
          if (g_census.drawMiss[m])
            n += snprintf(buf + n, sizeof(buf) - n, " %s %llu,", DrawMissName[m], static_cast<unsigned long long>(g_census.drawMiss[m]));
        }

        lines.push_back(buf);
      }

      tablesReport(lines, double(g_census.draws) / double(std::max<uint64_t>(g_census.timed, 1u)));
      std::lock_guard lock(g_resultLock);
      g_results = std::move(lines);
    }

  }


  void bindRegister(const void* d3dObject, const void* key, BindKind kind) {
    if (!d3dObject || !key)
      return;

    std::lock_guard lock(g_lock);
    enroll(d3dObject, key, kind);
  }


  bool bindFind(const void* d3dObject, const void*& key, BindKind& kind) {
    std::lock_guard lock(g_lock);
    auto it = g_objects.find(d3dObject);

    if (it == g_objects.end())
      return false;

    key = it->second.key;
    kind = it->second.kind;
    return true;
  }


  void bindRegisterBuffer(void* buffer, const void* view) {
    if (!buffer)
      return;

    std::lock_guard lock(g_lock);
    auto res = static_cast<ID3D11Resource*>(buffer);
    remember(buffer, res, BindKind::StaticBuffer);

    if (view)
      remember(view, res, BindKind::StaticBuffer);
  }


  void bindUnregisterKey(const void* key) {
    std::lock_guard lock(g_goneLock);
    g_gone.push_back(key);
    g_anyGone.store(true, std::memory_order_release);
  }


  void hookBindings(const HookedClass& device) {
    if (device.counts)
      g_frame = &device.counts[FrameSlot];
  }


  // A census of one frame starts: the DX12 side of that frame is cleared and its part of the heap taken
  static void armCensus(uint64_t frame, bool chained) {
    g_armed = true;
    g_censusFrame = frame;
    g_census = Census();
    tablesBegin();
    drawPathBegin(chained);
  }


  // The game is past the census frame: ends that census and, drawing every frame, starts the next one on this very call
  // (starting one frame ahead, as for a single census, would leave every other frame undrawn).
  // True = a census runs on `frame` now
  static bool nextCensus(uint64_t frame, ID3D11DeviceContext* d3d) {
    std::lock_guard lock(g_lock);

    if (!g_reads.empty()) {
      if (d3d != g_readCtx)
        return false;                             // wait for a call on the context that made the copies

      finishReadbacks();
    }

    drawPathEnd(d3d);

    // Only one report in 600 frames when drawing every frame, and one for each compared frame
    bool continuous = g_continuous.load(std::memory_order_relaxed);

    if (!continuous || ++g_contFrames % 600u == 0u || g_compared)
      publish();

    g_armed = false;
    bool asked = g_request.exchange(false);

    if (!continuous) {
      g_compared = false;
      g_gameDraws.off = false;
      return false;
    }

    drawPathCompare(g_compared = asked);

    // A compared frame needs the game's picture too
    g_gameDraws.step(g_noDraw.load(std::memory_order_relaxed) && previewVisible() && !asked, previewShown());

    // Our list of the new frame is opened first: that waits for the GPU to be done with the heap part taken next
    dynamicNoteFrame();
    armCensus(frame, true);
    return true;
  }


  // Clears, copies and dispatches: is this one in a census frame? Drawing every frame, the first of a new frame starts
  // its census like a draw does: the game clears its targets before the first draw, and those clears were lost
  static bool inCensus(ID3D11DeviceContext* d3d) {
    if (!g_frame || !g_armed)
      return false;

    uint64_t frame = *reinterpret_cast<const volatile uint64_t*>(g_frame);

    if (frame > g_censusFrame && g_continuous.load(std::memory_order_relaxed) && !frameStopped())
      return nextCensus(frame, d3d);

    return frame == g_censusFrame;
  }


  bool bindDrawsEveryFrame() {
    return g_continuous.load(std::memory_order_relaxed) && !frameStopped();
  }


  bool bindGameDrawsOff() {
    return g_gameDraws.leftOut();
  }


  void bindCensusDraw(const void* ctx, uint64_t pso, uint32_t slot, const int* desc, uint64_t a3, uint64_t a4) {
    // After a GPU hang nothing can be recorded: the bookkeeping alone cost 7-11 ms a frame
    if (!g_frame || !ctx || frameStopped())
      return;

    uint64_t frame = *reinterpret_cast<const volatile uint64_t*>(g_frame);

    // Idle unless a census was asked for: start on the next frame, finish when the frame number moves on
    if (!g_armed) {
      if (drawPathWaiting()) {
        std::lock_guard lock(g_lock);
        drawPathPoll(field<ID3D11DeviceContext*>(ctx, 8));
      }

      if (!g_request.load(std::memory_order_relaxed))
        return;

      g_request = false;
      armCensus(frame + 1u, false);
      return;
    }

    if (frame < g_censusFrame)
      return;

    if (frame > g_censusFrame && !nextCensus(frame, field<ID3D11DeviceContext*>(ctx, 8)))
      return;

    LARGE_INTEGER t0 = { }, t1 = { }, l0 = { }, l1 = { }, l2 = { };

    std::lock_guard lock(g_lock);
    g_d3d = field<ID3D11DeviceContext*>(ctx, 8);
    watchContext(g_d3d);
    g_census.draws++;

    // shortcut: every-frame drawing times one draw in 16 (a timed draw makes 17 QueryPerformanceCounter calls, estimated
    // 0.4 us of the 3-5 us measured, not yet measured itself); the report scales the sums back. The one-shot census times
    // every draw. The timed ones move on by one each census frame; a draw pattern that repeats every 16 could still alias.
    bool sample = !g_continuous.load(std::memory_order_relaxed) || ((g_census.draws + g_censusFrame) & 15u) == 0u;
    auto stamp = [&](LARGE_INTEGER& t) {
      if (sample)
        ::QueryPerformanceCounter(&t);
    };

    g_census.timed += sample;
    stamp(t0);

    for (uint32_t i = 0; i < 8u; i++)
      count(CatVb, field<const void*>(ctx, VertexBuffers + 8u * i));

    if (auto impl = field<const void*>(ctx, IndexBufferImpl))
      count(CatIb, field<const void*>(impl, 0));

    TableHandles tables[2];
    StageBindings vs;
    stamp(l0);
    uint64_t tablesTicks = 0;

    // Only the slots a shader reads are looked at (about 4 of 14 constant buffers, 4 of 32 resources, 3 of 16 samplers);
    // the others stay empty. All of them when the PSO or its shaders' slots are not known yet.
    DxbcUse use[2];
    bool known = dx12PipelineUse(pso, use[0], use[1]);
    bool build = known;
    // A PSO still being built cannot draw. Its tables would claim every slot, left-over samplers of other draws included
    if (!known && dx12FindPipeline(pso) == DxPso::Ok) {      // may have waited for it: its slots are known now
      build = true;
      known = dx12PipelineUse(pso, use[0], use[1]);
    }

    for (uint32_t s = 0; s < 2u; s++) {
      StageBindings b;

      if (known) {
        b.cbUsed = use[s].cb;
        b.samplerUsed = use[s].sampler;
        b.srvUsed = use[s].srv;
        b.uavUsed = use[s].uav;
      }

      for (uint32_t m = b.cbUsed & 0x3FFFu; m; m &= m - 1u) {
        uint32_t i = std::countr_zero(m);
        count(CatCb, b.cb[i] = field<const void*>(ctx, ConstantBuffers[s] + 8u * i));
      }

      for (uint32_t m = uint32_t(b.srvUsed); m; m &= m - 1u) {
        uint32_t i = std::countr_zero(m);
        count(CatSrv, b.srv[i] = field<const void*>(ctx, ShaderResources[s] + 8u * i));
      }

      for (uint32_t m = b.samplerUsed & 0xFFFFu; m; m &= m - 1u) {
        uint32_t i = std::countr_zero(m);
        count(CatSampler, b.sampler[i] = field<const void*>(ctx, Samplers[s] + 8u * i));
      }

      LARGE_INTEGER a = { }, c = { };
      stamp(a);

      if (build)
        tables[s] = tablesDraw(s, b, sample);   // after count: objects it just registered translate too

      if (!s && slot == 3u)
        vs = b;
      stamp(c);
      tablesTicks += uint64_t(c.QuadPart - a.QuadPart);
    }

    stamp(l1);
    // Drawing every frame, the draw path finds what is missing by itself: checking it here first was the same work twice
    bool ready = g_continuous.load(std::memory_order_relaxed) || checkDraw(ctx, pso);
    stamp(l2);
    drawPathDraw(ctx, g_d3d, ready, pso, slot, desc, a3, a4, tables);

    const uint32_t copies = g_grassDensity.load(std::memory_order_relaxed) - 1u, instances = uint32_t(a3);

    if (copies && slot == 3u && known && (vs.cbUsed & 1u << GrassCb) && desc && desc[0] >= 3 && instances
     && instances <= GrassMaxMatrices && desc[4] > 0 && uint32_t(desc[4]) * (desc[0] == 3 ? 3u : 1u) <= GrassMaxIndices) {
      // Not in the sun's shadow map (square): twice the cost, hardly visible
      const D3D12_VIEWPORT* view = drawPathViewport();

      static std::vector<uint8_t> rows;   // the game's matrices; g_lock
      const void* key;
      BindKind kind;

      if (view && !(view->Width >= 1024.0f && view->Width == view->Height) && bindFind(vs.cb[GrassCb], key, kind)
       && kind == BindKind::DynamicCB && dx12DynamicRead(key, rows, size_t(instances) * 64u)) {
        // One draw a copy, never one with more instances: the pixel shader reads each plant's colour (cb8) by the
        // instance's number, and the game filled only its own
        for (uint32_t copy = 1u; copy <= copies; copy++) {
          const void* extra = grassBuffer(rows, instances, copy);

          if (!extra)
            break;

          vs.cb[GrassCb] = extra;
          tables[0] = tablesDraw(0, vs);
          drawPathDraw(ctx, g_d3d, ready, pso, slot, desc, a3, a4, tables);
          g_grassDraws.fetch_add(1, std::memory_order_relaxed);
        }
      }
    }

    stamp(t1);

    if (sample) {
      g_census.lap[0] += uint64_t(l1.QuadPart - l0.QuadPart) - tablesTicks;
      g_census.lap[1] += tablesTicks;
      g_census.lap[2] += uint64_t(l2.QuadPart - l1.QuadPart);
      g_census.ticks += uint64_t(t1.QuadPart - t0.QuadPart);
    }
  }


  void bindTextureUpdate(ID3D11Resource* res, UINT sub, const D3D11_BOX* box, const void* data, UINT rowPitch) {
    D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;

    if (res && data)
      res->GetType(&dim);

    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D)
      return;

    std::lock_guard lock(g_lock);
    drawPathTexture(res, sub, box, data, rowPitch, false);
  }


  bool bindResolve(ID3D11DeviceContext* d3d, ID3D11Resource* dst, UINT dstSub, ID3D11Resource* src, UINT srcSub, DXGI_FORMAT format) {
    if (!inCensus(d3d))
      return false;

    std::lock_guard lock(g_lock);
    return drawPathResolve(src, srcSub, dst, dstSub, format);
  }


  bool bindCensusClear(const void* ctx, const uint32_t* desc) {
    if (!ctx || !inCensus(field<ID3D11DeviceContext*>(ctx, 8)))
      return false;

    std::lock_guard lock(g_lock);
    return drawPathClear(field<ID3D11DeviceContext*>(ctx, 8), desc);
  }


  bool bindCensusCopy(const void* ctx, const void* dst, int index, const int* rect) {
    if (!ctx || !inCensus(field<ID3D11DeviceContext*>(ctx, 8)))
      return false;

    // FINDINGS (Context clears and copies): the source is the bound target object at ctx+0x20 + index*0x10; target
    // objects keep their impl at +0x60 {+8 resolved texture, +0x10 RTV, +0x18 multisampled}, a format id at +0x28
    const void* src = index >= 0 && index < 4 ? field<const void*>(ctx, 0x20u + 0x10u * uint32_t(index)) : nullptr;
    const void* srcImpl = src ? field<const void*>(src, 0x60) : nullptr;
    const void* dstImpl = dst ? field<const void*>(dst, 0x60) : nullptr;
    std::lock_guard lock(g_lock);

    if (src && dst && field<int32_t>(src, 0x28) != field<int32_t>(dst, 0x28))
      return false;                                             // a format conversion: the game draws it, recorded as that draw

    if (srcImpl && field<int32_t>(srcImpl, 0x18) != 0)
      return false;                                             // a resolve: recorded in bindResolve

    if (!srcImpl || !dstImpl || !rect) {
      drawPathCopy(nullptr, nullptr, nullptr, nullptr);   // counted, not recorded
      return false;
    }

    ComPtr<ID3D11Resource> from, to;

    if (auto rtv = field<ID3D11View*>(srcImpl, 0x10))
      rtv->GetResource(&from);

    if (field<int32_t>(dstImpl, 0x18) == 0) {
      if (auto rtv = field<ID3D11View*>(dstImpl, 0x10))
        rtv->GetResource(&to);
    } else {
      to = field<ID3D11Resource*>(dstImpl, 8);
    }

    return drawPathCopy(field<ID3D11DeviceContext*>(ctx, 8), from.Get(), to.Get(), rect);
  }


  // args: group counts at byte `offset` of this buffer (indirect), else desc {x, y, z}
  static bool bindCensusDispatch(const void* computeCtx, const uint32_t* desc, ID3D11Resource* args = nullptr, uint32_t offset = 0) {
    if (!computeCtx || (!desc && !args))
      return false;

    // The compute context has no state cache: it binds straight to D3D11 (FINDINGS: Hw compute context), so read it back
    auto d3d = field<ID3D11DeviceContext*>(computeCtx, 8);

    if (!d3d || !inCensus(d3d))
      return false;

    ComPtr<ID3D11ComputeShader> cs;
    d3d->CSGetShader(&cs, nullptr, nullptr);
    ID3D11Buffer* cbs[14] = { };
    ID3D11ShaderResourceView* srvs[32] = { };
    ID3D11SamplerState* samplers[16] = { };
    ID3D11UnorderedAccessView* uavs[8] = { };
    d3d->CSGetConstantBuffers(0, 14, cbs);
    d3d->CSGetShaderResources(0, 32, srvs);
    d3d->CSGetSamplers(0, 16, samplers);
    d3d->CSGetUnorderedAccessViews(0, 8, uavs);
    std::lock_guard lock(g_lock);
    g_d3d = d3d;                                  // read-backs of buffers it finds go through this context
    g_census.dispatches++;

    auto bytecode = computeShaderBytecode(cs.Get());

    if (!bytecode)
      g_census.csUnknown++;

    // The objects stay bound while the dispatch runs: the raw pointers outlive our references
    StageBindings b;

    for (uint32_t i = 0; i < 14u; i++) { count(CatCb, b.cb[i] = cbs[i]); if (cbs[i]) cbs[i]->Release(); }
    for (uint32_t i = 0; i < 32u; i++) { count(CatSrv, b.srv[i] = srvs[i]); if (srvs[i]) srvs[i]->Release(); }
    for (uint32_t i = 0; i < 16u; i++) { count(CatSampler, b.sampler[i] = samplers[i]); if (samplers[i]) samplers[i]->Release(); }

    for (uint32_t i = 0; i < 8u; i++) {
      auto u = uavs[i];
      b.uav[i] = u;

      if (!u)
        continue;

      ComPtr<ID3D11Resource> res;
      u->GetResource(&res);
      u->Release();
      g_census.uavs++;

      // Like render targets: a GPU-written resource gets its DX12 copy during the census
      if (!res || !ensureGpu(res.Get()))
        g_census.uavMissing++;
    }

    // Slots left bound by earlier dispatches: samplers would fill their heap, a missing input would skip this one
    if (DxbcUse use; bytecode && dxbcUse(bytecode->data(), bytecode->size(), use)) {
      b.cbUsed = use.cb;
      b.samplerUsed = use.sampler;
      b.srvUsed = use.srv;
      b.uavUsed = use.uav;
    }

    TableHandles tables = tablesDraw(2u, b);

    if (args) {
      g_census.indirect++;
      count(CatVb, args);
      return drawPathDispatch(cs.Get(), bytecode, tables, 0u, 0u, 0u, args, offset);
    }

    return drawPathDispatch(cs.Get(), bytecode, tables, desc[0], desc[1], desc[2], nullptr, 0u);
  }


  namespace {
    // Compute vf29 Dispatch(ctx, {x, y, z, ?, fence*}), vf30 DispatchIndirect(ctx, {args buffer*, byte offset, fence*}),
    // vf18 / vf19 bind a structured buffer (SRV / UAV; both upload it first when the CPU filled it), vf31 / vf32
    // CopyStructureCount(ctx, dst, byte offset, structured buffer)
    constexpr uint32_t SrvSlot = 18u, UavSlot = 19u, DispatchSlot = 29u, IndirectSlot = 30u, CountSlot = 31u, CountArgsSlot = 32u;
    constexpr uint32_t ReadSlot = 9u;
    using DispatchFn = int(__fastcall*)(void* ctx, const uint32_t* desc);
    DispatchFn g_dispatch = nullptr;
    std::atomic<uint64_t> g_dispatchesLeft;

    // Compute vf29 / vf30 flip an optional uint32_t[2]* fence at desc + 0x10 to {1, 0} after submitting to D3D11
    void finishDispatchFence(const void* desc) {
      if (auto fence = desc ? field<volatile long*>(desc, 0x10) : nullptr) {
        ::InterlockedExchange(fence, 1);
        ::InterlockedExchange(fence + 1, 0);
      }
    }

    int __fastcall dispatchHook(void* ctx, const uint32_t* desc) {
      if (ctx) {
        watchContext(field<ID3D11DeviceContext*>(ctx, 8));
        keepContextHooks();
      }

      if (bindCensusDispatch(ctx, desc) && bindGameDrawsOff()) {
        g_dispatchesLeft.fetch_add(1, std::memory_order_relaxed);
        finishDispatchFence(desc);
        return 1;
      }

      return g_dispatch(ctx, desc);
    }

    using ComputeFn = int(__fastcall*)(void* ctx, uint64_t a, uint64_t b, uint64_t c);
    ComputeFn g_compute[CountArgsSlot + 1u] = { };

    // The ID3D11Buffer* of a Hw buffer: its impl at `at` starts with it
    ID3D11Resource* bufferOf(uint64_t hw, size_t at) {
      auto impl = hw ? field<const void*>(hw, at) : nullptr;
      return impl ? field<ID3D11Resource*>(impl, 0) : nullptr;
    }

    // A structured buffer {+0 state, 1 = filled by the CPU, +0x10 mode 2 = has a CPU copy, +0x14 * +0x18 = size, +0x38 impl
    // {buffer, SRV, ..., +0x30 CPU copy}}, before the game uploads it
    // shortcut: only seen while recording; an upload between two single censuses is missed (every-frame drawing sees all)
    void computeUpload(void* ctx, uint64_t hw) {
      ID3D11Resource* buffer = bufferOf(hw, 0x38);

      if (!buffer || field<int32_t>(hw, 0x10) != 2 || field<int32_t>(hw, 0) != 1)
        return;

      auto impl = field<const void*>(hw, 0x38);
      const void* key;
      BindKind kind;

      // Draws read this one from the ring
      if (bindFind(field<const void*>(impl, 8), key, kind) && kind == BindKind::Structured)
        return dynamicStructured(reinterpret_cast<const void*>(hw));

      auto d3d = field<ID3D11DeviceContext*>(ctx, 8);

      if (!d3d || !inCensus(d3d))
        return;

      std::lock_guard lock(g_lock);

      if (dx12EnsureGpuResource(buffer)) {
        drawPathFill(buffer, field<const void*>(impl, 0x30), uint32_t(field<int32_t>(hw, 0x14)) * uint32_t(field<int32_t>(hw, 0x18)));

        if (auto srv = field<const void*>(impl, 8))   // not the read-back mirror made at first sight: it would go stale
          remember(srv, buffer, BindKind::GpuResource);
      }
    }

    int __fastcall srvHook(void* ctx, uint64_t slot, uint64_t hw, uint64_t a3) {
      computeUpload(ctx, hw);
      return g_compute[SrvSlot](ctx, slot, hw, a3);
    }

    int __fastcall uavHook(void* ctx, uint64_t slot, uint64_t hw, uint64_t a3) {
      computeUpload(ctx, hw);

      // Append (2) / counter (3) view: binding it sets the hidden counter, -1 keeps it
      if (ID3D11Resource* buffer = bufferOf(hw, 0x38); buffer && field<uint32_t>(hw, 0x28) - 2u < 2u) {
        if (field<int32_t>(hw, 0x30) == -1) {
          // shortcut: ours then lacks what was counted before we recorded; CopyStructureCount at first sight if this shows
          static std::atomic<bool> logged;

          if (!logged.exchange(true))
            log("append counter kept (-1) by the game: ours starts at 0");
        } else if (auto d3d = field<ID3D11DeviceContext*>(ctx, 8); d3d && inCensus(d3d)) {
          std::lock_guard lock(g_lock);
          g_d3d = d3d;

          if (ensureGpu(buffer))
            drawPathCounterSet(buffer, field<uint32_t>(hw, 0x30));
        }
      }

      return g_compute[UavSlot](ctx, slot, hw, a3);
    }

    int __fastcall indirectHook(void* ctx, uint64_t desc, uint64_t a2, uint64_t a3) {
      if (ctx) {
        watchContext(field<ID3D11DeviceContext*>(ctx, 8));
        keepContextHooks();
      }

      bool ours = false;

      if (desc) {
        if (ID3D11Resource* args = bufferOf(field<uint64_t>(desc, 0), 0x18))
          ours = bindCensusDispatch(ctx, nullptr, args, field<uint32_t>(desc, 8));
      }

      if (ours && bindGameDrawsOff()) {
        g_dispatchesLeft.fetch_add(1, std::memory_order_relaxed);
        finishDispatchFence(reinterpret_cast<const void*>(desc));
        return 1;
      }

      return g_compute[IndirectSlot](ctx, desc, a2, a3);
    }

    // For giving the game its particle counts from DX12: ours are compared with what it reads
    uint32_t     g_countReads = 0, g_countBytes = 0;    // under g_lock, as g_countCompare
    CountCompare g_countCompare;

    // vf9(ctx, void** data, buffer): maps the buffer's read-back twin, impl +0x28
    int __fastcall countReadHook(void* ctx, uint64_t data, uint64_t hw, uint64_t a3) {
      if (ctx) {
        watchContext(field<ID3D11DeviceContext*>(ctx, 8));
        keepContextHooks();
      }

      int result = g_compute[ReadSlot](ctx, data, hw, a3);
      auto impl = result && hw ? field<const void*>(hw, 0x38) : nullptr;
      auto buffer = impl ? field<ID3D11Buffer*>(impl, 0x28) : nullptr;

      if (auto mapped = buffer && data ? field<const uint32_t*>(data, 0) : nullptr) {
        D3D11_BUFFER_DESC desc;
        buffer->GetDesc(&desc);
        CountCompare local;
        drawPathCountCompare(buffer, mapped, desc.ByteWidth, local);
        std::lock_guard lock(g_lock);
        g_countReads++;
        g_countBytes = desc.ByteWidth;
        g_countCompare.compared += local.compared;
        g_countCompare.nonzero += local.nonzero;
        g_countCompare.early += local.early;

        if (local.differ) {
          g_countCompare.differ += local.differ;
          g_countCompare.game = local.game;
          g_countCompare.ours = local.ours;
        }
      }

      return result;
    }

    template <uint32_t Slot, size_t Impl>
    int __fastcall countHook(void* ctx, uint64_t dst, uint64_t offset, uint64_t hw) {
      ID3D11Resource* to = bufferOf(dst, Impl);
      ID3D11Resource* from = bufferOf(hw, 0x38);

      if (auto d3d = field<ID3D11DeviceContext*>(ctx, 8); to && from && d3d && inCensus(d3d)) {
        std::lock_guard lock(g_lock);
        g_d3d = d3d;
        count(CatVb, to);
        drawPathCounterCopy(to, uint32_t(offset), from);
      }

      return g_compute[Slot](ctx, dst, offset, hw);
    }
  }


  void hookDispatch(HookedClass& compute) {
    if (!compute.original || compute.vtable.count <= CountArgsSlot)
      return;

    g_dispatch = reinterpret_cast<DispatchFn>(compute.original[DispatchSlot]);
    patchSlot(compute, DispatchSlot, reinterpret_cast<void*>(&dispatchHook));

    const std::pair<uint32_t, ComputeFn> hooks[] = { { SrvSlot, &srvHook }, { UavSlot, &uavHook }, { IndirectSlot, &indirectHook },
      { CountSlot, &countHook<CountSlot, 0x38> }, { CountArgsSlot, &countHook<CountArgsSlot, 0x18> }, { ReadSlot, &countReadHook } };

    for (auto [slot, hook] : hooks) {
      g_compute[slot] = reinterpret_cast<ComputeFn>(compute.original[slot]);
      patchSlot(compute, slot, reinterpret_cast<void*>(hook));
    }

    log("typed hooks: Compute vf29 / vf30 (dispatch), vf18 / vf19 (structured buffers), vf31 / vf32 (append counters)");
  }


  void reportBindings(uint32_t seconds) {
    {
      std::lock_guard lock(g_lock);
      log("%3us particle counts: %u buffers copied, %u reads (%u bytes) | %u words compared with ours (%u not zero), "
        "%u differ (last: game %u, ours %u), %u reads too early | not dispatched by the game %llu",
        seconds, drawPathCountCopies(), g_countReads, g_countBytes, g_countCompare.compared, g_countCompare.nonzero,
        g_countCompare.differ, g_countCompare.game, g_countCompare.ours, g_countCompare.early,
        static_cast<unsigned long long>(g_dispatchesLeft.exchange(0)));
      g_countReads = 0;
      g_countCompare = { };
    }

    // A census stalls the render thread for a frame: one at 30 s, then only when nier_engine\census exists (deleted here).
    // It also makes the DX12 copies of new render targets, so after a new area ask twice: the second one is right
    if (seconds == 30u || (!engineDir().empty() && ::DeleteFileW((engineDir() + L"census").c_str())))
      g_request = true;

    // Drawing every frame to see what it costs: on while the file nier_engine\continuous exists (never deleted here)
    bool continuous = !engineDir().empty() && ::GetFileAttributesW((engineDir() + L"continuous").c_str()) != INVALID_FILE_ATTRIBUTES;

    if (continuous != g_continuous.load(std::memory_order_relaxed)) {
      g_continuous = continuous;
      drawPathCompare(!continuous);
      g_request = continuous;
      log("engine: drawing every frame is %s", continuous ? "ON" : "off");
    }

    readGrassDensity();
    occlusionReport(seconds);

    if (uint64_t n = g_grassDraws.exchange(0))
      log("%3us extra grass: %llu draws", seconds, static_cast<unsigned long long>(n));

    bool noDraw = !engineDir().empty() && ::GetFileAttributesW((engineDir() + L"nodraw").c_str()) != INVALID_FILE_ATTRIBUTES;

    if (g_noDraw.exchange(noDraw) != noDraw)
      log("engine: the game's own draws are %s", noDraw ? "left out while our picture is on screen" : "ON");

    // Our picture in its own window: while nier_engine\preview exists too
    previewSet(continuous && ::GetFileAttributesW((engineDir() + L"preview").c_str()) != INVALID_FILE_ATTRIBUTES);

    std::vector<std::string> lines;
    {
      std::lock_guard lock(g_resultLock);
      lines.swap(g_results);
    }

    for (const auto& l : lines)
      log("%s", l.c_str());

    drawPathReport();
  }

}
