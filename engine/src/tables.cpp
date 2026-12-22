#include "tables.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <cfloat>
#include <climits>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#include "bindings.h"
#include "dx12.h"
#include "log.h"
#include "samplerset.h"
#include "srvdesc.h"

using Microsoft::WRL::ComPtr;

namespace nier {

  namespace {

    constexpr UINT TableCbv = 14u, TableSrv = 32u, TableUav = 8u, TableSamplers = 16u;
    constexpr UINT ResourceDescriptors = 1000000u;   // D3D12 tier 2 max
    constexpr UINT FrameSegments = 3u;               // one part per frame in flight: the GPU may still read the last two
    constexpr UINT SegmentSize = ResourceDescriptors / FrameSegments;   // 333333: one census frame needs ~290000 (~5300 x 54 worst seen)
    constexpr UINT SamplerDescriptors = 2048u;       // the D3D12 limit of a shader-visible sampler heap

    enum Result : uint32_t { ROk, REmpty, RUnregistered, RNoCopy, RStale, RUnaligned, RBadView, RFormat, RSrgb,
                             RHeapFull, ResultCount };
    const char* const ResultName[ResultCount] = { "ok", "empty", "not registered", "no DX12 copy", "stale ring version",
      "ring offset not a whole element", "view does not fit the copy", "format differs (copy's format used)",
      "only sRGB / linear differs (copy's used)", "heap full" };

    enum Slot : uint32_t { SlotCbv, SlotSrv, SlotSampler, SlotUav, SlotCount };
    const char* const SlotName[SlotCount] = { "CBV", "SRV", "sampler", "UAV" };

    // Render thread, with the bindings lock held (census only): no lock of its own
    ComPtr<ID3D12DescriptorHeap>       g_heap, g_samplerHeap;
    UINT                               g_inc = 0, g_samplerInc = 0, g_used = 0, g_segmentEnd = 0;
    std::vector<SamplerSet>            g_samplerSets;     // the tables in the sampler heap, kept from census to census
    bool                               g_failed = false;
    bool                               g_skipUnused = false;   // binding tier 3: slots a shader never reads can stay unwritten
    std::unordered_map<uint64_t, UINT> g_tables;          // content -> first descriptor (this census)
    std::unordered_map<uint64_t, UINT> g_samplerTableOf;  // used slots + sampler objects -> first descriptor (this census: the objects can be freed)
    // Per-frame caches (cleared in tablesBegin): frameRetire keeps every ID3D12Resource alive across the whole
    // frame, and D3D11 sampler states are ~10 immutable objects; avoids repeating GetDesc on every draw
    std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_DESC> g_resDesc;
    std::unordered_map<const void*, D3D12_SAMPLER_DESC>      g_samplerCache;
    // What was found for a bound object: looked up before the table is hashed, since a ring copy's place changes with
    // every write while the object stays the same. No initializers: a draw has arrays of these and fills a few. The
    // resource is not held: a released copy is retired, so it outlives the frame
    struct Found {
      Result               r;
      D3D12_RESOURCE_FLAGS flags;
      ID3D12Resource*      resource;
      uint64_t             offset, size;
    };
    // Until g_copyVersion moves (or the frame ends): the copy, or for the ring kinds only what the object is
    struct Known {
      Found       found;
      const void* key;
      BindKind    kind;
      bool        ring;
    };
    std::unordered_map<const void*, Known>                   g_found;
    uint32_t                                                 g_foundVersion = 0;
    uint64_t                           g_results[SlotCount][ResultCount];
    uint64_t                           g_draws, g_built, g_reused, g_samplerBuilt;
    uint64_t                           g_ticks[3];             // QueryPerformanceCounter time: sampler table, lookups + hash, find or build
    char                               g_firstBad[160];   // the first view that did not fit, for the log
    char                               g_firstFormat[160]; // the first view whose format the copy cannot take

    uint64_t hashMix(uint64_t h, uint64_t v) {
      h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
      return h;
    }

    const D3D12_RESOURCE_DESC& resDescOf(ID3D12Resource* res) {
      auto it = g_resDesc.find(res);

      if (it == g_resDesc.end())
        it = g_resDesc.emplace(res, res->GetDesc()).first;

      return it->second;
    }

