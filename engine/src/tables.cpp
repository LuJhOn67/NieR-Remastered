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
#include <unordered_set>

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
    constexpr UINT FrameSegments = FrameSlots + 1u;  // the GPU may still read the last ones; one more for a draw recorded as the frame changes
    constexpr UINT SegmentSize = ResourceDescriptors / FrameSegments;   // 250000: one frame needed 119424 at 3726 draws with CBVs and SRVs in one table
    constexpr UINT SamplerDescriptors = 2048u;       // the D3D12 limit of a shader-visible sampler heap

    enum Result : uint32_t { ROk, REmpty, RUnregistered, RNoCopy, RStale, RUnaligned, RBadView, RFormat, RSrgb,
                             RHeapFull, ResultCount };
    const char* const ResultName[ResultCount] = { "ok", "empty", "not registered", "no DX12 copy", "stale or not written yet",
      "ring offset not a whole element", "view does not fit the copy", "format differs (copy's format used)",
      "only sRGB / linear differs (copy's used)", "heap full" };

    enum Slot : uint32_t { SlotCbv, SlotSrv, SlotSampler, SlotUav, SlotCount };
    const char* const SlotName[SlotCount] = { "CBV", "SRV", "sampler", "UAV" };

    // Render thread, with the bindings lock held (census only): no lock of its own
    ComPtr<ID3D12DescriptorHeap>       g_heap, g_samplerHeap;
    UINT                               g_inc = 0, g_samplerInc = 0, g_used = 0, g_segmentEnd = 0;
    std::vector<SamplerSet>            g_samplerSets;     // the tables in the sampler heap, kept from census to census
    bool                               g_failed = false;
    std::unordered_set<uint32_t>       g_missLogged;           // each kind of miss is logged once
    bool                               g_skipUnused = false;   // binding tier 3: slots a shader never reads can stay unwritten
    std::vector<TableCb> g_cbsOf[FrameSegments];   // per part of the heap, for a GPU hang report
    UINT g_part = 0;
    std::unordered_map<uint64_t, UINT> g_cbvTables, g_srvTables;   // content -> first descriptor (this census), all stages
    // The SRV table each stage had last. The next draw mostly has the same textures: then nothing is looked up or hashed.
    // Kept only when every view's copy was found and none is in the ring; good until g_copyVersion moves or the frame ends
    struct LastSrvs {
      bool            valid = false;
      uint32_t        srvUsed, uavUsed;
      const void*     srv[TableSrv];
      UINT            first;
      ID3D12Resource* reads[TableSrv];
      uint32_t        readCount;
    };
    LastSrvs                           g_lastSrvs[2];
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
    uint64_t                           g_draws, g_cbvBuilt, g_cbvReused, g_srvBuilt, g_srvReused, g_srvSame, g_samplerBuilt;
    uint64_t                           g_ticks[3];             // QueryPerformanceCounter time: sampler table, lookups + hash, find or build
    char                               g_firstBad[160];   // the first view that did not fit, for the log
    char                               g_firstFormat[160]; // the first view whose format the copy cannot take
    char                               g_firstMiss[160];   // the first view without a copy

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

    // Whether the copy is in the ring, so its place changes with every write
    // compute: may read a buffer no dispatch wrote yet (zeros). The game fills some from the CPU (particle emission) and
    // eye adaptation reads last frame's result: waiting for a first write would stop those dispatches for good
    bool lookup(const void* obj, Found& f, bool compute = false) {
      f = { REmpty, D3D12_RESOURCE_FLAG_NONE, nullptr, 0, 0 };

      if (!obj)
        return false;

      auto it = g_found.find(obj);
      Known k = { };

      if (it != g_found.end()) {
        k = it->second;

        if (!k.ring) {
          f = k.found;
          return false;
        }
      } else {
        if (!bindFind(obj, k.key, k.kind)) {
          f.r = RUnregistered;
          return false;
        }

        k.ring = k.kind == BindKind::DynamicCB || k.kind == BindKind::DynamicBuffer || k.kind == BindKind::Structured;
      }

      DxCopy copy;

      DxFind found = dx12FindCopy(k.kind, k.key, copy);

      if (found == DxFind::Ok || (found == DxFind::Stale && compute && copy.resource))
        f = { ROk, copy.flags, copy.resource.Get(), copy.offset, copy.size };
      else
        f.r = found == DxFind::Stale ? RStale : RNoCopy;

      // A miss is not kept: the copy may come later in the frame. Nor is an unwritten one: a draw must still see that
      if (it == g_found.end() && (k.ring || found == DxFind::Ok)) {
        k.found = f;
        g_found.emplace(obj, k);
      }

      return k.ring;
    }

    // The copy is part of the key: an object whose copy was made again needs a new descriptor
    uint64_t slotKey(uint64_t h, const void* obj, const Found& f) {
      return hashMix(hashMix(hashMix(h, reinterpret_cast<uintptr_t>(obj)), reinterpret_cast<uintptr_t>(f.resource)), f.offset ^ f.r);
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

    void noteMiss(const void* obj) {
      auto view = static_cast<ID3D11ShaderResourceView*>(const_cast<void*>(obj));
      D3D11_SHADER_RESOURCE_VIEW_DESC vd;
      view->GetDesc(&vd);
      ComPtr<ID3D11Resource> res;
      ComPtr<ID3D11Texture2D> tex;
      view->GetResource(&res);
      D3D11_TEXTURE2D_DESC td = { };

      if (res && SUCCEEDED(res.As(&tex)))
        tex->GetDesc(&td);

      const void* key = nullptr;
      BindKind kind = BindKind::Count;
      bindFind(obj, key, kind);
      snprintf(g_firstMiss, sizeof(g_firstMiss), "view dim %u format %u, registered as kind %u, 2D texture %ux%u x%u mips %u format %u "
        "samples %u usage %u bind %X", uint32_t(vd.ViewDimension), uint32_t(vd.Format), uint32_t(kind), td.Width, td.Height,
        td.ArraySize, td.MipLevels, uint32_t(td.Format), td.SampleDesc.Count, uint32_t(td.Usage), td.BindFlags);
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
    // fields). An append / counter view gets the counter kept with the copy (dx12Counter)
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

      if (!res || dx12FindCopy(BindKind::GpuResource, res.Get(), copy) == DxFind::NoCopy || !copy.resource) {
        nullUav(device, dst);
        return RNoCopy;
      }

      if (!(copy.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) || copy.offset) {
        nullUav(device, dst);
        return RBadView;
      }

      ComPtr<ID3D12Resource> counter;
      D3D12_UNORDERED_ACCESS_VIEW_DESC d = { };
      d.Format = vd.Format;
      d.ViewDimension = D3D12_UAV_DIMENSION(vd.ViewDimension);

      switch (vd.ViewDimension) {
        case D3D11_UAV_DIMENSION_BUFFER: {
          if (vd.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER))
            counter = dx12Counter(copy.resource.Get(), device);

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

      device->CreateUnorderedAccessView(copy.resource.Get(), counter.Get(), &d, dst);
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


  ComPtr<ID3D12RootSignature> tablesRootSignature(ID3D12Device* device, bool compute) {
    auto range = [](D3D12_DESCRIPTOR_RANGE_TYPE type, UINT count) {
      D3D12_DESCRIPTOR_RANGE r = { };
      r.RangeType = type;
      r.NumDescriptors = count;
      r.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
      return r;
    };
    D3D12_DESCRIPTOR_RANGE cbvs[] = { range(D3D12_DESCRIPTOR_RANGE_TYPE_CBV, TableCbv) };
    D3D12_DESCRIPTOR_RANGE srvs[] = { range(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, TableSrv), range(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, TableUav) };
    D3D12_DESCRIPTOR_RANGE samplers[] = { range(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, TableSamplers) };

    D3D12_ROOT_PARAMETER params[2u * RootTables] = { };
    auto stage = [&](D3D12_ROOT_PARAMETER* p, D3D12_SHADER_VISIBILITY v) {
      auto table = [&](RootTable t, const D3D12_DESCRIPTOR_RANGE* r, UINT n) {
        p[t].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[t].DescriptorTable = { n, r };
        p[t].ShaderVisibility = v;
      };
      table(RootCbvs, cbvs, 1);
      // No UAVs for the VS: below binding tier 3 they would have to be written, and tier 1 allows 8 over all stages
      table(RootSrvs, srvs, v == D3D12_SHADER_VISIBILITY_VERTEX ? 1u : 2u);
      table(RootSamplers, samplers, 1);
    };

    D3D12_ROOT_SIGNATURE_DESC desc = { };
    desc.pParameters = params;

    if (compute) {
      stage(params, D3D12_SHADER_VISIBILITY_ALL);
      desc.NumParameters = RootTables;
    } else {
      stage(params, D3D12_SHADER_VISIBILITY_VERTEX);
      stage(params + RootTables, D3D12_SHADER_VISIBILITY_PIXEL);
      desc.NumParameters = 2u * RootTables;
      desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    }

    ComPtr<ID3DBlob> blob, error;
    ComPtr<ID3D12RootSignature> root;

    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error))
     || FAILED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root))))
      log("dx12: %s root signature FAILED%s%s", compute ? "compute" : "graphics", error ? ": " : "",
        error ? static_cast<const char*>(error->GetBufferPointer()) : "");

    return root;
  }


  std::vector<TableCb> tablesCbs(uint64_t table) {
    std::vector<TableCb> out;

    for (auto& part : g_cbsOf) {
      for (auto& cb : part) {
        if (cb.table == table)
          out.push_back(cb);
      }
    }

    return out;
  }


  void tablesBegin() {
    static UINT part = 0;   // counts our frames, not the game's: its number can jump and land on a part still in use
    g_cbvTables.clear();
    g_srvTables.clear();
    g_lastSrvs[0].valid = g_lastSrvs[1].valid = false;
    g_resDesc.clear();
    g_samplerCache.clear();
    g_samplerTableOf.clear();
    g_found.clear();
    g_part = part++ % FrameSegments;
    g_cbsOf[g_part].clear();
    g_used = g_part * SegmentSize;
    g_segmentEnd = g_used + SegmentSize;
    g_draws = g_cbvBuilt = g_cbvReused = g_srvBuilt = g_srvReused = g_srvSame = g_samplerBuilt = 0;
    std::memset(g_ticks, 0, sizeof(g_ticks));
    std::memset(g_results, 0, sizeof(g_results));
    g_firstBad[0] = g_firstFormat[0] = g_firstMiss[0] = 0;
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
      out.table[RootSamplers] = gpuAt(g_samplerHeap.Get(), g_samplerInc, samplers);

    stamp(t1);

    // Read before any lookup: a change during this draw clears the cache on the next one
    if (uint32_t version = g_copyVersion.load(); version != g_foundVersion) {
      g_found.clear();
      g_lastSrvs[0].valid = g_lastSrvs[1].valid = false;
      g_foundVersion = version;
    }

    // Identical tables are built once: same objects and, for ring copies, the same version (the game rewrites a
    // constant buffer between draws, each write lands somewhere else in the ring)
    Found cbs[TableCbv], srvs[TableSrv];

    // Tier 3: a slot the shader never reads is neither looked up, hashed nor written (it stays as it was)
    const uint32_t cbUsed = (g_skipUnused ? b.cbUsed : ~0u) & ((1u << TableCbv) - 1u);
    const uint32_t srvUsed = g_skipUnused ? uint32_t(b.srvUsed) : ~0u;
    const uint32_t uavUsed = stage == 0u ? 0u : (g_skipUnused ? uint32_t(b.uavUsed) : ~0u) & ((1u << TableUav) - 1u);

    // Which slots the shader reads is part of the keys: a table that skipped a slot must not serve a shader that reads it
    uint64_t cbvKey = hashMix(0, cbUsed);

    for (uint32_t m = cbUsed; m; m &= m - 1u) {
      UINT i = std::countr_zero(m);
      lookup(b.cb[i], cbs[i]);
      cbvKey = slotKey(cbvKey, b.cb[i], cbs[i]);
    }

    LastSrvs* last = stage < 2u ? &g_lastSrvs[stage] : nullptr;
    bool same = last && last->valid && last->srvUsed == srvUsed && last->uavUsed == uavUsed;

    for (uint32_t m = srvUsed; m && same; m &= m - 1u) {
      UINT i = std::countr_zero(m);
      same = last->srv[i] == b.srv[i];
    }

    uint64_t srvKey = hashMix(hashMix(0, srvUsed), uavUsed);
    bool steady = true;   // every view's copy is found and stays where it is

    if (same) {
      out.readCount = last->readCount;
      std::copy_n(last->reads, last->readCount, out.reads);
    }

    for (uint32_t m = same ? 0u : srvUsed; m; m &= m - 1u) {
      UINT i = std::countr_zero(m);
      bool ring = lookup(b.srv[i], srvs[i], stage == 2u);
      steady = steady && !ring && (srvs[i].r == ROk || srvs[i].r == REmpty);
      srvKey = slotKey(srvKey, b.srv[i], srvs[i]);

      // Target and UAV copies change state during a census: the draw path moves the ones this stage reads
      if (srvs[i].flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                         | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        out.reads[out.readCount++] = srvs[i].resource;
    }

    // Null in place of a missing input can hang the GPU (dx12Written): no tables, so the caller skips this draw
    bool missing = false;
    auto check = [&](uint32_t used, const Found* f, Slot slot) {
      for (uint32_t m = used; m; m &= m - 1u) {
        UINT i = std::countr_zero(m);

        if (f[i].r == ROk || f[i].r == REmpty)
          continue;

        missing = true;
        g_results[slot][f[i].r]++;

        if (slot == SlotSrv && !g_firstMiss[0])
          noteMiss(b.srv[i]);

        if (g_missLogged.insert(stage << 24 | slot << 16 | i << 8 | f[i].r).second)
          log("dx12 tables: %s skipped, %s slot %u: %s", stage == 2u ? "dispatch" : stage ? "draw (PS)" : "draw (VS)",
            SlotName[slot], i, ResultName[f[i].r]);
      }
    };
    // Below tier 3 the slots the shader never reads are filled too: a miss there does not matter
    check(cbUsed & b.cbUsed, cbs, SlotCbv);
    check(same ? 0u : srvUsed & uint32_t(b.srvUsed), srvs, SlotSrv);

    // No table to write the UAVs into: only name the copies
    auto nameWrites = [&] {
      for (uint32_t m = stage == 2u ? uavUsed : 0u; m; m &= m - 1u) {
        auto view = static_cast<ID3D11UnorderedAccessView*>(const_cast<void*>(b.uav[std::countr_zero(m)]));
        ComPtr<ID3D11Resource> res;
        DxCopy copy;

        if (view)
          view->GetResource(&res);

        if (res && dx12FindCopy(BindKind::GpuResource, res.Get(), copy) != DxFind::NoCopy && copy.resource)
          out.writes[out.writeCount++] = copy.resource.Get();
      }
    };

    if (missing) {
      nameWrites();
      return out;
    }

    stamp(t2);

    // The table's first descriptor, UINT_MAX when this frame's part of the heap is full; fresh: it has to be written
    auto tableFor = [](std::unordered_map<uint64_t, UINT>& tables, uint64_t key, UINT size, bool& fresh) {
      if (auto it = tables.find(key); it != tables.end()) {
        fresh = false;
        return it->second;
      }

      fresh = g_used + size <= g_segmentEnd;

      if (!fresh)
        return UINT_MAX;

      UINT first = g_used;
      g_used += size;
      tables.emplace(key, first);
      return first;
    };

    bool fresh = false;
    const UINT cbvs = tableFor(g_cbvTables, cbvKey, TableCbv, fresh);

    if (fresh) {
      g_cbvBuilt++;

      // The slots skipped above stay as they were
      for (uint32_t m = cbUsed; m; m &= m - 1u) {
        UINT i = std::countr_zero(m);
        g_results[SlotCbv][writeCbv(device, cbs[i], at(g_heap.Get(), g_inc, cbvs + i))]++;
        g_cbsOf[g_part].push_back({ g_heap->GetGPUDescriptorHandleForHeapStart().ptr + uint64_t(cbvs) * g_inc,
          cbs[i].r == ROk ? cbs[i].resource : nullptr, cbs[i].offset, cbs[i].size, i });
      }
    } else if (cbvs == UINT_MAX) {
      g_results[SlotCbv][RHeapFull]++;
    } else {
      g_cbvReused++;
    }

    UINT views;

    if (same) {
      views = last->first;
      fresh = false;
      g_srvSame++;
    } else {
      // shortcut: compute's SRV / UAV tables are never reused (their written copies are found while writing the UAVs);
      // dispatches are a few hundred per frame. The heap position makes their keys one of a kind
      views = tableFor(g_srvTables, stage == 2u ? hashMix(srvKey, g_used + 1u) : srvKey, TableSrv + TableUav, fresh);

      if (views == UINT_MAX) {
        g_results[SlotSrv][RHeapFull]++;
        nameWrites();
      } else
        (fresh ? g_srvBuilt : g_srvReused)++;
    }

    if (fresh) {
      for (uint32_t m = srvUsed; m; m &= m - 1u) {
        UINT i = std::countr_zero(m);
        Result r = writeSrv(device, b.srv[i], srvs[i], at(g_heap.Get(), g_inc, views + i));
        g_results[SlotSrv][r]++;

        // Drawn with an empty view in its place
        if ((r == RUnaligned || r == RBadView) && g_missLogged.insert(stage << 24 | SlotSrv << 16 | i << 8 | r).second)
          log("dx12 tables: stage %u drawn without SRV slot %u: %s", stage, i, ResultName[r]);
      }

      // The Hw state cache keeps no pixel shader UAVs (none seen bound): null ones keep the table valid
      for (uint32_t m = stage == 1u ? uavUsed : 0u; m; m &= m - 1u)
        nullUav(device, at(g_heap.Get(), g_inc, views + TableSrv + std::countr_zero(m)));

      for (uint32_t m = stage == 2u ? uavUsed : 0u; m; m &= m - 1u) {
        UINT i = std::countr_zero(m);
        ID3D12Resource* written = nullptr;
        g_results[SlotUav][writeUav(device, b.uav[i], at(g_heap.Get(), g_inc, views + TableSrv + i), written)]++;

        if (written)
          out.writes[out.writeCount++] = written;
      }
    }

    if (last && !same) {
      last->valid = steady && views != UINT_MAX;
      last->srvUsed = srvUsed;
      last->uavUsed = uavUsed;
      last->first = views;
      last->readCount = out.readCount;
      std::copy_n(b.srv, TableSrv, last->srv);
      std::copy_n(out.reads, out.readCount, last->reads);
    }

    out.ok = samplersOk && cbvs != UINT_MAX && views != UINT_MAX;

    if (out.ok) {
      out.table[RootCbvs] = gpuAt(g_heap.Get(), g_inc, cbvs);
      out.table[RootSrvs] = gpuAt(g_heap.Get(), g_inc, views);
    }

    if (sample) {
      ::QueryPerformanceCounter(&t3);
      g_ticks[0] += uint64_t(t1.QuadPart - t0.QuadPart);
      g_ticks[1] += uint64_t(t2.QuadPart - t1.QuadPart);
      g_ticks[2] += uint64_t(t3.QuadPart - t2.QuadPart);
    }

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
    snprintf(buf, sizeof(buf), "  tables: %llu draws -> CBV %llu built, %llu reused; SRV %llu built, %llu reused, %llu same as the "
      "last draw's; %u of %u descriptors; %u sampler tables (%llu new)", static_cast<unsigned long long>(g_draws),
      static_cast<unsigned long long>(g_cbvBuilt), static_cast<unsigned long long>(g_cbvReused),
      static_cast<unsigned long long>(g_srvBuilt), static_cast<unsigned long long>(g_srvReused),
      static_cast<unsigned long long>(g_srvSame), g_used % SegmentSize, SegmentSize, uint32_t(g_samplerSets.size()),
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

    if (g_firstMiss[0])
      lines.push_back(std::string("    first view without a copy: ") + g_firstMiss);

    if (g_firstFormat[0])
      lines.push_back(std::string("    first view in another format: ") + g_firstFormat);
  }

}
