#include "dx12.h"
#include "dxbc.h"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bindings.h"
#include "texpack.h"
#include "tables.h"
#include "dds.h"
#include "frame.h"
#include "srvdesc.h"
#include "log.h"
#include "watch.h"

using Microsoft::WRL::ComPtr;

namespace nier {

  namespace {

    // Live mirrored resources stop here (safety cap; released resources give their memory back)
    constexpr uint64_t MirrorBudget = 6ull << 30;
    constexpr size_t   BatchJobs = 32u;

    // What a mirror stands for: a Hw texture object, or the impl block of a Hw vertex / index buffer
    enum Kind : uint32_t { KindTexture = 0, KindBuffer = 1, KindCount = 2 };
    const char* const KindName[KindCount] = { "textures", "buffers" };

    struct Job {
      Kind                 kind = KindTexture;
      const void*          key = nullptr;
      uint64_t             ticket = 0;     // matches g_live[kind][key] while the game's resource still exists
      std::vector<uint8_t> data;           // DDS file (textures) or raw contents (buffers), copied from the game
      bool                 srgb = false;
      bool                 hd = false;     // data is our HD texture: it follows the game's own copy
    };

    struct Mirror {
      ComPtr<ID3D12Resource> resource;
      uint64_t               bytes = 0;
    };

    struct Counters {
      std::atomic<uint64_t> mirrored, skipped, failed, released, bytes;
    };

    std::mutex                  g_lock;
    std::condition_variable     g_wake, g_psoWake, g_hdWake;
    std::condition_variable     g_landed;                  // g_lock: a batch of copies is done
    uint64_t                    g_doneTicket = 0;          // g_lock: jobs up to this one are done or failed (first in, first out)
    std::deque<Job>             g_jobs;
    std::deque<Job>             g_hdJobs;                  // g_lock: textures copied, to look up in our pack
    std::deque<PipelineJob>     g_pipelineJobs;
    std::once_flag              g_start;

    Counters                    g_count[KindCount];
    std::atomic<uint64_t>       g_queuedBytes;
    std::atomic<bool>           g_broken;

    ComPtr<ID3D12Device>              g_device;
    ComPtr<ID3D12CommandQueue>        g_queue;
    ComPtr<ID3D12CommandAllocator>    g_allocator;
    ComPtr<ID3D12GraphicsCommandList> g_list;
    ComPtr<ID3D12Fence>               g_fence;
    HANDLE                            g_fenceEvent = nullptr;
    uint64_t                          g_fenceValue = 0;
    ComPtr<ID3D12RootSignature>       g_rootSignature, g_computeRoot;
    std::atomic<bool>                 g_computeRootReady{ false };
    std::mutex                        g_csLock;
    std::unordered_map<std::shared_ptr<const std::vector<uint8_t>>, ComPtr<ID3D12PipelineState>> g_csPsos;   // DXBC -> PSO (null = failed)
    std::atomic<uint64_t>             g_csOk, g_csFailed;

    std::atomic<uint64_t>             g_psoOk, g_psoFailed;
    std::mutex                        g_psoLock;
    // null = failed. shortcut: kept for the whole run (hundreds to a few thousand); free per area if memory gets tight
    using ShaderCode = std::shared_ptr<const std::vector<uint8_t>>;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> g_psos;
    std::unordered_map<uint64_t, std::pair<ShaderCode, ShaderCode>> g_psoCode;   // same lock, for hangDump
    std::unordered_map<uint64_t, std::pair<DxbcUse, DxbcUse>> g_psoUse;   // under g_psoLock too: VS and PS slots
    std::unordered_set<uint64_t>      g_psoQueued;         // g_psoLock: asked for, not built yet
    std::condition_variable           g_psoLanded;         // g_psoLock
    std::atomic<uint32_t>             g_psoLogged;
    std::atomic<uint32_t>             g_hdTextures;        // textures of the game we put ours in place of

    // The game draws an object in the frame it creates it; without our copy the draw would leave a hole (a black flash).
    // So a draw waits for it, up to this long a frame
    constexpr int64_t                 WaitBudgetUs = 30000;
    std::atomic<int64_t>              g_waitedUs;          // this frame
    std::atomic<uint64_t>             g_waits, g_waitsLate, g_waitTotalUs;   // g_waitsLate is never reset

    // `lock` holds what `done` reads
    template<typename Done>
    void waitLanded(std::condition_variable& cv, std::unique_lock<std::mutex>& lock, Done done) {
      auto start = std::chrono::steady_clock::now();
      int64_t left = WaitBudgetUs - g_waitedUs.load(std::memory_order_relaxed);

      if (left <= 0 || !cv.wait_for(lock, std::chrono::microseconds(left), done))
        g_waitsLate.fetch_add(1, std::memory_order_relaxed);

      int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
      g_waitedUs.fetch_add(us, std::memory_order_relaxed);
      g_waitTotalUs.fetch_add(uint64_t(us), std::memory_order_relaxed);
      g_waits.fetch_add(1, std::memory_order_relaxed);
    }

    // Dynamic upload ring: RingFrames segments of RingSegment bytes
    constexpr uint64_t RingSegment = 64ull << 20;

    ComPtr<ID3D12Resource>                        g_ring;
    uint8_t*                                      g_ringCpu = nullptr;
    std::atomic<bool>                             g_ringReady;
    // Current frame << 32 | bytes used in its segment, one atomic: a write that races a frame change still gets a
    // matching (segment, offset) pair. shortcut: 4 GB of writes in one frame would carry into the frame bits.
    std::atomic<uint64_t>                         g_ringPos;
    std::atomic<uint64_t>                         g_dynLate;      // writes that finished after their frame ended
    std::mutex                                    g_dynamicLock;
    std::unordered_map<const void*, DynamicVersion> g_dynamicLatest;   // g_dynamicLock
    std::atomic<uint64_t>                         g_dynRewritten;
    std::atomic<uint64_t>                         g_dynWrites, g_dynBytes, g_dynOverflow, g_dynEarly, g_dynTicks;
    std::atomic<uint64_t>                         g_dynFrames, g_dynPeak;

    // GPU-made resources, keyed by the game's ID3D11Resource*
    struct GpuResource {
      ComPtr<ID3D12Resource> resource;
      uint64_t               bytes = 0;
      uint64_t               descHash = 0;      // the D3D11 desc it was made from (a reused pointer is remade)
    };

    std::mutex                                    g_gpuLock;
    std::unordered_map<const void*, GpuResource>  g_gpu;
    std::atomic<uint64_t>                         g_gpuTextures, g_gpuBuffers, g_gpuBytes, g_gpuFailed, g_gpuReleased;
    constexpr GUID GpuWatchId = { 0x6b1c2f3e, 0x4a7d, 0x4e21, { 0x9d, 0x31, 0x5c, 0x0a, 0x77, 0x18, 0xe2, 0x41 } };
    std::atomic<uint32_t>                         g_gpuLogged;

    template<typename T> uint64_t hashOf(const T& v) {
      uint64_t h = 0xCBF29CE484222325ull;
      auto b = reinterpret_cast<const uint8_t*>(&v);

      for (size_t i = 0; i < sizeof(T); i++)
        h = (h ^ b[i]) * 0x100000001B3ull;

      return h;
    }