    bool init() {
      if (g_heap)
        return true;

      auto device = g_failed ? nullptr : dx12Device();

      if (!device)
        return false;

      D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, ResourceDescriptors,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
      D3D12_DESCRIPTOR_HEAP_DESC sd = { D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SamplerDescriptors,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };

      D3D12_FEATURE_DATA_D3D12_OPTIONS options = { };
      g_skipUnused = SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options)))
                  && options.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3;
      log("dx12 tables: resource binding tier %d, unused slots %s", int(options.ResourceBindingTier),
        g_skipUnused ? "are not written" : "are written");

      if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap)))
       || FAILED(device->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g_samplerHeap)))) {
        log("dx12 tables: descriptor heaps FAILED, tables disabled");
        g_heap.Reset();
        g_failed = true;
        return false;
      }

      g_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      g_samplerInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
      log("dx12 tables: heaps of %u resource and %u sampler descriptors", ResourceDescriptors, SamplerDescriptors);
      return true;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpuAt(ID3D12DescriptorHeap* heap, UINT inc, UINT index) {
      D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart();
      h.ptr += UINT64(index) * inc;
      return h;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE at(ID3D12DescriptorHeap* heap, UINT inc, UINT index) {
      D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
      h.ptr += SIZE_T(index) * inc;
      return h;
    }

    void lookup(const void* obj, Found& f) {
      f = { REmpty, D3D12_RESOURCE_FLAG_NONE, nullptr, 0, 0 };

      if (!obj)
        return;

      auto it = g_found.find(obj);
      Known k = { };

      if (it != g_found.end()) {
        k = it->second;

        if (!k.ring) {
          f = k.found;
          return;
        }
      } else {
        if (!bindFind(obj, k.key, k.kind)) {
          f.r = RUnregistered;
          return;
        }

        k.ring = k.kind == BindKind::DynamicCB || k.kind == BindKind::DynamicBuffer || k.kind == BindKind::Structured;
      }

      DxCopy copy;

      switch (dx12FindCopy(k.kind, k.key, copy)) {
        case DxFind::Ok:    f = { ROk, copy.flags, copy.resource.Get(), copy.offset, copy.size }; break;
        case DxFind::Stale: f.r = RStale; break;
        default:            f.r = RNoCopy; break;
      }

      // A miss is not kept: the copy may come later in the frame
      if (it == g_found.end() && (k.ring || f.r == ROk)) {
        k.found = f;
        g_found.emplace(obj, k);
      }
    }

    Result writeCbv(ID3D12Device* device, const Found& f, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
      Result r = f.r == ROk && !f.size ? RBadView : f.r;   // a texture where a constant buffer belongs

      if (r != ROk) {
        device->CreateConstantBufferView(nullptr, dst);
        return r;
      }

      D3D12_CONSTANT_BUFFER_VIEW_DESC d = { };
      d.BufferLocation = f.resource->GetGPUVirtualAddress() + f.offset;
      // copies are 256-byte aligned in size (mirrors) or in the ring, so rounding up stays inside them
      d.SizeInBytes = UINT(std::min<uint64_t>((f.size + 255u) & ~uint64_t(255u), 65536u));
      device->CreateConstantBufferView(&d, dst);
      return ROk;
    }

    void nullSrv(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
      D3D12_SHADER_RESOURCE_VIEW_DESC d = { };
      d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      d.Texture2D.MipLevels = 1;
      device->CreateShaderResourceView(nullptr, &d, dst);
    }

    void note(char (&line)[160], const D3D11_SHADER_RESOURCE_VIEW_DESC& vd, const D3D12_RESOURCE_DESC& rd, const char* why) {
      if (!line[0])
        snprintf(line, sizeof(line), "%s: view dim %u format %u, copy dim %u format %u %llux%u x%u mips %u",
          why, uint32_t(vd.ViewDimension), uint32_t(vd.Format), uint32_t(rd.Dimension), uint32_t(rd.Format),
          static_cast<unsigned long long>(rd.Width), rd.Height, rd.DepthOrArraySize, rd.MipLevels);
    }

    Result writeSrv(ID3D12Device* device, const void* obj, const Found& f, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
      if (f.r != ROk) {
        nullSrv(device, dst);
        return f.r;
      }

      auto view = static_cast<ID3D11ShaderResourceView*>(const_cast<void*>(obj));
      D3D11_SHADER_RESOURCE_VIEW_DESC vd;
      view->GetDesc(&vd);
      const D3D12_RESOURCE_DESC& rd = resDescOf(f.resource);
      D3D11_BUFFER_DESC bd = { };

      if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
        ComPtr<ID3D11Resource> res;
        ComPtr<ID3D11Buffer> buffer;
        view->GetResource(&res);

        if (res && SUCCEEDED(res.As(&buffer)))
          buffer->GetDesc(&bd);
      }

      D3D12_SHADER_RESOURCE_VIEW_DESC d;
      const char* why = "";

      switch (srvDescFor(vd, rd, bd, f.offset, f.size, d, why)) {
        case SrvFit::Ok:
          device->CreateShaderResourceView(f.resource, &d, dst);
          return ROk;
        case SrvFit::Format:
          note(g_firstFormat, vd, rd, "format");
          device->CreateShaderResourceView(f.resource, &d, dst);
          return RFormat;
        case SrvFit::Srgb:
          device->CreateShaderResourceView(f.resource, &d, dst);
          return RSrgb;
        case SrvFit::Unaligned:
          nullSrv(device, dst);
          return RUnaligned;
        default:
          note(g_firstBad, vd, rd, why);
          nullSrv(device, dst);
          return RBadView;
      }
    }

    void nullUav(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC u = { };
      u.Format = DXGI_FORMAT_R32_UINT;
      u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
      device->CreateUnorderedAccessView(nullptr, nullptr, &u, dst);
    }

    // A compute UAV on our GPU copy of its resource (D3D11 and D3D12 UAV descs share their dimension values and
    // fields); append / counter buffers need a counter resource: not handled
    Result writeUav(ID3D12Device* device, const void* obj, D3D12_CPU_DESCRIPTOR_HANDLE dst, ID3D12Resource*& written) {
      written = nullptr;

      if (!obj) {
        nullUav(device, dst);
        return REmpty;
      }

      auto view = static_cast<ID3D11UnorderedAccessView*>(const_cast<void*>(obj));
      D3D11_UNORDERED_ACCESS_VIEW_DESC vd;
      view->GetDesc(&vd);
      ComPtr<ID3D11Resource> res;
      view->GetResource(&res);
      DxCopy copy;

      if (!res || dx12FindCopy(BindKind::GpuResource, res.Get(), copy) != DxFind::Ok || !copy.resource) {
        nullUav(device, dst);
        return RNoCopy;
      }

      if (!(copy.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || copy.offset) {
        nullUav(device, dst);
        return RBadView;
      }

      D3D12_UNORDERED_ACCESS_VIEW_DESC d = { };
      d.Format = vd.Format;
      d.ViewDimension = D3D12_UAV_DIMENSION(vd.ViewDimension);

      switch (vd.ViewDimension) {
        case D3D11_UAV_DIMENSION_BUFFER: {
          if (vd.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)) {
            nullUav(device, dst);
            return RBadView;
          }

          d.Buffer.FirstElement = vd.Buffer.FirstElement;
          d.Buffer.NumElements = vd.Buffer.NumElements;

          if (vd.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW)
            d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
          else if (vd.Format == DXGI_FORMAT_UNKNOWN) {
            ComPtr<ID3D11Buffer> buffer;
            D3D11_BUFFER_DESC bd = { };

            if (SUCCEEDED(res.As(&buffer)))
              buffer->GetDesc(&bd);

            d.Buffer.StructureByteStride = bd.StructureByteStride;

            if (!bd.StructureByteStride) {
              nullUav(device, dst);
              return RBadView;
            }
          }
          break;
        }
        case D3D11_UAV_DIMENSION_TEXTURE1D:      d.Texture1D.MipSlice = vd.Texture1D.MipSlice; break;
        case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
          d.Texture1DArray = { vd.Texture1DArray.MipSlice, vd.Texture1DArray.FirstArraySlice, vd.Texture1DArray.ArraySize };
          break;
        case D3D11_UAV_DIMENSION_TEXTURE2D:      d.Texture2D.MipSlice = vd.Texture2D.MipSlice; break;
        case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
          d.Texture2DArray.MipSlice = vd.Texture2DArray.MipSlice;
          d.Texture2DArray.FirstArraySlice = vd.Texture2DArray.FirstArraySlice;
          d.Texture2DArray.ArraySize = vd.Texture2DArray.ArraySize;
          break;
        case D3D11_UAV_DIMENSION_TEXTURE3D:
          d.Texture3D = { vd.Texture3D.MipSlice, vd.Texture3D.FirstWSlice, vd.Texture3D.WSize };
          break;
        default:
          nullUav(device, dst);
          return RBadView;
      }

      device->CreateUnorderedAccessView(copy.resource.Get(), nullptr, &d, dst);
      written = copy.resource.Get();
      return ROk;
    }

    // D3D11 and D3D12 sampler descs hold the same fields with the same enum values
    const D3D12_SAMPLER_DESC& samplerOf(const void* obj) {
      auto it = g_samplerCache.find(obj);

      if (it != g_samplerCache.end())
        return it->second;

      D3D12_SAMPLER_DESC d = { };
      d.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
      d.AddressU = d.AddressV = d.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      d.MaxLOD = FLT_MAX;

      if (obj) {
        D3D11_SAMPLER_DESC s;
        static_cast<ID3D11SamplerState*>(const_cast<void*>(obj))->GetDesc(&s);
        d.Filter = D3D12_FILTER(s.Filter);
        d.AddressU = D3D12_TEXTURE_ADDRESS_MODE(s.AddressU);
        d.AddressV = D3D12_TEXTURE_ADDRESS_MODE(s.AddressV);
        d.AddressW = D3D12_TEXTURE_ADDRESS_MODE(s.AddressW);
        d.MipLODBias = s.MipLODBias;
        d.MaxAnisotropy = s.MaxAnisotropy;
        d.ComparisonFunc = D3D12_COMPARISON_FUNC(s.ComparisonFunc);
        std::memcpy(d.BorderColor, s.BorderColor, sizeof(d.BorderColor));
        d.MinLOD = s.MinLOD;
        d.MaxLOD = s.MaxLOD;
      }

      return g_samplerCache.emplace(obj, d).first->second;
    }

    // The sampler table's first descriptor, UINT_MAX when the heap is full (the draw is then skipped and counted)
    UINT samplerTable(ID3D12Device* device, uint32_t stage, const StageBindings& b) {
      const uint32_t used = g_skipUnused ? b.samplerUsed & 0xFFFFu : 0xFFFFu;
      uint64_t key = hashMix(0, used);

      for (UINT i = 0; i < TableSamplers; i++) {
        if (used >> i & 1u)
          key = hashMix(key, reinterpret_cast<uintptr_t>(b.sampler[i]));
      }

      if (auto it = g_samplerTableOf.find(key); it != g_samplerTableOf.end())
        return it->second;

      D3D12_SAMPLER_DESC want[TableSamplers] = { };

      for (UINT i = 0; i < TableSamplers; i++) {
        if (used >> i & 1u)
          want[i] = samplerOf(b.sampler[i]);
      }

      const size_t before = g_samplerSets.size();
      uint32_t write = 0;
      UINT table = samplerSetFor(g_samplerSets, used, want, SamplerDescriptors / TableSamplers, write);

      // At most 128 lines: which slots, and what they hold, make the game need so many tables
      if (g_samplerSets.size() != before) {
        g_samplerBuilt++;
        char line[900];
        int n = snprintf(line, sizeof(line), "dx12 sampler table #%zu: stage %u, slots %04X |", g_samplerSets.size(), stage, used);

        for (UINT i = 0; i < TableSamplers && n < int(sizeof(line)) - 64; i++) {
          if (used >> i & 1u)
            n += snprintf(line + n, sizeof(line) - n, " %u%s: f%X a%u%u%u b%g m%g-%g x%u c%u", i, b.sampler[i] ? "" : " empty",
              uint32_t(want[i].Filter), uint32_t(want[i].AddressU), uint32_t(want[i].AddressV), uint32_t(want[i].AddressW),
              want[i].MipLODBias, want[i].MinLOD, want[i].MaxLOD, want[i].MaxAnisotropy, uint32_t(want[i].ComparisonFunc));
        }

        log("%s", line);
      }

      for (UINT i = 0; i < TableSamplers; i++) {
        if (write >> i & 1u) {
          device->CreateSampler(&want[i], at(g_samplerHeap.Get(), g_samplerInc, table * TableSamplers + i));
          g_results[SlotSampler][b.sampler[i] ? ROk : REmpty]++;
        }
      }

      UINT first = table == UINT_MAX ? UINT_MAX : table * TableSamplers;

      if (first == UINT_MAX)
        g_results[SlotSampler][RHeapFull]++;

      g_samplerTableOf.emplace(key, first);
      return first;
    }

  }


  void tablesBegin() {
    static UINT part = 0;   // counts our frames, not the game's: its number can jump and land on a part still in use
    g_tables.clear();
    g_resDesc.clear();
    g_samplerCache.clear();
    g_samplerTableOf.clear();
    g_found.clear();
    g_used = part++ % FrameSegments * SegmentSize;
    g_segmentEnd = g_used + SegmentSize;
    g_draws = g_built = g_reused = g_samplerBuilt = 0;
    std::memset(g_ticks, 0, sizeof(g_ticks));
    std::memset(g_results, 0, sizeof(g_results));
    g_firstBad[0] = g_firstFormat[0] = 0;
  }


  TableHandles tablesDraw(uint32_t stage, const StageBindings& b, bool sample) {
    TableHandles out;

    if (!init())
      return out;

    auto device = dx12Device();

    if (stage == 0u)
      g_draws++;

    LARGE_INTEGER t0 = { }, t1 = { }, t2 = { }, t3 = { };
    auto stamp = [&](LARGE_INTEGER& t) {
      if (sample)
        ::QueryPerformanceCounter(&t);
    };

    stamp(t0);
    UINT samplers = samplerTable(device, stage, b);
    bool samplersOk = samplers != UINT_MAX;

    if (samplersOk)
      out.samplers = gpuAt(g_samplerHeap.Get(), g_samplerInc, samplers);

    stamp(t1);

    // Read before any lookup: a change during this draw clears the cache on the next one
    if (uint32_t version = g_copyVersion.load(); version != g_foundVersion) {
      g_found.clear();
      g_foundVersion = version;
    }

    // Identical tables are built once: same objects and, for ring copies, the same version (the game rewrites a
    // constant buffer between draws, each write lands somewhere else in the ring)
    Found cbs[TableCbv], srvs[TableSrv];
    uint64_t h = stage + 1u;

    // Tier 3: a slot the shader never reads is neither looked up, hashed nor written (it stays as it was)
    const uint32_t cbUsed = (g_skipUnused ? b.cbUsed : ~0u) & ((1u << TableCbv) - 1u);
    const uint32_t srvUsed = g_skipUnused ? uint32_t(b.srvUsed) : ~0u;
    const uint32_t uavUsed = (g_skipUnused ? uint32_t(b.uavUsed) : ~0u) & ((1u << TableUav) - 1u);

    // Which slots the shader reads is part of the key: a table that skipped a slot must not serve a shader that reads it
    h = hashMix(hashMix(h, cbUsed), srvUsed);

    if (stage == 1u)
      h = hashMix(h, uavUsed);

    for (uint32_t m = cbUsed; m; m &= m - 1u) {
      UINT i = std::countr_zero(m);
      lookup(b.cb[i], cbs[i]);
      h = hashMix(hashMix(h, reinterpret_cast<uintptr_t>(b.cb[i])), cbs[i].offset ^ cbs[i].r);
    }

    for (uint32_t m = srvUsed; m; m &= m - 1u) {
      UINT i = std::countr_zero(m);
      lookup(b.srv[i], srvs[i]);
      h = hashMix(hashMix(h, reinterpret_cast<uintptr_t>(b.srv[i])), srvs[i].offset ^ srvs[i].r);

      // Target and UAV copies change state during a census: the draw path moves the ones this stage reads
      if (srvs[i].flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                         | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        out.reads[out.readCount++] = srvs[i].resource;
    }

    if (stage == 2u) {
      for (UINT i = 0; i < TableUav; i++)
        h = hashMix(h, reinterpret_cast<uintptr_t>(b.uav[i]));
    }

    stamp(t2);
    auto timed = [&] {
      if (!sample)
        return;

      ::QueryPerformanceCounter(&t3);
      g_ticks[0] += uint64_t(t1.QuadPart - t0.QuadPart);
      g_ticks[1] += uint64_t(t2.QuadPart - t1.QuadPart);
      g_ticks[2] += uint64_t(t3.QuadPart - t2.QuadPart);
    };

    if (auto it = g_tables.find(h); it != g_tables.end() && stage != 2u) {
      g_reused++;
      out.table = gpuAt(g_heap.Get(), g_inc, it->second);
      out.ok = samplersOk;
      timed();
      return out;
    }

    // shortcut: compute tables are never reused (their written copies are found while writing the UAVs); dispatches
    // are a few hundred per frame
    UINT size = TableCbv + TableSrv + (stage >= 1u ? TableUav : 0u);

    if (g_used + size > g_segmentEnd) {
      for (auto cb : b.cb)
        g_results[SlotCbv][cb ? RHeapFull : REmpty]++;

      for (auto srv : b.srv)
        g_results[SlotSrv][srv ? RHeapFull : REmpty]++;

      return out;
    }

    UINT first = g_used;
    g_used += size;

    if (stage != 2u)
      g_tables.emplace(h, first);

    g_built++;

    // The slots skipped above stay as they were: a table writes about 8 of its 46 slots instead of all of them
    for (uint32_t m = cbUsed; m; m &= m - 1u) {
      UINT i = std::countr_zero(m);
      g_results[SlotCbv][writeCbv(device, cbs[i], at(g_heap.Get(), g_inc, first + i))]++;
    }

    for (uint32_t m = srvUsed; m; m &= m - 1u) {
      UINT i = std::countr_zero(m);
      g_results[SlotSrv][writeSrv(device, b.srv[i], srvs[i], at(g_heap.Get(), g_inc, first + TableCbv + i))]++;
    }

    // The Hw state cache keeps no pixel shader UAVs (none seen bound): null ones keep the table valid
    for (uint32_t m = stage == 1u ? uavUsed : 0u; m; m &= m - 1u)
      nullUav(device, at(g_heap.Get(), g_inc, first + TableCbv + TableSrv + std::countr_zero(m)));

    for (UINT i = 0; i < (stage == 2u ? TableUav : 0u); i++) {
      ID3D12Resource* written = nullptr;
      g_results[SlotUav][writeUav(device, b.uav[i], at(g_heap.Get(), g_inc, first + TableCbv + TableSrv + i), written)]++;

      if (written)
        out.writes[out.writeCount++] = written;
    }

    out.table = gpuAt(g_heap.Get(), g_inc, first);
    out.ok = samplersOk;
    timed();
    return out;
  }


  void tablesHeaps(ID3D12DescriptorHeap*& resources, ID3D12DescriptorHeap*& samplers) {
    resources = g_heap.Get();
    samplers = g_samplerHeap.Get();
  }


  void tablesReport(std::vector<std::string>& lines, double scale) {
    if (!g_heap || !g_draws)
      return;

    char buf[700];
    snprintf(buf, sizeof(buf), "  tables: %llu draws -> %llu VS / PS tables built, %llu reused, %u of %u descriptors; "
      "%u sampler tables (%llu new)", static_cast<unsigned long long>(g_draws), static_cast<unsigned long long>(g_built),
      static_cast<unsigned long long>(g_reused), g_used % SegmentSize, SegmentSize, uint32_t(g_samplerSets.size()),
      static_cast<unsigned long long>(g_samplerBuilt));
    lines.push_back(buf);

    LARGE_INTEGER freq;
    ::QueryPerformanceFrequency(&freq);
    snprintf(buf, sizeof(buf), "  tables time: sampler tables %.2f ms, lookups and hash %.2f ms, find or build %.2f ms",
      scale * 1000.0 * double(g_ticks[0]) / double(freq.QuadPart), scale * 1000.0 * double(g_ticks[1]) / double(freq.QuadPart),
      scale * 1000.0 * double(g_ticks[2]) / double(freq.QuadPart));
    lines.push_back(buf);

    for (uint32_t s = 0; s < SlotCount; s++) {
      int n = snprintf(buf, sizeof(buf), "    %-7s slots |", SlotName[s]);

      for (uint32_t r = 0; r < ResultCount; r++) {
        if (g_results[s][r] && n < int(sizeof(buf)))
          n += snprintf(buf + n, sizeof(buf) - n, " %s %llu,", ResultName[r], static_cast<unsigned long long>(g_results[s][r]));
      }

      lines.push_back(buf);
    }

    if (g_firstBad[0])
      lines.push_back(std::string("    first view that did not fit: ") + g_firstBad);

    if (g_firstFormat[0])
      lines.push_back(std::string("    first view in another format: ") + g_firstFormat);
  }

}