    D3D12_RESOURCE_FLAGS flagsFor(UINT bind) {
      D3D12_RESOURCE_FLAGS f = D3D12_RESOURCE_FLAG_NONE;

      if (bind & D3D11_BIND_RENDER_TARGET)
        f |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

      if (bind & D3D11_BIND_DEPTH_STENCIL) {
        f |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

        if (!(bind & D3D11_BIND_SHADER_RESOURCE))
          f |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
      }

      if (bind & D3D11_BIND_UNORDERED_ACCESS)
        f |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

      return f;
    }

    // D3D11 resource -> D3D12 resource desc (+ hash of the D3D11 desc); false for types we do not make
    bool describe(ID3D11Resource* res, D3D12_RESOURCE_DESC& rd, uint64_t& hash, bool& buffer, UINT& bind) {
      D3D11_RESOURCE_DIMENSION dim;
      res->GetType(&dim);
      rd = { };
      rd.SampleDesc.Count = 1;
      buffer = false;

      switch (dim) {
        case D3D11_RESOURCE_DIMENSION_BUFFER: {
          ComPtr<ID3D11Buffer> b;
          if (FAILED(res->QueryInterface(IID_PPV_ARGS(&b)))) return false;
          D3D11_BUFFER_DESC d;
          b->GetDesc(&d);
          rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
          rd.Width = (uint64_t(d.ByteWidth) + 255u) & ~uint64_t(255u);
          rd.Height = 1;
          rd.DepthOrArraySize = 1;
          rd.MipLevels = 1;
          rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
          rd.Flags = flagsFor(d.BindFlags & D3D11_BIND_UNORDERED_ACCESS);
          hash = hashOf(d);
          bind = d.BindFlags;
          buffer = true;
          return true;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
          ComPtr<ID3D11Texture1D> t;
          if (FAILED(res->QueryInterface(IID_PPV_ARGS(&t)))) return false;
          D3D11_TEXTURE1D_DESC d;
          t->GetDesc(&d);
          rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
          rd.Width = d.Width;
          rd.Height = 1;
          rd.DepthOrArraySize = UINT16(d.ArraySize);
          rd.MipLevels = UINT16(d.MipLevels);
          rd.Format = d.Format;
          rd.Flags = flagsFor(d.BindFlags);
          hash = hashOf(d);
          bind = d.BindFlags;
          return true;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
          ComPtr<ID3D11Texture2D> t;
          if (FAILED(res->QueryInterface(IID_PPV_ARGS(&t)))) return false;
          D3D11_TEXTURE2D_DESC d;
          t->GetDesc(&d);
          rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
          rd.Width = d.Width;
          rd.Height = d.Height;
          rd.DepthOrArraySize = UINT16(d.ArraySize);
          rd.MipLevels = UINT16(d.MipLevels);
          rd.Format = d.Format;
          rd.SampleDesc.Count = d.SampleDesc.Count;   // quality 0: a vendor's D3D11 levels need not exist here, and our PSOs say 0
          rd.Flags = flagsFor(d.BindFlags);
          hash = hashOf(d);
          bind = d.BindFlags;
          return true;
        }
        case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
          ComPtr<ID3D11Texture3D> t;
          if (FAILED(res->QueryInterface(IID_PPV_ARGS(&t)))) return false;
          D3D11_TEXTURE3D_DESC d;
          t->GetDesc(&d);
          rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
          rd.Width = d.Width;
          rd.Height = d.Height;
          rd.DepthOrArraySize = UINT16(d.Depth);
          rd.MipLevels = UINT16(d.MipLevels);
          rd.Format = d.Format;
          rd.Flags = flagsFor(d.BindFlags);
          hash = hashOf(d);
          bind = d.BindFlags;
          return true;
        }
        default:
          return false;
      }
    }

    // Guarded by g_lock: game resource -> DX12 copy, and -> ticket of its newest job
    std::unordered_map<const void*, Mirror>   g_mirrors[KindCount];
    std::unordered_map<const void*, uint64_t> g_live[KindCount];
    uint64_t                                  g_nextTicket = 0;

    uint64_t liveBytes() {
      return g_count[KindTexture].bytes.load(std::memory_order_relaxed) + g_count[KindBuffer].bytes.load(std::memory_order_relaxed);
    }

    D3D12_RESOURCE_DESC bufferDesc(uint64_t bytes) {
      D3D12_RESOURCE_DESC bd = { };
      bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      bd.Width = bytes;
      bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
      bd.SampleDesc.Count = 1;
      bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      return bd;
    }

    // After a GPU hang: nier_engine\hang\ gets the shaders of the draws that may hang (<pso>.vs / .ps) and what the
    // first 16 of them had in their constant buffers (<draw>.<vs|ps>.b<slot>)
    void hangDump(const std::vector<FrameNote>& notes, uint32_t finished, uint32_t started) {
      const std::wstring dir = engineDir() + L"hang\\";
      ::CreateDirectoryW(dir.c_str(), nullptr);
      uint32_t files = 0;

      auto save = [&](const std::wstring& name, const void* data, size_t size) {
        FILE* f = nullptr;

        if (!_wfopen_s(&f, (dir + name).c_str(), L"wb") && f) {
          files += fwrite(data, 1, size, f) == size;
          fclose(f);
        }
      };

      for (size_t i = finished; i < notes.size() && i <= started; i++) {
        const FrameNote& n = notes[i];

        if (n.kind == FrameNoteDispatch)
          continue;

        wchar_t pso[20];
        swprintf_s(pso, L"%llX", static_cast<unsigned long long>(n.pso));
        std::lock_guard lock(g_psoLock);

        if (auto it = g_psoCode.find(n.pso); it != g_psoCode.end()) {
          if (auto& vs = it->second.first)
            save(std::wstring(pso) + L".vs", vs->data(), vs->size());

          if (auto& ps = it->second.second)
            save(std::wstring(pso) + L".ps", ps->data(), ps->size());
        }

        for (uint32_t s = 0; s < 2u && i < finished + 16u; s++) {
          for (auto& cb : tablesCbs(n.cbvs[s])) {
            const wchar_t* stage = s ? L".ps.b" : L".vs.b";
            const std::wstring name = std::to_wstring(i) + stage + std::to_wstring(cb.slot);

            // Only the ring can be read by the CPU; an empty file is a missing buffer, ".gpu" a static one
            if (cb.resource && cb.resource == g_ring.Get())
              save(name, g_ringCpu + cb.offset, size_t(cb.size));
            else
              save(cb.resource ? name + L".gpu" : name, "", 0);
          }
        }
      }

      log("  %u files saved in nier_engine\\hang", files);
    }

    bool createDevice() {
      ComPtr<IDXGIFactory6> factory;
      ComPtr<IDXGIAdapter1> adapter;

      if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))
       || FAILED(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter))))
        return false;

      frameTraceHangs();
      g_hangDump = hangDump;

      if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_device))))
        return false;

      DXGI_ADAPTER_DESC1 desc = { };
      adapter->GetDesc1(&desc);
      char name[128] = { };
      ::WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);

      D3D12_COMMAND_QUEUE_DESC qd = { };
      qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;

      if (FAILED(g_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)))
       || FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&g_allocator)))
       || FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, g_allocator.Get(), nullptr, IID_PPV_ARGS(&g_list)))
       || FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))))
        return false;

      g_list->Close();
      g_fenceEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
      log("dx12: device on %s (%llu MB VRAM), copy queue ready", name,
        static_cast<unsigned long long>(desc.DedicatedVideoMemory >> 20));
      return true;
    }

    // Upload memory of the current batch: making a buffer per job took longer than the copies. What does not fit gets its own
    constexpr uint64_t     StageBytes = 64ull << 20;
    ComPtr<ID3D12Resource> g_stage;          // worker thread only, like the next two
    uint8_t*               g_stageCpu = nullptr;
    uint64_t               g_stageUsed = 0;  // back to 0 each batch: the one before it has left the GPU

    uint8_t* stage(uint64_t bytes, ComPtr<ID3D12Resource>& upload, uint64_t& offset) {
      D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_UPLOAD };
      void* p = nullptr;
      auto make = [&](uint64_t size, ComPtr<ID3D12Resource>& out) {
        D3D12_RESOURCE_DESC bd = bufferDesc(size);
        return SUCCEEDED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
          nullptr, IID_PPV_ARGS(&out))) && SUCCEEDED(out->Map(0, nullptr, &p));
      };

      if (!g_stageCpu && make(StageBytes, g_stage))
        g_stageCpu = static_cast<uint8_t*>(p);

      if (g_stageCpu && bytes <= StageBytes - g_stageUsed) {
        offset = g_stageUsed;
        g_stageUsed = std::min(StageBytes, (offset + bytes + 511u) & ~uint64_t(511u));   // texture data starts at 512s
        upload = g_stage;
        return g_stageCpu + offset;
      }

      offset = 0;
      return make(bytes, upload) ? static_cast<uint8_t*>(p) : nullptr;
    }

    // Records the copy of one texture job; false = skipped / failed (counted)
    bool recordTexture(Job& job, ComPtr<ID3D12Resource>& texture, ComPtr<ID3D12Resource>& upload, uint64_t& bytes) {
      DdsInfo info;

      if (!parseDds(job.data, info)) {
        static int logged = 0;   // worker thread only
        uint32_t h[8] = { };     // pixel format: size, flags, fourCC, bits, four masks

        if (job.data.size() >= 128u && logged++ < 8) {
          std::memcpy(h, &job.data[76], sizeof(h));
          log("dx12: texture left out, unknown DDS: flags %X fourCC %X bits %u masks %X %X %X %X", h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
        }

        g_count[KindTexture].skipped.fetch_add(1, std::memory_order_relaxed);
        return false;
      }

      D3D12_RESOURCE_DESC rd = { };
      rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
      rd.Width = info.width;
      rd.Height = info.height;
      rd.DepthOrArraySize = UINT16(info.faces);
      rd.MipLevels = UINT16(info.mips);
      rd.Format = job.srgb ? srgbOf(info.format) : info.format;
      rd.SampleDesc.Count = 1;

      UINT subresources = info.mips * info.faces;
      std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subresources);
      std::vector<UINT> rowCount(subresources);
      std::vector<UINT64> rowSize(subresources);
      UINT64 uploadBytes = 0;
      g_device->GetCopyableFootprints(&rd, 0, subresources, 0, fp.data(), rowCount.data(), rowSize.data(), &uploadBytes);

      D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
      uint8_t* mapped = nullptr;
      uint64_t start = 0;

      if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&texture)))
       || !(mapped = stage(uploadBytes, upload, start))) {
        g_count[KindTexture].failed.fetch_add(1, std::memory_order_relaxed);
        return false;
      }

      // DDS order: face 0 mips 0..n, face 1 mips 0..n, ...
      size_t src = info.dataOffset;
      bool ok = true;

      for (UINT face = 0; face < info.faces && ok; face++) {
        for (UINT mip = 0; mip < info.mips; mip++) {
          UINT sub = face * info.mips + mip;
          uint32_t rowBytes, rows;
          mipLayout(info, mip, rowBytes, rows);

          if (src + size_t(rowBytes) * rows > job.data.size()) {
            ok = false;
            break;
          }

          for (uint32_t r = 0; r < rows; r++)
            std::memcpy(mapped + fp[sub].Offset + size_t(r) * fp[sub].Footprint.RowPitch, &job.data[src + size_t(r) * rowBytes], rowBytes);

          src += size_t(rowBytes) * rows;
        }
      }

      if (!ok) {
        g_count[KindTexture].failed.fetch_add(1, std::memory_order_relaxed);
        return false;
      }

      for (UINT sub = 0; sub < subresources; sub++) {
        D3D12_TEXTURE_COPY_LOCATION dst = { texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
        dst.SubresourceIndex = sub;
        D3D12_TEXTURE_COPY_LOCATION from = { upload.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
        from.PlacedFootprint = fp[sub];
        from.PlacedFootprint.Offset += start;
        g_list->CopyTextureRegion(&dst, 0, 0, 0, &from, nullptr);
      }

      bytes = g_device->GetResourceAllocationInfo(0, 1, &rd).SizeInBytes;
      return true;
    }

    // Records the copy of one buffer job (static vertex / index data)
    bool recordBuffer(Job& job, ComPtr<ID3D12Resource>& buffer, ComPtr<ID3D12Resource>& upload, uint64_t& bytes) {
      uint64_t size = (uint64_t(job.data.size()) + 255u) & ~uint64_t(255u);
      D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_DEFAULT };
      D3D12_RESOURCE_DESC bd = bufferDesc(size);
      uint8_t* mapped = nullptr;
      uint64_t start = 0;

      if (job.data.empty()
       || FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&buffer)))
       || !(mapped = stage(size, upload, start))) {
        g_count[KindBuffer].failed.fetch_add(1, std::memory_order_relaxed);
        return false;
      }

      std::memcpy(mapped, job.data.data(), job.data.size());
      g_list->CopyBufferRegion(buffer.Get(), 0, upload.Get(), start, job.data.size());
      bytes = g_device->GetResourceAllocationInfo(0, 1, &bd).SizeInBytes;
      return true;
    }

    // g_lock held
    void keepMirror(Kind kind, const void* key, Mirror mirror) {
      Mirror& slot = g_mirrors[kind][key];
      frameRetire(std::move(slot.resource));
      g_count[kind].bytes.fetch_sub(slot.bytes, std::memory_order_relaxed);
      g_count[kind].bytes.fetch_add(mirror.bytes, std::memory_order_relaxed);
      slot = std::move(mirror);
      g_copyVersion++;
      g_count[kind].mirrored.fetch_add(1, std::memory_order_relaxed);
    }

    // Uploads a batch: one copy command list, one fence wait
    void uploadBatch(std::vector<Job>& batch) {
      struct Made { Kind kind; const void* key; uint64_t ticket; Mirror mirror; };
      std::vector<ComPtr<ID3D12Resource>> uploads;
      std::vector<Made> made;

      g_allocator->Reset();
      g_list->Reset(g_allocator.Get(), nullptr);
      g_stageUsed = 0;

      for (auto& job : batch) {
        ComPtr<ID3D12Resource> resource, upload;
        uint64_t bytes = 0;
        bool ok = job.kind == KindTexture ? recordTexture(job, resource, upload, bytes) : recordBuffer(job, resource, upload, bytes);

        if (!ok)
          continue;

        uploads.push_back(std::move(upload));
        made.push_back({ job.kind, job.key, job.ticket, { std::move(resource), bytes } });
      }

      g_list->Close();

      if (!made.empty()) {
        ID3D12CommandList* lists[] = { g_list.Get() };
        g_queue->ExecuteCommandLists(1, lists);
      }

      g_queue->Signal(g_fence.Get(), ++g_fenceValue);
      g_fence->SetEventOnCompletion(g_fenceValue, g_fenceEvent);

      // Worker thread, so the game keeps running; the log says where a stall is
      for (uint32_t waited = 0; ::WaitForSingleObject(g_fenceEvent, 5000) == WAIT_TIMEOUT; ) {
        if (waited++ < 3)
          log("dx12: copy queue waited %u s for fence %llu (completed %llu, device removed reason %08X)", 5u * waited,
            static_cast<unsigned long long>(g_fenceValue), static_cast<unsigned long long>(g_fence->GetCompletedValue()),
            uint32_t(g_device->GetDeviceRemovedReason()));
      }

      // Keep a copy only if the game's resource still exists (it may have been released while the copy ran)
      std::lock_guard lock(g_lock);

      for (auto& m : made) {
        auto live = g_live[m.kind].find(m.key);

        if (live != g_live[m.kind].end() && live->second == m.ticket)
          keepMirror(m.kind, m.key, std::move(m.mirror));
      }

      for (auto& job : batch) {
        g_doneTicket = std::max(g_doneTicket, job.ticket);        // an HD job comes back with its old ticket

        if (job.kind == KindTexture && !job.hd && !engineDir().empty())
          g_hdJobs.push_back(std::move(job));
      }

      g_landed.notify_all();
      g_hdWake.notify_one();
    }

    // Why a PSO failed, from the shaders' signatures: VS inputs the layout lacks, PS inputs no VS output matches
    // (D3D12 checks this linkage when it builds the PSO; D3D11 / DXVK let it through)
    void logLinkage(const PipelineJob& job, const std::vector<D3D12_INPUT_ELEMENT_DESC>& layout) {
      DxbcSigElement vsIn[32], vsOut[32], psIn[32];
      size_t nIn = dxbcSignature(job.vs->data(), job.vs->size(), "ISGN", vsIn, 32);
      size_t nOut = dxbcSignature(job.vs->data(), job.vs->size(), "OSGN", vsOut, 32);
      size_t nPs = job.ps ? dxbcSignature(job.ps->data(), job.ps->size(), "ISGN", psIn, 32) : 0u;
      char line[900];
      int len = snprintf(line, sizeof(line), "    linkage: VS in %zu, VS out %zu, PS in %zu |", nIn, nOut, nPs);
      auto add = [&](const char* what, const DxbcSigElement& e) {
        if (len < int(sizeof(line)) - 64)
          len += snprintf(line + len, sizeof(line) - len, " %s %s%u r%u m%X;", what, e.name, e.index, e.reg, e.mask);
      };

      for (size_t i = 0; i < nIn && i < 32u; i++) {
        bool found = vsIn[i].systemValue != 0u;   // SV_VertexID / SV_InstanceID come from the input assembler itself

        for (const auto& l : layout)
          found = found || (!_stricmp(l.SemanticName, vsIn[i].name) && l.SemanticIndex == vsIn[i].index);

        if (!found)
          add("layout lacks VS input", vsIn[i]);
      }

      for (size_t i = 0; i < nPs && i < 32u; i++) {
        bool found = false, sameReg = false;

        if (psIn[i].systemValue > 1u)
          continue;                               // SV_IsFrontFace, SV_SampleIndex, ...: made by the rasterizer

        for (size_t o = 0; o < nOut && o < 32u; o++) {
          if (!_stricmp(vsOut[o].name, psIn[i].name) && vsOut[o].index == psIn[i].index) {
            found = true;
            sameReg = vsOut[o].reg == psIn[i].reg;
          }
        }

        if (!found)
          add("no VS output for PS input", psIn[i]);
        else if (!sameReg)
          add("PS input in another register than VS output", psIn[i]);
      }

      log("%s", line);
    }

    // Builds a PSO from the game's own shaders with neutral fixed-function state; the real blend / raster /
    // depth states and target formats come with the draw path (stage 3). Only the result is kept for now.
    void buildPipeline(const PipelineJob& job) {
      std::vector<D3D12_INPUT_ELEMENT_DESC> layout;

      if (job.elements) {
        for (const auto& e : *job.elements) {
          layout.push_back({ e.semantic, e.semanticIndex, DXGI_FORMAT(e.format), e.slot, e.offset,
            D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
        }
      }

      // VS inputs the game's layout lacks read zero in D3D11; D3D12 refuses the PSO. Feed them from slot 15, which
      // never has a vertex buffer bound, so they read zero too.
      DxbcSigElement vsIn[32];
      size_t nIn = dxbcSignature(job.vs->data(), job.vs->size(), "ISGN", vsIn, 32);
      UINT dummyOffset = 0;

      for (size_t i = 0; i < nIn && i < 32u; i++) {
        bool found = vsIn[i].systemValue != 0u;

        for (const auto& l : layout)
          found = found || (!_stricmp(l.SemanticName, vsIn[i].name) && l.SemanticIndex == vsIn[i].index);

        if (found || !vsIn[i].mask)
          continue;

        static const DXGI_FORMAT formats[3][4] = {
          { DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT },
          { DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT },
          { DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT,
            DXGI_FORMAT_R32G32B32A32_FLOAT } };
        uint32_t type = vsIn[i].componentType >= 1u && vsIn[i].componentType <= 3u ? vsIn[i].componentType - 1u : 2u;
        uint32_t count = vsIn[i].mask & 8u ? 4u : vsIn[i].mask & 4u ? 3u : vsIn[i].mask & 2u ? 2u : 1u;
        layout.push_back({ vsIn[i].name, vsIn[i].index, formats[type][count - 1u], 15u, dummyOffset,
          D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 });
        dummyOffset += 16u;
      }

      D3D12_GRAPHICS_PIPELINE_STATE_DESC d = { };
      d.pRootSignature = g_rootSignature.Get();
      d.VS = { job.vs->data(), job.vs->size() };

      if (job.ps)
        d.PS = { job.ps->data(), job.ps->size() };

      if (job.fixed) {
        const FixedState& f = *job.fixed;
        d.BlendState = f.blend;
        d.SampleMask = f.sampleMask;
        d.RasterizerState = f.raster;
        d.DepthStencilState = f.depth;
        d.InputLayout = { layout.data(), UINT(layout.size()) };
        d.PrimitiveTopologyType = job.topology;
        d.NumRenderTargets = f.numRenderTargets;

        for (uint32_t i = 0; i < 8u; i++)
          d.RTVFormats[i] = DXGI_FORMAT(f.rtvFormats[i]);

        d.DSVFormat = DXGI_FORMAT(f.dsvFormat);
        d.SampleDesc.Count = f.sampleCount ? f.sampleCount : 1u;
      } else {
      for (auto& rt : d.BlendState.RenderTarget) {
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      }

      d.SampleMask = UINT_MAX;
      d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      d.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
      d.RasterizerState.DepthClipEnable = TRUE;
      d.DepthStencilState.DepthEnable = TRUE;
      d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
      d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
      d.DepthStencilState.StencilReadMask = d.DepthStencilState.StencilWriteMask = 0xFF;
      d.DepthStencilState.FrontFace = d.DepthStencilState.BackFace = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };
      d.InputLayout = { layout.data(), UINT(layout.size()) };
      d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      d.NumRenderTargets = 8;                  // any PS output count fits; formats are placeholders until stage 3
      for (auto& f : d.RTVFormats)
        f = DXGI_FORMAT_R8G8B8A8_UNORM;
      d.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
      d.SampleDesc.Count = 1;
      }

      ComPtr<ID3D12PipelineState> pso;
      HRESULT hr = g_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));

      DxbcUse vsUse, psUse;
      bool known = dxbcUse(job.vs->data(), job.vs->size(), vsUse) && (!job.ps || dxbcUse(job.ps->data(), job.ps->size(), psUse));

      {
        std::lock_guard lock(g_psoLock);
        g_psos[job.key] = SUCCEEDED(hr) ? pso : nullptr;
        g_psoCode[job.key] = { job.vs, job.ps };

        if (known)
          g_psoUse[job.key] = { vsUse, psUse };

        g_psoQueued.erase(job.key);
      }
      g_psoLanded.notify_all();

      if (SUCCEEDED(hr)) {
        g_psoOk.fetch_add(1, std::memory_order_relaxed);
        return;
      }

      g_psoFailed.fetch_add(1, std::memory_order_relaxed);

      if (g_psoLogged.fetch_add(1, std::memory_order_relaxed) < 16u) {
        char elements[512] = { };
        int len = 0;

        for (const auto& e : layout) {
          len += snprintf(elements + len, sizeof(elements) - len, " %s%u:fmt%u:s%u:+%u", e.SemanticName,
            e.SemanticIndex, uint32_t(e.Format), e.InputSlot, e.AlignedByteOffset);

          if (len >= int(sizeof(elements)) - 40)
            break;
        }

        char targets[160] = "neutral states";

        if (job.fixed) {
          const FixedState& f = *job.fixed;
          int n = snprintf(targets, sizeof(targets), "topo %u, %u RT", uint32_t(job.topology), f.numRenderTargets);

          for (uint32_t i = 0; i < f.numRenderTargets && n < int(sizeof(targets)) - 24; i++)
            n += snprintf(targets + n, sizeof(targets) - n, " %u%s", f.rtvFormats[i], f.blend.RenderTarget[i].BlendEnable ? "b" : "");

          snprintf(targets + n, sizeof(targets) - n, ", DSV %u, x%u", f.dsvFormat, f.sampleCount);
        }

        log("dx12 PSO FAILED hr=%08X: VS %zu bytes, PS %zu bytes, %zu elements:%s | %s", uint32_t(hr), job.vs->size(),
          job.ps ? job.ps->size() : size_t(0), layout.size(), elements, targets);
        logLinkage(job, layout);
      }
    }

    bool createRing() {
      D3D12_HEAP_PROPERTIES heap = { };
      heap.Type = D3D12_HEAP_TYPE_UPLOAD;
      D3D12_RESOURCE_DESC rd = { };
      rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      rd.Width = RingSegment * RingFrames;
      rd.Height = 1;
      rd.DepthOrArraySize = 1;
      rd.MipLevels = 1;
      rd.SampleDesc.Count = 1;
      rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      D3D12_RANGE none = { 0, 0 };

      if (FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(&g_ring)))
       || FAILED(g_ring->Map(0, &none, reinterpret_cast<void**>(&g_ringCpu)))) {
        log("dx12: dynamic upload ring FAILED");
        return false;
      }

      log("dx12: dynamic upload ring %llu MB (%u x %llu MB)", static_cast<unsigned long long>((RingSegment * RingFrames) >> 20),
        RingFrames, static_cast<unsigned long long>(RingSegment >> 20));
      g_ringReady = true;
      return true;
    }

    // Apart from the copies: a slow shader must not hold up the textures behind it
    void pipelineWorker() {
      for (;;) {
        PipelineJob job;
        {
          std::unique_lock lock(g_lock);
          g_psoWake.wait(lock, [] { return !g_pipelineJobs.empty(); });
          job = std::move(g_pipelineJobs.front());
          g_pipelineJobs.pop_front();
        }
        buildPipeline(job);
      }
    }

    // Our HD texture in place of the game's, at the DXVK fork's size limit. A thread of its own: the disk is slow, and
    // until it answers the game's own texture is drawn
    void hdWorker() {
      const std::wstring dir = engineDir() + L"..\\nier_textures\\";
      std::unique_lock lock(g_lock);

      for (;;) {
        g_hdWake.wait(lock, [] { return !g_hdJobs.empty(); });
        Job job = std::move(g_hdJobs.front());
        g_hdJobs.pop_front();
        auto live = g_live[KindTexture].find(job.key);

        if (live == g_live[KindTexture].end() || live->second != job.ticket)
          continue;                          // released meanwhile

        lock.unlock();
        job.data = texturePackLoad(job.data, dir, 2048u);
        job.hd = true;
        lock.lock();
        live = g_live[KindTexture].find(job.key);

        if (job.data.empty() || live == g_live[KindTexture].end() || live->second != job.ticket)
          continue;

        g_hdTextures.fetch_add(1, std::memory_order_relaxed);
        g_queuedBytes.fetch_add(job.data.size(), std::memory_order_relaxed);
        g_jobs.push_back(std::move(job));
        g_wake.notify_one();
      }
    }

    void worker() {
      if (!createDevice()) {
        log("dx12: device creation FAILED, mirroring disabled");
        g_broken = true;
        std::lock_guard lock(g_lock);
        g_jobs.clear();
        return;
      }

      g_rootSignature = tablesRootSignature(g_device.Get(), false);
      g_computeRoot = tablesRootSignature(g_device.Get(), true);
      g_computeRootReady = g_computeRoot != nullptr;
      createRing();

      if (g_rootSignature)
        std::thread(pipelineWorker).detach();

      std::thread(hdWorker).detach();

      for (;;) {
        std::vector<Job> batch;
        {
          std::unique_lock lock(g_lock);
          g_wake.wait(lock, [] { return !g_jobs.empty(); });

          while (!g_jobs.empty() && batch.size() < BatchJobs) {
            g_queuedBytes.fetch_sub(g_jobs.front().data.size(), std::memory_order_relaxed);
            batch.push_back(std::move(g_jobs.front()));
            g_jobs.pop_front();
          }
        }

        uploadBatch(batch);
      }
    }

    void enqueue(Kind kind, const void* key, const uint8_t* data, size_t size, bool srgb) {
      if (g_broken || !key || !data || !size)
        return;

      if (liveBytes() >= MirrorBudget) {
        g_count[kind].skipped.fetch_add(1, std::memory_order_relaxed);
        return;
      }

      // Started on the first resource, not in DllMain (no device creation under the loader lock)
      std::call_once(g_start, [] { std::thread(worker).detach(); });

      Job job;
      job.kind = kind;
      job.key = key;
      job.data.assign(data, data + size);     // the game frees its copy after creation
      job.srgb = srgb;
      g_queuedBytes.fetch_add(size, std::memory_order_relaxed);
      {
        std::lock_guard lock(g_lock);
        job.ticket = ++g_nextTicket;
        g_live[kind][key] = job.ticket;       // a new resource at a reused address supersedes older jobs
        g_jobs.push_back(std::move(job));
      }
      g_wake.notify_one();
    }

    void release(Kind kind, const void* key) {
      ComPtr<ID3D12Resource> drop;            // retired after the lock; the copy queue is done with it (see uploadBatch)
      {
        std::lock_guard lock(g_lock);

        if (!g_live[kind].erase(key))
          return;

        // Jobs still waiting for it are dropped; a batch already copying it is discarded on completion
        for (auto it = g_jobs.begin(); it != g_jobs.end(); ) {
          if (it->kind == kind && it->key == key) {
            g_queuedBytes.fetch_sub(it->data.size(), std::memory_order_relaxed);
            it = g_jobs.erase(it);
          } else {
            ++it;
          }
        }

        auto mirror = g_mirrors[kind].find(key);

        if (mirror != g_mirrors[kind].end()) {
          g_count[kind].bytes.fetch_sub(mirror->second.bytes, std::memory_order_relaxed);
          drop = std::move(mirror->second.resource);
          g_mirrors[kind].erase(mirror);
          g_copyVersion++;
        }
      }

      frameRetire(std::move(drop));
      g_count[kind].released.fetch_add(1, std::memory_order_relaxed);
    }

  }


  void dx12MirrorTexture(const void* hwTexture, const uint8_t* dds, uint32_t size, bool srgb) {
    if (size >= 128u)
      enqueue(KindTexture, hwTexture, dds, size, srgb);
  }


  void dx12ReleaseTexture(const void* hwTexture) {
    release(KindTexture, hwTexture);
  }


  void dx12MirrorBuffer(const void* impl, const void* data, uint32_t size) {
    enqueue(KindBuffer, impl, static_cast<const uint8_t*>(data), size, false);
  }


  void dx12MirrorBufferNow(const void* impl, const void* data, uint32_t size) {
    D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC bd = bufferDesc((uint64_t(size) + 255u) & ~uint64_t(255u));   // like recordBuffer
    ComPtr<ID3D12Resource> resource;
    void* p = nullptr;

    if (!impl || !data || !size || g_broken || !g_ringReady.load(std::memory_order_acquire) || liveBytes() >= MirrorBudget
     || FAILED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&resource)))
     || FAILED(resource->Map(0, nullptr, &p)))
      return dx12MirrorBuffer(impl, data, size);

    std::memcpy(p, data, size);
    resource->Unmap(0, nullptr);
    uint64_t bytes = g_device->GetResourceAllocationInfo(0, 1, &bd).SizeInBytes;
    std::lock_guard lock(g_lock);
    g_live[KindBuffer][impl] = ++g_nextTicket;
    keepMirror(KindBuffer, impl, { std::move(resource), bytes });
  }


  void dx12ReleaseBuffer(const void* impl) {
    release(KindBuffer, impl);
    std::lock_guard lock(g_dynamicLock);
    g_dynamicLatest.erase(impl);
  }


  void dx12ValidatePipeline(PipelineJob job) {
    if (g_broken || !job.vs)
      return;

    std::call_once(g_start, [] { std::thread(worker).detach(); });
    {
      std::lock_guard lock(g_psoLock);
      g_psoQueued.insert(job.key);
    }
    {
      std::lock_guard lock(g_lock);
      g_pipelineJobs.push_back(std::move(job));
    }
    g_psoWake.notify_one();
  }


  void dx12DynamicWrite(const void* key, const void* data, uint32_t size, uint32_t elementAlign) {
    ByteRange all = { 0u, size };
    dx12DynamicWriteRanges(key, static_cast<const uint8_t*>(data), size, &all, 1u, elementAlign);
  }


  void dx12DynamicWriteRanges(const void* key, const uint8_t* data, uint32_t size, const ByteRange* ranges, size_t count,
      uint32_t elementAlign) {
    if (!key || !data || !size || g_broken)
      return;

    if (!g_ringReady.load(std::memory_order_acquire)) {
      g_dynEarly.fetch_add(1, std::memory_order_relaxed);
      std::call_once(g_start, [] { std::thread(worker).detach(); });
      return;
    }

    LARGE_INTEGER t0, t1;
    ::QueryPerformanceCounter(&t0);
    uint64_t aligned = ringSpan(size, elementAlign);
    uint64_t ring = g_ringPos.fetch_add(aligned, std::memory_order_relaxed);
    uint64_t offset = ring & 0xFFFFFFFFu;
    uint32_t frame = uint32_t(ring >> 32);

    if (offset + aligned > RingSegment) {
      g_dynOverflow.fetch_add(1, std::memory_order_relaxed);
      return;
    }

    uint64_t at = uint64_t(frame % RingFrames) * RingSegment + offset;
    uint64_t copied = 0;

    if (elementAlign > 1u)
      at = (at + elementAlign - 1u) / elementAlign * elementAlign;

    for (size_t i = 0; i < count; i++) {
      if (ranges[i].offset >= size)
        continue;

      uint32_t n = std::min(ranges[i].size, size - ranges[i].offset);
      std::memcpy(g_ringCpu + at + ranges[i].offset, data + ranges[i].offset, n);
      copied += n;
    }
    {
      std::lock_guard lock(g_dynamicLock);
      auto& v = g_dynamicLatest[key];   // one lookup per write: this runs ~2,000 times a frame
      v.offset = at;
      v.size = size;
      v.frame = frame;

      if (uint32_t(g_ringPos.load(std::memory_order_relaxed) >> 32) != frame)
        g_dynLate.fetch_add(1, std::memory_order_relaxed);   // another thread changed frames meanwhile
      v.keep(data, size, elementAlign);
    }

    ::QueryPerformanceCounter(&t1);
    g_dynTicks.fetch_add(uint64_t(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
    g_dynWrites.fetch_add(1, std::memory_order_relaxed);
    g_dynBytes.fetch_add(copied, std::memory_order_relaxed);
  }


  void dx12FrameEnd() {
    // A frame that took long, or our own frame-end work that did, goes in the log with its time: the lag spikes the
    // player sees can then be matched to a cause. At most 60 lines. Only the game's main thread calls this.
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; ::QueryPerformanceFrequency(&f); return f; }();
    static std::atomic<int64_t> last { 0 };
    static std::atomic<uint32_t> logged { 0 };
    LARGE_INTEGER t0, t1;
    ::QueryPerformanceCounter(&t0);
    int64_t before = last.exchange(t0.QuadPart, std::memory_order_relaxed);
    double gap = before ? 1000.0 * double(t0.QuadPart - before) / double(freq.QuadPart) : 0.0;
    uint64_t ring = g_ringPos.load(std::memory_order_relaxed);
    uint64_t used = ring & 0xFFFFFFFFu;
    uint64_t peak = g_dynPeak.load(std::memory_order_relaxed);

    while (used > peak && !g_dynPeak.compare_exchange_weak(peak, used)) {
    }

    // The next segment is written only once the GPU finished the frame that last used it
    uint32_t next = uint32_t(ring >> 32) + 1u;

    if (g_ringReady.load(std::memory_order_acquire))
      frameNext(g_device.Get(), g_rootSignature.Get(), next);

    // After a GPU hang: no more copies of the game's data either
    if (frameStopped())
      g_broken = true;

    g_ringPos.store(uint64_t(next) << 32, std::memory_order_relaxed);
    g_dynFrames.fetch_add(1, std::memory_order_relaxed);
    g_waitedUs.store(0, std::memory_order_relaxed);
    ::QueryPerformanceCounter(&t1);
    double own = 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(freq.QuadPart);

    if ((gap > 50.0 || own > 4.0) && logged.fetch_add(1, std::memory_order_relaxed) < 200u) {
      double p[4];
      frameLastParts(p);
      log("spike: frame %u took %.1f ms, our frame end %.2f ms (lock %.2f, submit %.2f, GPU wait %.2f, free %.2f)", next - 1u, gap,
        own, p[0], p[1], p[2], p[3]);
    }
  }


  ID3D12RootSignature* dx12ComputeRootSignature() {
    return g_computeRootReady.load(std::memory_order_acquire) ? g_computeRoot.Get() : nullptr;
  }


  ID3D12PipelineState* dx12ComputePipeline(const std::shared_ptr<const std::vector<uint8_t>>& bytecode) {
    ID3D12RootSignature* root = dx12ComputeRootSignature();

    if (!bytecode || !root || !g_device || g_broken)
      return nullptr;

    std::lock_guard lock(g_csLock);
    auto it = g_csPsos.find(bytecode);

    if (it == g_csPsos.end()) {
      // Made on first use (census only, render thread): the game's DXBC as it is, D3D12 takes it like D3D11
      ComPtr<ID3D12PipelineState> pso;

      if (!bytecode->empty()) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = { };
        d.pRootSignature = root;
        d.CS = { bytecode->data(), bytecode->size() };
        HRESULT hr = g_device->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));

        if (FAILED(hr) && g_csFailed.load(std::memory_order_relaxed) < 8u)
          log("dx12: compute PSO FAILED hr=%08X (%zu bytes of DXBC)", uint32_t(hr), bytecode->size());
      }

      (pso ? g_csOk : g_csFailed).fetch_add(1, std::memory_order_relaxed);
      it = g_csPsos.emplace(bytecode, std::move(pso)).first;
    }

    return it->second.Get();
  }


  ID3D12Device* dx12Device() {
    return g_broken || !g_ringReady.load(std::memory_order_acquire) ? nullptr : g_device.Get();
  }


  DxPso dx12FindPipeline(uint64_t key, ComPtr<ID3D12PipelineState>* out) {
    std::unique_lock lock(g_psoLock);
    auto it = g_psos.find(key);

    if (it == g_psos.end() && g_psoQueued.contains(key) && !g_broken) {
      waitLanded(g_psoLanded, lock, [&] { return g_psos.contains(key) || g_broken; });
      it = g_psos.find(key);
    }

    if (it == g_psos.end())
      return DxPso::Pending;

    if (out)
      *out = it->second;

    return it->second ? DxPso::Ok : DxPso::Failed;
  }


  bool dx12PipelineUse(uint64_t key, DxbcUse& vs, DxbcUse& ps) {
    std::lock_guard lock(g_psoLock);
    auto it = g_psoUse.find(key);

    if (it == g_psoUse.end())
      return false;

    vs = it->second.first;
    ps = it->second.second;
    return true;
  }


  bool dx12DynamicRead(const void* key, std::vector<uint8_t>& out, size_t bytes) {
    std::lock_guard lock(g_dynamicLock);
    auto it = g_dynamicLatest.find(key);

    if (it == g_dynamicLatest.end() || it->second.shadow.size() < bytes)
      return false;

    out.assign(it->second.shadow.begin(), it->second.shadow.begin() + bytes);
    return true;
  }


  uint64_t dx12WaitsLate() {
    return g_waitsLate.load(std::memory_order_relaxed);
  }


  DxFind dx12FindCopy(BindKind kind, const void* key, DxCopy& out) {
    out = DxCopy();

    switch (kind) {
      case BindKind::Texture:
      case BindKind::StaticBuffer:
      case BindKind::ImmutableCB: {
        std::unique_lock lock(g_lock);
        const Kind k = kind == BindKind::Texture ? KindTexture : KindBuffer;
        auto& mirrors = g_mirrors[k];
        auto it = mirrors.find(key);

        if (it == mirrors.end()) {
          auto landed = [&] {
            auto live = g_live[k].find(key);
            return live == g_live[k].end() || live->second <= g_doneTicket || g_broken;
          };

          if (!landed())
            waitLanded(g_landed, lock, landed);

          it = mirrors.find(key);
        }

        if (it == mirrors.end() || !it->second.resource)
          return DxFind::NoCopy;

        out.resource = it->second.resource;
        break;
      }

      case BindKind::DynamicCB:
      case BindKind::DynamicBuffer:
      case BindKind::Structured: {
        if (!g_ringReady.load(std::memory_order_acquire))
          return DxFind::NoCopy;

        auto fresh = [&] {
          auto it = g_dynamicLatest.find(key);

          if (it == g_dynamicLatest.end() || !ringFresh(uint32_t(g_ringPos.load(std::memory_order_relaxed) >> 32), it->second.frame))
            return false;

          out.resource = g_ring;
          out.offset = it->second.offset;
          out.size = it->second.size;
          return true;
        };
        std::vector<uint8_t> again;
        uint32_t align;
        {
          std::lock_guard lock(g_dynamicLock);

          if (fresh())
            return DxFind::Ok;

          auto it = g_dynamicLatest.find(key);

          if (it == g_dynamicLatest.end())
            return DxFind::NoCopy;

          if (it->second.shadow.empty())
            return DxFind::Stale;

          again = it->second.shadow;
          align = it->second.align;
        }

        dx12DynamicWrite(key, again.data(), uint32_t(again.size()), align);
        g_dynRewritten.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(g_dynamicLock);
        return fresh() ? DxFind::Ok : DxFind::Stale;
      }

      case BindKind::GpuResource:
      case BindKind::OutsideTexture: {
        std::lock_guard lock(g_gpuLock);
        auto it = g_gpu.find(key);

        if (it == g_gpu.end() || !it->second.resource)
          return DxFind::NoCopy;

        out.resource = it->second.resource;
        break;
      }

      default:
        return DxFind::NoCopy;
    }

    auto rd = out.resource->GetDesc();
    out.size = rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? rd.Width : 0;
    out.flags = rd.Flags;

    return dx12Filled(out);
  }


  bool dx12EnsureGpuResource(void* d3d11Resource) {
    if (!d3d11Resource || g_broken || !g_device)
      return false;

    auto res = static_cast<ID3D11Resource*>(d3d11Resource);
    D3D12_RESOURCE_DESC rd;
    uint64_t hash = 0;
    bool buffer = false;
    UINT bind = 0;

    if (!describe(res, rd, hash, buffer, bind))
      return false;

    {
      std::lock_guard lock(g_gpuLock);
      auto it = g_gpu.find(d3d11Resource);

      if (it != g_gpu.end() && it->second.descHash == hash)
        return true;
    }

    // A plain texture is made as a render target: those have their state tracked, so it can be written between draws that
    // read it. Just tried: the format query says no to typeless formats, which can be one. Block-compressed ones stay plain
    const bool plain = rd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && !rd.Flags;

    if (plain)
      rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

    D3D12_HEAP_PROPERTIES heap = { };
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_STATES state = (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? D3D12_RESOURCE_STATE_DEPTH_WRITE
                                : (rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ? D3D12_RESOURCE_STATE_RENDER_TARGET
                                : D3D12_RESOURCE_STATE_COMMON;
    GpuResource gr;
    gr.descHash = hash;
    HRESULT hr = g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&gr.resource));

    if (FAILED(hr) && plain) {
      rd.Flags = D3D12_RESOURCE_FLAG_NONE;
      hr = g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&gr.resource));
    }

    if (FAILED(hr)) {
      g_gpuFailed.fetch_add(1, std::memory_order_relaxed);

      if (g_gpuLogged.fetch_add(1, std::memory_order_relaxed) < 12u)
        log("dx12 GPU resource FAILED hr=%08X: dim %u %llux%u x%u mips %u format %u samples %u bind %X", uint32_t(hr),
          uint32_t(rd.Dimension), static_cast<unsigned long long>(rd.Width), rd.Height, rd.DepthOrArraySize, rd.MipLevels,
          uint32_t(rd.Format), rd.SampleDesc.Count, bind);

      return false;
    }

    gr.bytes = g_device->GetResourceAllocationInfo(0, 1, &rd).SizeInBytes;
    (buffer ? g_gpuBuffers : g_gpuTextures).fetch_add(1, std::memory_order_relaxed);
    g_gpuBytes.fetch_add(gr.bytes, std::memory_order_relaxed);

    {
      std::lock_guard lock(g_gpuLock);
      auto& slot = g_gpu[d3d11Resource];

      if (slot.resource)
        g_gpuBytes.fetch_sub(slot.bytes, std::memory_order_relaxed);   // a reused pointer: the old copy goes

      frameRetire(std::move(slot.resource));
      slot = std::move(gr);
      g_copyVersion++;
    }

    // The copy goes with the game's resource. A re-made copy replaces this watcher: the hash keeps the old
    // watcher from erasing the new copy. Outside g_gpuLock, since replacing a watcher runs the old one.
    // The D3D12 copy is retired: freed once the GPU finished the frames that may use it.
    watchRelease(res, GpuWatchId, [d3d11Resource, hash] {
      std::lock_guard lock(g_gpuLock);
      auto it = g_gpu.find(d3d11Resource);

      if (it != g_gpu.end() && it->second.descHash == hash) {
        g_gpuBytes.fetch_sub(it->second.bytes, std::memory_order_relaxed);
        g_gpuReleased.fetch_add(1, std::memory_order_relaxed);
        frameRetire(std::move(it->second.resource));
        g_gpu.erase(it);
        g_copyVersion++;
      }
    });
    return true;
  }


  void dx12Report(uint32_t seconds) {
    frameReport(seconds);

    {
      static uint64_t lastTextures = 0, lastBuffers = 0;
      uint64_t t = g_gpuTextures.load(), b = g_gpuBuffers.load();

      if (t != lastTextures || b != lastBuffers || g_gpuFailed.load()) {
        lastTextures = t;
        lastBuffers = b;
        log("%3us dx12 GPU resources (render targets / depth / compute buffers): %llu textures, %llu buffers made, "
          "%llu freed, %.1f MB live, failed %llu", seconds, static_cast<unsigned long long>(t),
          static_cast<unsigned long long>(b), static_cast<unsigned long long>(g_gpuReleased.load()),
          double(g_gpuBytes.load()) / 1048576.0, static_cast<unsigned long long>(g_gpuFailed.exchange(0)));
      }
    }

    uint64_t writes = g_dynWrites.exchange(0), bytes = g_dynBytes.exchange(0), frames = g_dynFrames.exchange(0);
    uint64_t overflow = g_dynOverflow.exchange(0), early = g_dynEarly.exchange(0), ticks = g_dynTicks.exchange(0);
    uint64_t peak = g_dynPeak.exchange(0), rewritten = g_dynRewritten.exchange(0), late = g_dynLate.exchange(0);

    if (writes || overflow || early) {
      LARGE_INTEGER freq;
      ::QueryPerformanceFrequency(&freq);
      size_t keys;
      {
        std::lock_guard lock(g_dynamicLock);
        keys = g_dynamicLatest.size();
      }
      log("%3us dx12 dynamic ring: %llu writes, %.1f MB (%.2f MB / frame, peak frame %.2f MB of %llu), copy time %.2f ms, "
        "%zu buffers, overflow %llu, before ring %llu, old constant buffers written again %llu, finished after their frame ended %llu", seconds, static_cast<unsigned long long>(writes),
        double(bytes) / 1048576.0, frames ? double(bytes) / 1048576.0 / double(frames) : 0.0, double(peak) / 1048576.0,
        static_cast<unsigned long long>(RingSegment >> 20), double(ticks) * 1000.0 / double(freq.QuadPart), keys,
        static_cast<unsigned long long>(overflow), static_cast<unsigned long long>(early),
        static_cast<unsigned long long>(rewritten), static_cast<unsigned long long>(late));
    }

    uint64_t psoOk = g_psoOk.exchange(0), psoFailed = g_psoFailed.exchange(0);

    if (psoOk || psoFailed)
      log("%3us dx12 pipelines from the game's shaders: %llu built, %llu FAILED", seconds,
        static_cast<unsigned long long>(psoOk), static_cast<unsigned long long>(psoFailed));

    static uint32_t hdBefore = 0;

    if (uint32_t hd = g_hdTextures.load(); hd != hdBefore) {
      log("%3us dx12 HD textures from nier_textures: %u (+%u)", seconds, hd, hd - hdBefore);
      hdBefore = hd;
    }

    static uint64_t lateBefore = 0;
    uint64_t lateNow = g_waitsLate.load(), gaveUp = lateNow - lateBefore;
    lateBefore = lateNow;

    if (uint64_t waits = g_waits.exchange(0))
      log("%3us dx12 draws waited %llu times for a new copy or pipeline, %.1f ms in all, %llu gave up", seconds,
        static_cast<unsigned long long>(waits), double(g_waitTotalUs.exchange(0)) / 1000.0,
        static_cast<unsigned long long>(gaveUp));

    uint64_t csOk = g_csOk.exchange(0), csFailed = g_csFailed.exchange(0);

    if (csOk || csFailed)
      log("%3us dx12 compute pipelines: %llu built, %llu FAILED", seconds, static_cast<unsigned long long>(csOk),
        static_cast<unsigned long long>(csFailed));

    for (uint32_t k = 0; k < KindCount; k++) {
      Counters& c = g_count[k];
      uint64_t mirrored = c.mirrored.exchange(0), skipped = c.skipped.exchange(0), failed = c.failed.exchange(0);
      uint64_t released = c.released.exchange(0);

      if (!mirrored && !skipped && !failed && !released)
        continue;

      size_t live;
      {
        std::lock_guard lock(g_lock);
        live = g_mirrors[k].size();
      }

      log("%3us dx12 %s: +%llu, -%llu released (skipped %llu, failed %llu), %zu live, %.1f MB in VRAM, %.1f MB waiting",
        seconds, KindName[k], static_cast<unsigned long long>(mirrored), static_cast<unsigned long long>(released),
        static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(failed), live,
        double(int64_t(c.bytes.load())) / 1048576.0, double(g_queuedBytes.load()) / 1048576.0);
    }
  }

}
