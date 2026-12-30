#include "drawpath.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "bindings.h"
#include "dx12.h"
#include "fixedstate.h"
#include "frame.h"
#include "hooks.h"
#include "log.h"
#include "preview.h"
#include "slotkeep.h"
#include "texeldiff.h"
#include "watch.h"

namespace nier {

  namespace {

    using Microsoft::WRL::ComPtr;

    // Hw context offsets (FINDINGS "Hw layer ABI"): state cache VB table, offsets, strides; index buffer impl
    // {ID3D11Buffer*, DXGI_FORMAT}; the index start the game adds to every indexed draw
    constexpr size_t VertexBuffers = 0xC0, VertexOffsets = 0x100, VertexStrides = 0x120;
    constexpr size_t IndexBufferImpl = 0x148, IndexStart = 0x150;
    constexpr UINT   DsvSlots = 256u;   // target views per census, each heap

    enum Skip : uint32_t { SkipNotReady, SkipNoList, SkipKind, SkipTables, SkipPso, SkipTarget, SkipFeedback, SkipBuffer, SkipCount };
    const char* const SkipName[SkipCount] = { "not ready on DX12", "no open command list", "indirect / patch draw", "tables not built or input missing",
      "no PSO", "target without copy or view", "reads a target it draws to", "buffer without copy" };

    // Render thread, census frame
    std::atomic<bool>                               g_recording;
    ComPtr<ID3D12DescriptorHeap>                    g_dsvHeap, g_rtvHeap;
    UINT                                            g_dsvInc = 0, g_rtvInc = 0;
    std::unordered_map<const void*, UINT>           g_dsvOf, g_rtvOf;   // D3D11 view -> slot (this census)
    // Target parts already cleared this census: {copy, mip, first slice}. Views of one texture share it, so the
    // clear goes by the part, or a second view (a read-only DSV, another RTV) would wipe what was drawn before
    std::set<std::tuple<ID3D12Resource*, UINT, UINT>> g_cleared;

    // {mip, first slice} of a view (D3D11 RTV and DSV descs keep these at the same place); a multisampled one has no mips
    std::pair<UINT, UINT> partOf(const D3D11_RENDER_TARGET_VIEW_DESC& vd) {
      if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY)
        return { vd.Texture2DArray.MipSlice, vd.Texture2DArray.FirstArraySlice };

      return { vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D ? vd.Texture2D.MipSlice : 0u, 0u };
    }

    std::pair<UINT, UINT> partOf(const D3D11_DEPTH_STENCIL_VIEW_DESC& vd) {
      if (vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY)
        return { vd.Texture2DArray.MipSlice, vd.Texture2DArray.FirstArraySlice };

      return { vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D ? vd.Texture2D.MipSlice : 0u, 0u };
    }

    bool firstUse(ID3D12Resource* r, std::pair<UINT, UINT> part) {
      return g_cleared.emplace(r, part.first, part.second).second;
    }
    // Depth parts the game cleared or copied into this frame, and those drawn on without either: they hold what an
    // earlier frame drew. The game may want that, or a clear was missed
    std::set<std::tuple<ID3D12Resource*, UINT, UINT>> g_depthFresh;
    uint32_t                                        g_depthOld = 0;
    std::string                                     g_depthOldList;    // the first few
    uint64_t                                        g_heapsList = 0;   // the list id our heaps were set on
    uint64_t                                        g_bound[2u * RootTables] = { };   // the graphics tables bound on list g_boundList
    uint64_t                                        g_boundList = 0;
    // Census draws by target set (RT count, first RT format, DSV format, viewport size): where the passes are
    std::unordered_map<uint64_t, uint64_t>          g_targetSets;
    uint64_t                                        g_recorded = 0, g_skipped[SkipCount] = { };
    uint64_t                                        g_clears = 0, g_clearsSkipped = 0, g_copies = 0, g_copiesSkipped = 0, g_scissorEmpty = 0;
    enum DispatchSkip : uint32_t { DsNoList, DsShader, DsPso, DsTables, DsFeedback, DsArgs, DsCount };
    std::atomic<uint64_t>                           g_skippedAll[SkipCount], g_skipFrames;   // every frame, until the next report

    const char* const DispatchSkipName[DsCount] = { "no open command list", "CS bytecode unknown", "no compute PSO",
      "tables not built or input missing", "reads a copy it writes", "indirect args without copy" };
    uint64_t                                        g_dispatches = 0, g_dispatchSkipped[DsCount] = { };

    // A compared target, copied on both sides: one of the first MaxCompared depth views drawn (scene depth, shadow
    // cascades) when its pass ends, or a colour target (dsv null) when the frame ends
    constexpr size_t MaxCompared = 4u, MaxColors = 32u;

    struct Compare {
      ComPtr<ID3D11Resource>  game;
      ComPtr<ID3D12Resource>  ours;
      const void*             dsv = nullptr;   // the view its draws used
      UINT                    sub = 0, width = 0, height = 0, draws = 0, samples = 1;
      UINT                    bySlot[6] = { };  // the draws by kind: Draw, DrawIndexed, 2 instanced, 2 indirect
      DXGI_FORMAT             format = DXGI_FORMAT_UNKNOWN;
      float                   clear = 1.0f;
      bool                    captured = false;
      ComPtr<ID3D11Texture2D> staging;          // game side
      ID3D11DeviceContext*    stagingCtx = nullptr;
      ComPtr<ID3D12Resource>  readback;         // our side
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = { };
      uint64_t                fence = 0;        // our frame that holds the copy
      const char*             endedBy = "the end of the census frame";
      std::vector<uint8_t>    gameBytes;        // rows without padding, once the game's copy is read
      bool                    read = false;
    };
    std::vector<Compare> g_cmps, g_colors;   // g_colors: in the order the frame first draws on them
    std::vector<Compare> g_pending;          // of an ended frame, until the game's copies are read
    std::atomic<bool>    g_compareOn{ true };
    bool                 g_chained = false;   // drawing every frame: only then do colour targets hold what the game's hold
    // The targets, viewport, scissor and references of the last recorded draw, kept while drawStateVersion() stays: most
    // draws change none of them, and reading them back from D3D11 every time costs calls. Drawing every frame only
    struct DrawState {
      uint64_t                    key = 0;          // drawStateVersion(), 0 = not usable
      uint32_t                    version = 0;      // g_copyVersion
      uint64_t                    list = 0;         // the list they are set on
      bool                        hasDepth = false, emptyScissor = false;
      uint32_t                    rtCount = 0;
      DxCopy                      depth, rt[8];
      D3D12_CPU_DESCRIPTOR_HANDLE dsv = { }, rtvs[8] = { };
      D3D12_VIEWPORT              viewport = { };
      D3D12_RECT                  scissor = { };
      UINT                        ref = 0;
      FLOAT                       blend[4] = { };
    };
    DrawState            g_state;
    bool                 g_lastSkipped = false;    // the frame's last draw so far was not recorded
    uint64_t             g_lateBefore = 0;         // dx12WaitsLate() when the frame began
    uint64_t             g_stateReads = 0, g_stateChecks = 0, g_stateWrong = 0;
    const void*          g_lastDsv = nullptr;   // depth view of the last recorded draw
    uint32_t             g_cutoff = 0, g_censusNo = 0;   // diagnosis: compare each pass after its first K draws (0 = all)

    Compare* cmpOf(const void* dsv) {
      for (auto& c : g_cmps) {
        if (c.dsv == dsv)
          return &c;
      }

      return nullptr;
    }
    std::atomic<bool> g_waiting{ false };        // drawPathEnd ran, the game's copy is not read yet
    std::string       g_line;                    // its counts line

    // Handed to the reporter thread
    std::mutex             g_outLock;
    std::vector<Compare>   g_out;
    LARGE_INTEGER          g_outTime = { };
    bool                   g_outReady = false;
    std::vector<char>      g_summary;            // counts line of the census that made it

    bool fourBytes(DXGI_FORMAT f) {
      switch (f) {
        case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R24G8_TYPELESS: case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
          return true;
        default:
          return false;
      }
    }

    bool float32(DXGI_FORMAT f) {
      return f == DXGI_FORMAT_R32_TYPELESS || f == DXGI_FORMAT_D32_FLOAT || f == DXGI_FORMAT_R32_FLOAT;
    }

    float depthOf(uint32_t texel, bool isFloat) {
      if (isFloat) {
        float v;
        std::memcpy(&v, &texel, sizeof(v));
        return v;
      }

      return float(texel & 0xFFFFFFu) / 16777215.0f;
    }

    bool dsvHeap(ID3D12Device* device) {
      if (g_dsvHeap)
        return true;

      D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, DsvSlots, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
      D3D12_DESCRIPTOR_HEAP_DESC rd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, DsvSlots, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };

      if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dsvHeap)))
       || FAILED(device->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_rtvHeap)))) {
        g_dsvHeap.Reset();
        return false;
      }

      g_dsvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
      g_rtvInc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      return true;
    }

    // The DX12 RTV for the game's view (2D, 2D array and multisampled 2D views only), cleared like the depth target on first use
    bool rtvFor(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D11RenderTargetView* view,
        ID3D12Resource* ours, float clear, D3D12_CPU_DESCRIPTOR_HANDLE& out) {
      if (!dsvHeap(device))
        return false;

      auto it = g_rtvOf.find(view);

      if (it == g_rtvOf.end()) {
        if (g_rtvOf.size() >= DsvSlots)
          return false;

        D3D11_RENDER_TARGET_VIEW_DESC vd;
        view->GetDesc(&vd);
        D3D12_RENDER_TARGET_VIEW_DESC d = { };
        d.Format = vd.Format;

        if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D) {
          d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
          d.Texture2D.MipSlice = vd.Texture2D.MipSlice;
        } else if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) {
          d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
          d.Texture2DArray.MipSlice = vd.Texture2DArray.MipSlice;
          d.Texture2DArray.FirstArraySlice = vd.Texture2DArray.FirstArraySlice;
          d.Texture2DArray.ArraySize = vd.Texture2DArray.ArraySize;
        } else if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS) {
          d.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        } else {
          return false;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(g_rtvOf.size()) * g_rtvInc;
        device->CreateRenderTargetView(ours, &d, h);
        it = g_rtvOf.emplace(view, UINT(g_rtvOf.size())).first;
        const float color[4] = { clear, clear, clear, clear };

        if (firstUse(ours, partOf(vd)))
          list->ClearRenderTargetView(h, color, 0, nullptr);
      }

      out = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
      out.ptr += SIZE_T(it->second) * g_rtvInc;
      return true;
    }

    // The DX12 DSV for the game's view (D3D11 and D3D12 DSV descs share their fields and enum values); cleared the
    // first time this census uses it, since the game's own clear is not recorded
    bool dsvFor(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D11DepthStencilView* view,
        ID3D12Resource* ours, float clear, D3D12_CPU_DESCRIPTOR_HANDLE& out) {
      if (!dsvHeap(device))
        return false;

      auto it = g_dsvOf.find(view);

      if (it == g_dsvOf.end()) {
        if (g_dsvOf.size() >= DsvSlots)
          return false;

        D3D11_DEPTH_STENCIL_VIEW_DESC vd;
        view->GetDesc(&vd);
        D3D12_DEPTH_STENCIL_VIEW_DESC d = { };
        d.Format = vd.Format;
        d.ViewDimension = D3D12_DSV_DIMENSION(vd.ViewDimension);
        d.Flags = D3D12_DSV_FLAGS(vd.Flags);
        static_assert(sizeof(d.Texture2DArray) == sizeof(vd.Texture2DArray), "same DSV array layout");
        std::memcpy(&d.Texture2DArray, &vd.Texture2DArray, sizeof(d.Texture2DArray));

        D3D12_CPU_DESCRIPTOR_HANDLE h = g_dsvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(g_dsvOf.size()) * g_dsvInc;
        device->CreateDepthStencilView(ours, &d, h);
        it = g_dsvOf.emplace(view, UINT(g_dsvOf.size())).first;
        // A read-only view draws no depth and cannot be cleared: the part waits for a writable view
        if (!(d.Flags & (D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL))) {
          auto part = partOf(vd);

          if (g_depthFresh.emplace(ours, part.first, part.second).second && g_depthOld++ < 4u) {
            auto rd = ours->GetDesc();
            char one[80];
            snprintf(one, sizeof(one), " [%llux%u format %u mip %u slice %u]", static_cast<unsigned long long>(rd.Width),
              rd.Height, uint32_t(rd.Format), part.first, part.second);
            g_depthOldList += one;
          }

          if (firstUse(ours, part))
            list->ClearDepthStencilView(h, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, clear, 0, 0, nullptr);
        }
      }

      out = g_dsvHeap->GetCPUDescriptorHandleForHeapStart();
      out.ptr += SIZE_T(it->second) * g_dsvInc;
      return true;
    }

    // Our copy of a bound buffer: GPU address of byte 0 of the game's buffer, bytes from there
    // written = the copy when compute writes it (UAV flag): its state is tracked, the draw moves it
    bool bufferAt(const void* d3dBuffer, D3D12_GPU_VIRTUAL_ADDRESS& va, uint64_t& size, ID3D12Resource** written = nullptr) {
      const void* key;
      BindKind kind;
      DxCopy copy;

      if (!bindFind(d3dBuffer, key, kind) || dx12FindCopy(kind, key, copy) != DxFind::Ok || !copy.resource)
        return false;

      va = copy.resource->GetGPUVirtualAddress() + copy.offset;
      size = copy.size ? copy.size : copy.resource->GetDesc().Width - copy.offset;

      if (written)
        *written = (copy.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? copy.resource.Get() : nullptr;

      return true;
    }

    // ExecuteIndirect signatures for one D3D11-style draw or dispatch, made once
    ComPtr<ID3D12CommandSignature> g_sigs[D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH + 1];

    ID3D12CommandSignature* signatureFor(ID3D12Device* device, D3D12_INDIRECT_ARGUMENT_TYPE type) {
      ComPtr<ID3D12CommandSignature>& sig = g_sigs[type];

      if (!sig) {
        D3D12_INDIRECT_ARGUMENT_DESC arg = { };
        arg.Type = type;
        D3D12_COMMAND_SIGNATURE_DESC d = { };
        d.ByteStride = type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED ? sizeof(D3D12_DRAW_INDEXED_ARGUMENTS)
                     : type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW ? sizeof(D3D12_DRAW_ARGUMENTS) : sizeof(D3D12_DISPATCH_ARGUMENTS);
        d.NumArgumentDescs = 1;
        d.pArgumentDescs = &arg;
        device->CreateCommandSignature(&d, nullptr, IID_PPV_ARGS(&sig));
      }

      return sig.Get();
    }

    // Our GPU copy of a target, made now if the census has not made it yet
    bool copyOf(ID3D11Resource* game, DxCopy& out) {
      if (dx12FindCopy(BindKind::GpuResource, game, out) == DxFind::Ok && out.resource)
        return true;

      return dx12EnsureGpuResource(game) && dx12FindCopy(BindKind::GpuResource, game, out) == DxFind::Ok && out.resource;
    }

    // Which target a draw was refused for, once for each different case: the "left out" count alone does not say
    void noTarget(ID3D11View* view, const char* why) {
      static std::set<std::string> seen;   // render thread

      if (seen.size() >= 32u)
        return;

      ComPtr<ID3D11Resource> game;
      D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
      D3D11_TEXTURE2D_DESC d = { };

      if (view)
        view->GetResource(&game);

      if (game)
        game->GetType(&dim);

      if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D)
        static_cast<ID3D11Texture2D*>(game.Get())->GetDesc(&d);

      char line[200];
      snprintf(line, sizeof(line), "%s: dimension %d, %ux%u format %d bind %X array %u samples %u",
        why, int(dim), d.Width, d.Height, int(d.Format), d.BindFlags, d.ArraySize, d.SampleDesc.Count);

      if (seen.insert(line).second)
        log("dx12: draws left out, %s; %zu target and %zu depth views in use", line, g_rtvOf.size(), g_dsvOf.size());
    }

    // Our copy of an indirect args buffer: the mirror when the CPU wrote it, else the GPU copy. Not a ring version
    // (its place moves). unwritten: also one nothing wrote yet (to write it)
    bool argsCopy(ID3D11Resource* buffer, DxCopy& out, bool unwritten = false) {
      const void* key;
      BindKind kind;

      if (!buffer)
        return false;

      if (bindFind(buffer, key, kind) && kind == BindKind::StaticBuffer && dx12FindCopy(kind, key, out) == DxFind::Ok && out.resource)
        return true;

      return copyOf(buffer, out) || (unwritten && out.resource);
    }

    // Render / depth target copies are made in their target state (DEPTH_WRITE / RENDER_TARGET); a census frame
    // also reads them, so their state is tracked here and every one goes back home when the census ends
    struct Tracked {
      ComPtr<ID3D12Resource> res;
      D3D12_RESOURCE_STATES  now, home;
    };
    std::unordered_map<ID3D12Resource*, Tracked> g_states;

    D3D12_RESOURCE_STATES homeOf(ID3D12Resource* r) {
      auto f = r->GetDesc().Flags;
      return (f & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? D3D12_RESOURCE_STATE_DEPTH_WRITE
           : (f & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ? D3D12_RESOURCE_STATE_RENDER_TARGET
           : D3D12_RESOURCE_STATE_COMMON;
    }

    void barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
      D3D12_RESOURCE_BARRIER b = { };
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition.pResource = r;
      b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b.Transition.StateBefore = from;
      b.Transition.StateAfter = to;
      list->ResourceBarrier(1, &b);
    }

    void moveTo(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES to) {
      auto it = g_states.find(r);

      if (it == g_states.end()) {
        D3D12_RESOURCE_STATES home = homeOf(r);
        it = g_states.emplace(r, Tracked{ ComPtr<ID3D12Resource>(r), home, home }).first;
      }

      if (it->second.now != to) {
        barrier(list, r, it->second.now, to);
        it->second.now = to;
      }
    }

    void restoreStates(ID3D12GraphicsCommandList* list) {
      for (auto& [r, t] : g_states) {
        if (list && t.now != t.home) {
          barrier(list, r, t.now, t.home);
          frameRetire(ComPtr<ID3D12Resource>(r));   // this may be the next frame's list: the game may have released it already
        }
      }

      g_states.clear();
    }

    // snprintf onto a line that stops growing at its end (len never passes cap - 1)
    void addf(char* buf, size_t cap, int& len, const char* fmt, ...) {
      if (len < 0 || size_t(len) + 1u >= cap)
        return;

      va_list args;
      va_start(args, fmt);
      int n = vsnprintf(buf + len, cap - size_t(len), fmt, args);
      va_end(args);
      len = n < 0 ? len : int(std::min<size_t>(size_t(len) + size_t(n), cap - 1u));
    }

    // Viewport, scissor, stencil reference and blend factor: the Hw context applies them straight to D3D11
    void readFixed(ID3D11DeviceContext* d3d, DrawState& s) {
      D3D11_VIEWPORT vp = { };
      UINT n = 1;
      d3d->RSGetViewports(&n, &vp);
      s.viewport = { vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height, vp.MinDepth, vp.MaxDepth };
      s.scissor = { LONG(vp.TopLeftX), LONG(vp.TopLeftY), LONG(vp.TopLeftX + vp.Width), LONG(vp.TopLeftY + vp.Height) };
      s.emptyScissor = false;
      ComPtr<ID3D11RasterizerState> rs;
      d3d->RSGetState(&rs);
      D3D11_RASTERIZER_DESC rsd = { };

      if (rs)
        rs->GetDesc(&rsd);

      if (rsd.ScissorEnable) {
        D3D11_RECT r = { };
        n = 1;
        d3d->RSGetScissorRects(&n, &r);

        if (!n)
          r = { };            // scissor on with no rectangle: D3D11 draws nothing, so do we

        s.scissor = r;
        s.emptyScissor = r.right <= r.left || r.bottom <= r.top;
      }

      ComPtr<ID3D11DepthStencilState> dss;
      d3d->OMGetDepthStencilState(&dss, &s.ref);
      ComPtr<ID3D11BlendState> bs;
      UINT sampleMask = 0;
      d3d->OMGetBlendState(&bs, s.blend, &sampleMask);
    }

    // Does D3D11 still have what we kept? A state change that went around the counted Hw calls would show here
    bool stateHolds(ID3D11DeviceContext* d3d, const DrawState& s) {
      DrawState now;
      readFixed(d3d, now);
      ID3D11RenderTargetView* raw[8] = { };
      ID3D11DepthStencilView* depth = nullptr;
      d3d->OMGetRenderTargets(8, raw, &depth);
      auto isCopy = [](ID3D11View* v, const DxCopy& ours) {
        ComPtr<ID3D11Resource> res;
        DxCopy copy;
        v->GetResource(&res);
        return res && dx12FindCopy(BindKind::GpuResource, res.Get(), copy) == DxFind::Ok && copy.resource == ours.resource;
      };
      bool same = !std::memcmp(&now.viewport, &s.viewport, sizeof(s.viewport)) && !std::memcmp(&now.scissor, &s.scissor, sizeof(s.scissor))
        && now.ref == s.ref && !std::memcmp(now.blend, s.blend, sizeof(s.blend)) && !!depth == s.hasDepth;

      for (uint32_t i = 0; i < 8u; i++) {
        same = same && !!raw[i] == (i < s.rtCount) && (!raw[i] || isCopy(raw[i], s.rt[i]));

        if (raw[i])
          raw[i]->Release();
      }

      if (depth) {
        same = same && isCopy(depth, s.depth);
        depth->Release();
      }

      return same;
    }

    // The shader-visible heaps go on every list we record into: a frame change mid-census opens a new one
    void setHeaps(ID3D12GraphicsCommandList* list, uint64_t id) {
      if (id == g_heapsList)
        return;

      ID3D12DescriptorHeap* heaps[2];
      tablesHeaps(heaps[0], heaps[1]);
      list->SetDescriptorHeaps(2, heaps);
      g_heapsList = id;
    }

    // Copies the compared target on both sides (its pass just ended): DX12 into a readback buffer, D3D11 into a
    // staging texture read on the next frame
    void capture(Compare& c, const char* endedBy, ID3D12Device* device, ID3D12GraphicsCommandList* list,
        ID3D11DeviceContext* d3d) {
      c.captured = true;
      c.endedBy = endedBy;

      if (c.dsv ? !fourBytes(c.format) : !texelLayout(c.format))
        return;

      D3D12_RESOURCE_DESC rd = c.ours->GetDesc();
      UINT rows = 0;
      UINT64 rowSize = 0, total = 0;
      device->GetCopyableFootprints(&rd, c.sub, 1, 0, &c.footprint, &rows, &rowSize, &total);

      D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK };
      D3D12_RESOURCE_DESC bd = { };
      bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      bd.Width = total;
      bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
      bd.SampleDesc.Count = 1;
      bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&c.readback))))
        return;

      moveTo(list, c.ours.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);

      D3D12_TEXTURE_COPY_LOCATION dst = { c.readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
      dst.PlacedFootprint = c.footprint;
      D3D12_TEXTURE_COPY_LOCATION src = { c.ours.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
      src.SubresourceIndex = c.sub;
      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
      c.fence = frameFence();


      ComPtr<ID3D11Device> dev;
      d3d->GetDevice(&dev);
      D3D11_TEXTURE2D_DESC sd = { };
      sd.Width = c.width;
      sd.Height = c.height;
      sd.MipLevels = sd.ArraySize = 1;
      sd.Format = c.format;
      sd.SampleDesc.Count = 1;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

      if (FAILED(dev->CreateTexture2D(&sd, nullptr, &c.staging)))
        return;

      d3d->CopySubresourceRegion(c.staging.Get(), 0, 0, 0, 0, c.game.Get(), c.sub, nullptr);
      c.stagingCtx = d3d;
    }

    void noteColor(ID3D11Resource* game, const DxCopy& ours) {
      for (auto& c : g_colors) {
        if (c.game.Get() == game) {
          c.draws++;
          return;
        }
      }

      if (g_colors.size() >= MaxColors)
        return;

      Compare c;
      c.game = game;
      c.ours = ours.resource;
      c.draws = 1u;
      g_colors.push_back(std::move(c));
    }

    // Both sides are at the end of the frame here, whatever was drawn on a target in between
    void captureColors(ID3D12Device* device, ID3D12GraphicsCommandList* list, ID3D11DeviceContext* d3d) {
      for (auto& c : g_colors) {
        ComPtr<ID3D11Texture2D> tex;
        D3D11_TEXTURE2D_DESC td;

        if (FAILED(c.game.As(&tex)))
          continue;

        tex->GetDesc(&td);
        c.width = td.Width;
        c.height = td.Height;
        c.format = td.Format;
        c.samples = td.SampleDesc.Count;

        if (c.samples == 1u)
          capture(c, "the end of the frame", device, list, d3d);

        g_cmps.push_back(std::move(c));
      }

      g_colors.clear();
    }

    // A depth target this census draws to becomes a compared one
    void pickTarget(ID3D11DepthStencilView* view, ID3D11Resource* game, const DxCopy& ours, float clear) {
      Compare c;
      ComPtr<ID3D11Texture2D> tex;

      if (FAILED(game->QueryInterface(IID_PPV_ARGS(&tex))))
        return;

      D3D11_TEXTURE2D_DESC td;
      tex->GetDesc(&td);
      D3D11_DEPTH_STENCIL_VIEW_DESC vd;
      view->GetDesc(&vd);
      UINT mip = 0, slice = 0;

      if (vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D) {
        mip = vd.Texture2D.MipSlice;
      } else if (vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
        mip = vd.Texture2DArray.MipSlice;
        slice = vd.Texture2DArray.FirstArraySlice;
      } else {
        return;                                   // multisampled or 1D: not compared
      }

      c.game = game;
      c.ours = ours.resource;
      c.dsv = view;
      c.sub = mip + slice * td.MipLevels;   // plane 0 (depth)
      c.width = std::max(td.Width >> mip, 1u);
      c.height = std::max(td.Height >> mip, 1u);
      c.format = td.Format;
      c.clear = clear;
      g_cmps.push_back(std::move(c));
    }

    UINT countOf(uint32_t type, int prims) {
      UINT n = prims > 0 ? UINT(prims) : 0u;

      switch (type) {
        case 1u: return n * 2u;
        case 2u: return n ? n + 1u : 0u;
        case 3u: return n * 3u;
        case 4u: return n ? n + 2u : 0u;
        default: return n;
      }
    }

    D3D_PRIMITIVE_TOPOLOGY topologyOf(uint32_t type) {
      switch (type) {
        case 0u: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
        case 1u: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
        case 2u: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        case 4u: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        default: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      }
    }

    void compareColor(const Compare& c, const uint8_t* ours, const TexelLayout& layout) {
      uint64_t pixels = uint64_t(c.width) * c.height, same = 0, gameLit = 0, oursLit = 0, darker = 0;
      UINT x0 = c.width, y0 = c.height, x1 = 0, y1 = 0;
      double sumGame[3] = { }, sumOurs[3] = { };   // over the differing pixels: which way the whole picture is off
      const float black[3] = { };

      for (UINT y = 0; y < c.height; y++) {
        for (UINT x = 0; x < c.width; x++) {
          float a[3], b[3];
          readTexel(c.gameBytes.data() + (size_t(y) * c.width + x) * layout.bytes, layout, a);
          readTexel(ours + size_t(y) * c.footprint.Footprint.RowPitch + size_t(x) * layout.bytes, layout, b);
          gameLit += !sameTexel(a, black, layout);
          oursLit += !sameTexel(b, black, layout);

          if (sameTexel(a, b, layout)) {
            same++;
            continue;
          }

          x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
          darker += b[0] + b[1] + b[2] < a[0] + a[1] + a[2];

          for (int k = 0; k < 3; k++) {
            sumGame[k] += std::isfinite(a[k]) ? a[k] : 0.0f;
            sumOurs[k] += std::isfinite(b[k]) ? b[k] : 0.0f;
          }
        }
      }

      log("    colour %ux%u format %u, %u draws: %.2f%% of pixels match; not black: game %.2f%%, ours %.2f%%", c.width, c.height,
        uint32_t(c.format), c.draws, 100.0 * double(same) / double(pixels), 100.0 * double(gameLit) / double(pixels),
        100.0 * double(oursLit) / double(pixels));

      if (same < pixels) {
        double n = double(pixels - same);
        log("      differing pixels in x %u-%u, y %u-%u; their mean: game %.4g %.4g %.4g, ours %.4g %.4g %.4g; ours darker in %.1f%%",
          x0, x1, y0, y1, sumGame[0] / n, sumGame[1] / n, sumGame[2] / n, sumOurs[0] / n, sumOurs[1] / n, sumOurs[2] / n,
          100.0 * double(darker) / n);
      }
    }

    // One compared target: both copies are in, count the pixels that match
    void compare(Compare& c) {
      const auto& game = c.gameBytes;
      const TexelLayout* color = c.dsv ? nullptr : texelLayout(c.format);

      if ((c.dsv ? !fourBytes(c.format) : !color) || game.empty() || !c.readback) {
        log("    target %ux%u format %u, %u samples, %u draws: NOT compared (format, samples or copy failed)", c.width, c.height,
          uint32_t(c.format), c.samples, c.draws);
        return;
      }

      if (!frameDone(c.fence)) {
        log("    target %ux%u: NOT compared, our frame with the copy never finished (graphics queue stopped?)", c.width, c.height);
        return;
      }

      void* p = nullptr;

      // The whole buffer: its last row has no padding, so row pitch * height is past the end
      if (FAILED(c.readback->Map(0, nullptr, &p))) {
        log("    target %ux%u: our readback could not be mapped", c.width, c.height);
        return;
      }

      D3D12_RANGE none = { 0, 0 };

      if (color) {
        compareColor(c, static_cast<const uint8_t*>(p) + c.footprint.Offset, *color);
        c.readback->Unmap(0, &none);
        return;
      }

      bool isFloat = float32(c.format);
      uint64_t pixels = uint64_t(c.width) * c.height, same = 0, gameCovered = 0, oursCovered = 0;
      float maxDiff = 0.0f;
      UINT x0 = c.width, y0 = c.height, x1 = 0, y1 = 0;
      uint64_t oursNearer = 0, drawnEither = 0, drawnSame = 0;   // pixels either side drew, and how many of them match

      for (UINT y = 0; y < c.height; y++) {
        auto ourRow = static_cast<const uint8_t*>(p) + c.footprint.Offset + size_t(y) * c.footprint.Footprint.RowPitch;
        auto gameRow = game.data() + size_t(y) * c.width * 4u;

        for (UINT x = 0; x < c.width; x++) {
          uint32_t a, b;
          std::memcpy(&a, gameRow + x * 4u, 4);
          std::memcpy(&b, ourRow + x * 4u, 4);
          float da = depthOf(a, isFloat), db = depthOf(b, isFloat);
          float diff = std::fabs(da - db);

          same += diff <= 1e-4f;

          if (da != c.clear || db != c.clear) {
            drawnEither++;
            drawnSame += diff <= 1e-4f;
          }

          if (diff > 1e-4f) {
            x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
            oursNearer += db < da;
          }
          maxDiff = std::max(maxDiff, diff);
          gameCovered += da != c.clear;
          oursCovered += db != c.clear;
        }
      }

      c.readback->Unmap(0, &none);
      log("    target %ux%u format %u sub %u, %u draws: %.2f%% of pixels match (max difference %.6f); drawn on: game %.2f%%, "
        "ours %.2f%% (clear %.0f), copied at %s", c.width, c.height, uint32_t(c.format), c.sub, c.draws, 100.0 * double(same) / double(pixels),
        double(maxDiff), 100.0 * double(gameCovered) / double(pixels), 100.0 * double(oursCovered) / double(pixels), double(c.clear),
        c.endedBy);

      log("      draws by kind: Draw %u, DrawIndexed %u, Instanced %u, IndexedInstanced %u, Indirect %u, IndexedIndirect %u",
        c.bySlot[0], c.bySlot[1], c.bySlot[2], c.bySlot[3], c.bySlot[4], c.bySlot[5]);

      if (same < pixels)   // where the differing pixels are, and which side is in front there
        log("      of the %llu pixels either side drew, %.2f%% match; differing pixels in x %u-%u, y %u-%u; ours in front in %.1f%% of them",
          static_cast<unsigned long long>(drawnEither), 100.0 * double(drawnSame) / double(std::max<uint64_t>(drawnEither, 1u)),
          x0, x1, y0, y1, 100.0 * double(oursNearer) / double(pixels - same));
    }

  }


  void drawPathCompare(bool on) {
    g_compareOn = on;

    if (on)
      g_recording.store(false, std::memory_order_relaxed);
  }


  void drawPathBegin(bool chained) {
    g_dsvOf.clear();
    g_rtvOf.clear();
    g_state = DrawState();
    g_lastSkipped = false;
    g_lateBefore = dx12WaitsLate();
    g_stateReads = g_stateChecks = g_stateWrong = 0;

    // Drawing every frame, our targets hold what the last frame drew, and the game may read it: no guessed clear then
    if (!chained)
      g_cleared.clear();

    g_depthFresh.clear();
    g_depthOld = 0;
    g_depthOldList.clear();
    g_targetSets.clear();
    g_heapsList = 0;
    g_recorded = 0;
    g_clears = g_clearsSkipped = g_copies = g_copiesSkipped = g_scissorEmpty = 0;
    g_dispatches = 0;
    std::memset(g_dispatchSkipped, 0, sizeof(g_dispatchSkipped));

    for (uint32_t s = 0, any = 0; s < SkipCount; s++) {
      g_skippedAll[s].fetch_add(g_skipped[s], std::memory_order_relaxed);

      if (g_skipped[s] && !any++)
        g_skipFrames.fetch_add(1, std::memory_order_relaxed);
    }

    std::memset(g_skipped, 0, sizeof(g_skipped));
    g_cmps.clear();
    g_colors.clear();
    g_chained = chained;
    static const uint32_t cuts[4] = { 256u, 512u, 1024u, 0u };   // 1, 16, 128 matched the shadow maps exactly
    g_cutoff = chained ? 0u : cuts[g_censusNo++ % 4u];
    g_lastDsv = nullptr;
    g_states.clear();
    g_recording.store(true, std::memory_order_relaxed);
  }


  bool drawPathClear(ID3D11DeviceContext* d3d, const uint32_t* desc) {
    auto device = dx12Device();
    auto frame = frameList();

    if (!d3d || !desc || !device || !frame.list) {
      g_clearsSkipped++;
      return false;
    }

    ID3D12GraphicsCommandList* list = frame.list;
    ID3D11RenderTargetView* raw[4] = { };
    ID3D11DepthStencilView* depth = nullptr;
    d3d->OMGetRenderTargets(4, raw, &depth);
    ComPtr<ID3D11DepthStencilView> view;
    view.Attach(depth);
    ComPtr<ID3D11RenderTargetView> rtViews[4];

    for (uint32_t i = 0; i < 4u; i++)
      rtViews[i].Attach(raw[i]);

    bool ok = true;

    // Hw clear desc (FINDINGS: vf11): {ARGB colour, float depth, u8 stencil, flags: 1 colour, 2 depth, 4 stencil}
    if (desc[3] & 1u) {
      const float color[4] = { float(desc[0] >> 16 & 0xFFu) / 255.0f, float(desc[0] >> 8 & 0xFFu) / 255.0f,
        float(desc[0] & 0xFFu) / 255.0f, float(desc[0] >> 24) / 255.0f };

      for (auto& v : rtViews) {
        ComPtr<ID3D11Resource> game;
        DxCopy ours;
        D3D12_CPU_DESCRIPTOR_HANDLE h;

        if (v)
          v->GetResource(&game);

        if (!v)
          continue;

        D3D11_RENDER_TARGET_VIEW_DESC vd;
        v->GetDesc(&vd);

        // A clear can come before the census's first draw onto this target: its copy is made here then
        if (!game || !copyOf(game.Get(), ours)) {
          g_clearsSkipped++;
          ok = false;
          continue;
        }

        firstUse(ours.resource.Get(), partOf(vd));   // no guessed clear
        moveTo(list, ours.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);

        if (!rtvFor(device, list, v.Get(), ours.resource.Get(), 0.0f, h)) {
          g_clearsSkipped++;
          ok = false;
          continue;
        }

        list->ClearRenderTargetView(h, color, 0, nullptr);
        g_clears++;
      }
    }

    UINT flags = (desc[3] & 2u ? UINT(D3D12_CLEAR_FLAG_DEPTH) : 0u) | (desc[3] & 4u ? UINT(D3D12_CLEAR_FLAG_STENCIL) : 0u);

    if (flags && view) {
      D3D11_DEPTH_STENCIL_VIEW_DESC vd;
      view->GetDesc(&vd);
      ComPtr<ID3D11Resource> game;
      view->GetResource(&game);
      DxCopy ours;
      D3D12_CPU_DESCRIPTOR_HANDLE h;

      if ((vd.Flags & (D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL))
       || !game || !copyOf(game.Get(), ours)) {
        g_clearsSkipped++;
        return false;
      }

      // The compared target: a clear starts its next use, so the pass drawn so far is copied first
      if (Compare* c = cmpOf(view.Get()); c && !c->captured && c->draws)
        capture(*c, "a clear of it", device, list, d3d);

      float value;
      std::memcpy(&value, &desc[1], sizeof(value));
      auto part = partOf(vd);
      firstUse(ours.resource.Get(), part);

      if (flags & D3D12_CLEAR_FLAG_DEPTH)
        g_depthFresh.emplace(ours.resource.Get(), part.first, part.second);

      moveTo(list, ours.resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);

      if (!dsvFor(device, list, view.Get(), ours.resource.Get(), value, h)) {
        g_clearsSkipped++;
        return false;
      }

      list->ClearDepthStencilView(h, D3D12_CLEAR_FLAGS(flags), value, uint8_t(desc[2] & 0xFFu), 0, nullptr);
      g_clears++;
    }

    return ok;
  }


  bool drawPathCopy(ID3D11DeviceContext* d3d, ID3D11Resource* src, ID3D11Resource* dst, const int* rect) {
    auto device = dx12Device();
    auto frame = frameList();
    DxCopy from, to;

    if (!d3d || !src || !dst || !rect || !device || !frame.list || rect[2] <= 0 || rect[3] <= 0
     || dx12FindCopy(BindKind::GpuResource, src, from) != DxFind::Ok || !from.resource
     || dx12FindCopy(BindKind::GpuResource, dst, to) != DxFind::Ok || !to.resource) {
      g_copiesSkipped++;
      return false;
    }

    ID3D12GraphicsCommandList* list = frame.list;
    ID3D12Resource* d = to.resource.Get();

    // shortcut: only target copies (render / depth target flags) are tracked; a plain texture may have been promoted to a
    // read state earlier in this list, so a copy into one is skipped until all copies are tracked
    if (homeOf(d) == D3D12_RESOURCE_STATE_COMMON) {
      g_copiesSkipped++;
      return false;
    }

    // The game copies onto a compared depth target? Not expected (colour targets), but its pass would end here
    for (auto& c : g_cmps) {
      if (c.ours.Get() == d && !c.captured && c.draws)
        capture(c, "a target copy onto it", device, list, d3d);
    }

    moveTo(list, from.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    moveTo(list, d, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl = { d, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    D3D12_TEXTURE_COPY_LOCATION sl = { from.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    D3D12_BOX box = { UINT(rect[0]), UINT(rect[1]), 0u, UINT(rect[0] + rect[2]), UINT(rect[1] + rect[3]), 1u };
    list->CopyTextureRegion(&dl, 0, 0, 0, &sl, &box);
    firstUse(d, { 0u, 0u });       // it holds the copy now: no guessed clear on its first use as a target
    g_depthFresh.emplace(d, 0u, 0u);
    g_copies++;
    return true;
  }


  bool drawPathResolve(ID3D11Resource* src, UINT srcSub, ID3D11Resource* dst, UINT dstSub, DXGI_FORMAT format) {
    auto frame = frameList();
    DxCopy from, to;

    // src: only a target we drew on; ours for dst may not be made yet
    if (!src || !dst || !dx12Device() || !frame.list || dx12FindCopy(BindKind::GpuResource, src, from) != DxFind::Ok || !from.resource
     || !copyOf(dst, to) || homeOf(to.resource.Get()) == D3D12_RESOURCE_STATE_COMMON) {
      g_copiesSkipped++;
      return false;
    }

    ID3D12Resource* d = to.resource.Get();
    moveTo(frame.list, from.resource.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    moveTo(frame.list, d, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    frame.list->ResolveSubresource(d, dstSub, from.resource.Get(), srcSub, format);
    const UINT mips = d->GetDesc().MipLevels;
    firstUse(d, { dstSub % mips, dstSub / mips });   // like drawPathCopy: no guessed clear over it
    g_copies++;
    return true;
  }


  bool drawPathDispatch(const void* cs, const std::shared_ptr<const std::vector<uint8_t>>& bytecode, const TableHandles& tables, UINT x, UINT y, UINT z,
      ID3D11Resource* argsBuffer, UINT offset) {
    auto skip = [&](uint32_t why) {
      g_dispatchSkipped[why]++;

      for (uint32_t w = 0; w < tables.writeCount; w++)
        dx12MarkUnwritten(tables.writes[w]);

      return false;
    };

    if (!bytecode)
      return skip(DsShader);

    // Before the list lock: a first use compiles the PSO, and the game's main thread waits on that lock to change frames
    ID3D12PipelineState* pso = dx12ComputePipeline(bytecode);
    ID3D12RootSignature* root = dx12ComputeRootSignature();

    if (!pso || !root)
      return skip(DsPso);

    auto device = dx12Device();
    auto frame = frameList();
    ID3D12GraphicsCommandList* list = frame.list;

    if (!device || !list)
      return skip(DsNoList);

    if (!tables.ok)
      return skip(DsTables);

    for (uint32_t w = 0; w < tables.writeCount; w++) {
      for (uint32_t r = 0; r < tables.readCount; r++) {
        if (tables.writes[w] == tables.reads[r])
          return skip(DsFeedback);
      }
    }

    DxCopy args;
    ID3D12CommandSignature* sig = argsBuffer ? signatureFor(device, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) : nullptr;

    if (argsBuffer && (!sig || !argsCopy(argsBuffer, args)))
      return skip(DsArgs);

    for (uint32_t r = 0; r < tables.readCount; r++)
      moveTo(list, tables.reads[r], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    for (uint32_t w = 0; w < tables.writeCount; w++) {
      moveTo(list, tables.writes[w], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

      if (auto counter = dx12Counter(tables.writes[w]))
        moveTo(list, counter.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }

    // Last: a dispatch does not read its args through a table, and never writes them
    if (sig)
      moveTo(list, args.resource.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

    // D3D11 orders UAV writes between dispatches by itself; D3D12 needs a UAV barrier
    if (tables.writeCount) {
      D3D12_RESOURCE_BARRIER b = { };
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
      list->ResourceBarrier(1, &b);
    }

    setHeaps(list, frame.id);
    list->SetComputeRootSignature(root);
    list->SetPipelineState(pso);

    for (uint32_t t = 0; t < RootTables; t++)
      list->SetComputeRootDescriptorTable(t, tables.table[t]);

    if (sig)
      list->ExecuteIndirect(sig, 1, args.resource.Get(), offset, nullptr, 0);
    else
      list->Dispatch(x, y, z);

    for (uint32_t w = 0; w < tables.writeCount; w++)
      dx12MarkWritten(tables.writes[w]);

    frameNote({ reinterpret_cast<uintptr_t>(cs), FrameNoteDispatch, x, y * z });
    g_dispatches++;
    return true;
  }


  void drawPathFill(ID3D11Resource* game, const void* data, uint32_t size) {
    auto frame = frameList();
    DxCopy to, from;

    if (!game || !data || !frame.list || dx12FindCopy(BindKind::GpuResource, game, to) == DxFind::NoCopy || !to.size)
      return;

    // Through the ring, under the buffer's own key: only GPU copies are filled, those have no ring version
    dx12DynamicWrite(game, data, size);

    if (dx12FindCopy(BindKind::DynamicCB, game, from) == DxFind::Ok) {
      moveTo(frame.list, to.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
      frame.list->CopyBufferRegion(to.resource.Get(), 0, from.resource.Get(), from.offset, std::min<uint64_t>(size, to.size));
      moveTo(frame.list, to.resource.Get(), homeOf(to.resource.Get()));   // readers of a copy without the UAV flag do not move it
      dx12MarkWritten(to.resource.Get());
    } else {
      dx12MarkUnwritten(to.resource.Get());

      if (static std::atomic<uint32_t> logged; logged++ < 8u)
        log("dx12: %u bytes for a buffer compute writes did not fit in the ring: our copy lacks them", size);
    }

    dx12ReleaseBuffer(game);
  }


  void drawPathTexture(ID3D11Resource* game, UINT sub, const D3D11_BOX* box, const void* data, UINT rowPitch, bool fresh) {
    auto device = dx12Device();
    DxCopy to, from;

    if (!device || dx12FindCopy(BindKind::GpuResource, game, to) != DxFind::Ok || !to.resource)
      return;

    ID3D12Resource* d = to.resource.Get();
    D3D12_RESOURCE_DESC rd = d->GetDesc();

    // The states of a plain copy are not tracked: only safe before its first use
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || (!fresh && !rd.Flags))
      return;

    const UINT mip = sub % rd.MipLevels, x = box ? box->left : 0u, y = box ? box->top : 0u;
    rd.Width = box ? box->right - x : std::max<UINT64>(rd.Width >> mip, 1u);
    rd.Height = box ? box->bottom - y : std::max(rd.Height >> mip, 1u);
    rd.DepthOrArraySize = rd.MipLevels = 1u;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = { };
    UINT rows = 0;
    UINT64 rowSize = 0, total = 0;
    device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &rowSize, &total);

    if (!total || total == UINT64_MAX)
      return;

    auto pack = [&](void* out) {
      for (UINT r = 0; r < rows; r++)
        std::memcpy(static_cast<uint8_t*>(out) + size_t(r) * fp.Footprint.RowPitch, static_cast<const uint8_t*>(data) + size_t(r) * rowPitch, size_t(rowSize));
    };

    // Small ones go through the ring, like drawPathFill; a whole light map gets a buffer of its own
    if (total <= 1u << 20) {
      static std::vector<uint8_t> packed;         // the bindings lock guards it
      packed.resize(size_t(total));
      pack(packed.data());
      dx12DynamicWrite(game, packed.data(), uint32_t(total), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);

      if (dx12FindCopy(BindKind::DynamicCB, game, from) != DxFind::Ok)
        from = DxCopy();

      dx12ReleaseBuffer(game);
    }

    if (!from.resource) {
      D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_UPLOAD };
      D3D12_RESOURCE_DESC bd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0u, total, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, { 1u, 0u }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
      void* p = nullptr;

      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&from.resource)))
       || FAILED(from.resource->Map(0, nullptr, &p)))
        return;

      pack(p);
      from.resource->Unmap(0, nullptr);
      frameRetire(from.resource);
    }

    auto frame = frameList();

    if (!frame.list)
      return;

    fp.Offset = from.offset;
    D3D12_TEXTURE_COPY_LOCATION dl = { d, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    dl.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION sl = { from.resource.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
    sl.PlacedFootprint = fp;

    if (static std::atomic<uint32_t> logged; !fresh && logged++ < 8u)
      log("dx12: the CPU changed %llux%u of a texture we copied (format %u, subresource %u)",
        static_cast<unsigned long long>(rd.Width), rd.Height, uint32_t(rd.Format), sub);

    moveTo(frame.list, d, D3D12_RESOURCE_STATE_COPY_DEST);
    frame.list->CopyTextureRegion(&dl, x, y, 0, &sl, nullptr);
    moveTo(frame.list, d, homeOf(d));

    if (!box)
      firstUse(d, { mip, sub / d->GetDesc().MipLevels });   // like drawPathCopy: no guessed clear over it
  }


  void drawPathCounterSet(ID3D11Resource* game, uint32_t count) {
    auto frame = frameList();
    DxCopy copy;
    ComPtr<ID3D12GraphicsCommandList2> list;

    if (!game || !frame.list || dx12FindCopy(BindKind::GpuResource, game, copy) == DxFind::NoCopy || !copy.size
     || FAILED(frame.list->QueryInterface(IID_PPV_ARGS(&list))))
      return;

    if (auto counter = dx12Counter(copy.resource.Get(), dx12Device())) {
      moveTo(frame.list, counter.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
      D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p = { counter->GetGPUVirtualAddress(), count };
      list->WriteBufferImmediate(1, &p, nullptr);
    }
  }


  namespace {

    // By the game's buffer and byte offset. Own lock: our own copies reach the hooks with the bindings lock held.
    // Order: frame list lock, then this one; never the other way round
    // The game's buffer -> our words of what was copied into it
    std::unordered_map<const void*, std::pair<FrameValue, uint32_t>> g_countSnapshots;
    std::mutex            g_countLock;
    std::atomic<uint32_t> g_countCopies;
    KeptSlot              g_copyAll, g_copyRegion;
    constexpr GUID        CountWatchId = { 0x4f7a2d19, 0x83b1, 0x4c05, { 0xa9, 0x2e, 0x61, 0x5c, 0x10, 0x9b, 0x44, 0xd2 } };

    // shortcut: the first 16 KB of a buffer, raise it if the game reads a bigger one
    constexpr uint32_t SnapshotWords = 4096u;

    // The game copied a buffer its compute fills: ours, at the same point of our list, is kept for the destination
    void snapshot(ID3D11Resource* dst, ID3D11Resource* src, uint64_t srcOffset = 0, uint64_t copyBytes = 0) {
      if (!g_recording.load(std::memory_order_relaxed) || !dst || !src)
        return;

      D3D11_RESOURCE_DIMENSION dim;
      dst->GetType(&dim);

      if (dim != D3D11_RESOURCE_DIMENSION_BUFFER)
        return;

      FrameValue value;
      uint32_t words = 0;
      {
        auto frame = frameList();
        DxCopy from;

        if (frame.list && dx12FindCopy(BindKind::GpuResource, src, from) == DxFind::Ok
         && (from.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && srcOffset < from.size) {
          uint64_t avail = from.size - srcOffset;
          uint64_t bytes = copyBytes ? std::min(copyBytes, avail) : avail;
          words = uint32_t(std::min<uint64_t>(bytes / sizeof(uint32_t), SnapshotWords));

          if (words) {
            moveTo(frame.list, from.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            value = frameCopyValue(from.resource.Get(), srcOffset, words);
            moveTo(frame.list, from.resource.Get(), homeOf(from.resource.Get()));
          }
        }
      }

      bool added = false;
      {
        std::lock_guard lock(g_countLock);

        if (g_countSnapshots.size() > 256u)
          g_countSnapshots.clear();               // buffers of areas long gone

        if (value.fence) {
          added = g_countSnapshots.find(dst) == g_countSnapshots.end();
          g_countSnapshots[dst] = { value, words };
          g_countCopies++;
        } else {
          g_countSnapshots.erase(dst);            // overwritten by something we do not have
        }
      }

      if (added) {
        watchRelease(dst, CountWatchId, [dst] {
          std::lock_guard lock(g_countLock);
          g_countSnapshots.erase(dst);
        });
      }
    }

    using CopyAllFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
    using CopyRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT,
      ID3D11Resource*, UINT, const D3D11_BOX*);

    void STDMETHODCALLTYPE copyAllHook(ID3D11DeviceContext* ctx, ID3D11Resource* dst, ID3D11Resource* src) {
      reinterpret_cast<CopyAllFn>(g_copyAll.original)(ctx, dst, src);
      g_copyAll.keep();
      snapshot(dst, src);
    }

    void STDMETHODCALLTYPE copyRegionHook(ID3D11DeviceContext* ctx, ID3D11Resource* dst, UINT dstSub, UINT dstX, UINT dstY,
        UINT dstZ, ID3D11Resource* src, UINT srcSub, const D3D11_BOX* srcBox) {
      reinterpret_cast<CopyRegionFn>(g_copyRegion.original)(ctx, dst, dstSub, dstX, dstY, dstZ, src, srcSub, srcBox);
      g_copyRegion.keep();

      if (dstSub == 0u && srcSub == 0u && dstX == 0u) {
        if (srcBox && srcBox->right <= srcBox->left)
          return;

        uint64_t off = srcBox ? srcBox->left : 0u;
        uint64_t len = srcBox ? srcBox->right - srcBox->left : 0u;
        snapshot(dst, src, off, len);
      } else if (dst) {
        std::lock_guard lock(g_countLock);
        g_countSnapshots.erase(dst);
      }
    }

  }


  uint32_t drawPathCountCopies() {
    return g_countCopies.exchange(0u);
  }


  void drawPathCountWatch(ID3D11DeviceContext* immediate) {
    static std::once_flag once;

    if (!immediate || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return;

    std::call_once(once, [&] {
      void** slots = *reinterpret_cast<void***>(immediate);

      if (!g_copyRegion.install(slots + 46, reinterpret_cast<void*>(&copyRegionHook)))
        log("particle counts: D3D11 CopySubresourceRegion could NOT be hooked");

      if (!g_copyAll.install(slots + 47, reinterpret_cast<void*>(&copyAllHook)))
        log("particle counts: D3D11 CopyResource could NOT be hooked");
    });
  }


  void drawPathCountKeep() {
    g_copyRegion.keep();
    g_copyAll.keep();
  }


  void drawPathCountCompare(const void* buffer, const uint32_t* mapped, uint32_t bytes, CountCompare& out) {
    FrameValue value;
    uint32_t words = 0;
    {
      std::lock_guard lock(g_countLock);
      auto it = g_countSnapshots.find(buffer);

      if (it == g_countSnapshots.end() || !it->second.first.fence)
        return;

      value = it->second.first;
      words = std::min(it->second.second, bytes / uint32_t(sizeof(uint32_t)));
    }
    uint32_t ours[SnapshotWords];

    if (!frameReadValue(value, ours, words)) {
      out.early++;
      return;
    }

    {
      std::lock_guard lock(g_countLock);
      auto it = g_countSnapshots.find(buffer);

      if (it != g_countSnapshots.end() && it->second.first.seq == value.seq && it->second.first.fence == value.fence)
        it->second.first.fence = 0u;            // consumed; keep the key so watchRelease is not replaced next frame
    }

    for (uint32_t i = 0; i < words; i++) {
      out.compared++;
      out.nonzero += mapped[i] != 0u;

      if (mapped[i] != ours[i]) {
        out.differ++;
        out.game = mapped[i];
        out.ours = ours[i];
      }
    }
  }


  void drawPathCounterCopy(ID3D11Resource* dst, UINT offset, ID3D11Resource* src) {
    auto frame = frameList();
    DxCopy to, from;

    if (!dst || !src || !frame.list || dx12FindCopy(BindKind::GpuResource, src, from) == DxFind::NoCopy || !from.size
     || !argsCopy(dst, to, true) || uint64_t(offset) + sizeof(uint32_t) > to.size)
      return;

    if (auto counter = dx12Counter(from.resource.Get())) {
      moveTo(frame.list, counter.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
      moveTo(frame.list, to.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
      frame.list->CopyBufferRegion(to.resource.Get(), offset, counter.Get(), 0, sizeof(uint32_t));

      moveTo(frame.list, to.resource.Get(), homeOf(to.resource.Get()));
      dx12MarkWritten(to.resource.Get());
    }
  }


  void drawPathDraw(const void* ctx, ID3D11DeviceContext* d3d, bool ready, uint64_t pso, uint32_t slot, const int* desc,
      uint64_t a3, uint64_t a4, const TableHandles tables[2]) {
    auto fixed = currentFixedState(const_cast<void*>(ctx));

    // Only for the census report ("draws by targets"): not in every-frame drawing, which would measure its own diagnostics
    if (fixed && d3d && g_compareOn.load(std::memory_order_relaxed)) {
      D3D11_VIEWPORT v;
      UINT one = 1;
      d3d->RSGetViewports(&one, &v);
      uint64_t set = uint64_t(fixed->numRenderTargets) | uint64_t(fixed->rtvFormats[0] & 0xFFu) << 4 |
        uint64_t(fixed->dsvFormat & 0xFFu) << 12 | uint64_t(one ? uint32_t(v.Width) & 0xFFFFu : 0u) << 20 |
        uint64_t(one ? uint32_t(v.Height) & 0xFFFFu : 0u) << 36;
      g_targetSets[set]++;
    }

    // Every pass: a draw with render targets, a depth target or both
    bool recordable = fixed && d3d && (fixed->numRenderTargets > 0u || fixed->dsvFormat);

    // A draw onto a compared depth target that ours will not have (another pass, not ready, or skipped below): both
    // sides are copied first, or the game's copy would hold depth ours never drew
    ComPtr<ID3D11DepthStencilView> hitView;

    if (!g_cmps.empty() && fixed && fixed->dsvFormat && d3d)
      d3d->OMGetRenderTargets(0, nullptr, &hitView);

    auto endCompare = [&](ID3D12Device* dev, ID3D12GraphicsCommandList* l, const char* why) {
      if (Compare* c = hitView ? cmpOf(hitView.Get()) : nullptr; c && !c->captured && dev && l)
        capture(*c, why, dev, l, d3d);
    };

    if (!recordable || !ready) {
      if (hitView) {
        auto f = frameList();
        endCompare(dx12Device(), f.list, recordable ? "a draw that was not ready" : "another pass drawing onto it");
      }

      if (recordable) {
        g_skipped[SkipNotReady]++;
        g_lastSkipped = true;
      }

      return;
    }

    auto device = dx12Device();
    auto frame = frameList();   // held to the end: the game's main thread may change frames meanwhile
    auto list = frame.list;
    auto skip = [&](Skip s) {
      g_skipped[s]++;
      g_lastSkipped = true;
      endCompare(device, list, SkipName[s]);
    };

    if (!device || !list)
      return skip(SkipNoList);

    if (slot > 5u || !desc || uint32_t(desc[0]) > 4u)
      return skip(SkipKind);

    // Indirect draws (vf49 / vf50): args buffer object a3 {+0x18 impl {ID3D11Buffer*}}, byte offset a4
    bool indirect = slot >= 4u, indexed = slot == 1u || slot == 3u || slot == 5u;
    DxCopy args;

    if (indirect) {
      auto argsObj = reinterpret_cast<const void*>(a3);
      auto impl = argsObj ? field<const void*>(argsObj, 0x18) : nullptr;
      auto buffer = impl ? field<ID3D11Resource*>(impl, 0) : nullptr;


      if (!argsCopy(buffer, args))
        return skip(SkipBuffer);
    }

    ComPtr<ID3D12PipelineState> state;

    if (dx12FindPipeline(pso, &state) != DxPso::Ok)
      return skip(SkipPso);

    if (!tables[0].ok || !tables[1].ok)
      return skip(SkipTables);

    // One reused state in 64 is checked against D3D11
    const uint64_t key = g_compareOn.load(std::memory_order_relaxed) ? 0 : drawStateVersion();
    const uint32_t version = g_copyVersion.load();
    bool kept = key && g_state.key == key && g_state.version == version;

    if (kept && (g_recorded & 63u) == 63u) {
      g_stateChecks++;
      kept = stateHolds(d3d, g_state);
      g_stateWrong += !kept;
    }

    // Read from D3D11 when not kept; view / game stay null when kept (only the comparison needs them, which keeps nothing)
    DrawState& st = g_state;
    ComPtr<ID3D11DepthStencilView> view;
    ComPtr<ID3D11RenderTargetView> rtViews[8];
    ComPtr<ID3D11Resource> game;

    if (!kept) {
      st = DrawState();
      g_stateReads++;
      ID3D11RenderTargetView* raw[8] = { };
      ID3D11DepthStencilView* depth = nullptr;
      d3d->OMGetRenderTargets(8, raw, &depth);
      view.Attach(depth);

      for (uint32_t i = 0; i < 8u; i++)
        rtViews[i].Attach(raw[i]);

      if (view) {
        view->GetResource(&game);
        st.hasDepth = true;

        if (!game || !copyOf(game.Get(), st.depth)) {
          noTarget(view.Get(), "no copy of the depth target");
          return skip(SkipTarget);
        }
      }

      for (uint32_t i = 0; i < 8u && rtViews[i]; i++, st.rtCount++) {
        ComPtr<ID3D11Resource> rt;
        rtViews[i]->GetResource(&rt);

        if (!rt || !copyOf(rt.Get(), st.rt[i])) {
          noTarget(rtViews[i].Get(), "no copy of a render target");
          return skip(SkipTarget);
        }

        if (g_chained && g_compareOn.load(std::memory_order_relaxed))
          noteColor(rt.Get(), st.rt[i]);
      }

      for (uint32_t i = st.rtCount; i < 8u; i++) {
        if (rtViews[i]) {
          noTarget(rtViews[i].Get(), "a gap between render targets");   // not handled
          return skip(SkipTarget);
        }
      }

      if (!view && !st.rtCount) {
        noTarget(nullptr, "no target bound");
        return skip(SkipTarget);
      }
    }

    // A draw that samples a target it also draws to cannot be recorded with plain states
    for (uint32_t stage = 0; stage < 2u; stage++) {
      for (uint32_t i = 0; i < tables[stage].readCount; i++) {
        bool own = st.hasDepth && tables[stage].reads[i] == st.depth.resource.Get();

        for (uint32_t t = 0; t < st.rtCount; t++)
          own = own || tables[stage].reads[i] == st.rt[t].resource.Get();

        if (own)
          return skip(SkipFeedback);
      }
    }

    // Vertex / index buffers before anything is recorded: a draw is either recorded whole or skipped
    D3D12_VERTEX_BUFFER_VIEW vbs[8] = { };
    ID3D12Resource* computeWritten[9] = { };   // VB / IB copies compute writes

    for (uint32_t i = 0; i < 8u; i++) {
      auto vb = field<const void*>(ctx, VertexBuffers + 8u * i);

      if (!vb)
        continue;

      uint32_t offset = field<uint32_t>(ctx, VertexOffsets + 4u * i);
      D3D12_GPU_VIRTUAL_ADDRESS va;
      uint64_t size;

      if (!bufferAt(vb, va, size, &computeWritten[i]) || offset >= size)
        return skip(SkipBuffer);

      vbs[i] = { va + offset, UINT(size - offset), field<uint32_t>(ctx, VertexStrides + 4u * i) };
    }

    D3D12_INDEX_BUFFER_VIEW ib = { };

    if (indexed) {
      auto impl = field<const void*>(ctx, IndexBufferImpl);
      auto buffer = impl ? field<const void*>(impl, 0) : nullptr;
      uint64_t size;

      if (!buffer || !bufferAt(buffer, ib.BufferLocation, size, &computeWritten[8]))
        return skip(SkipBuffer);

      ib.SizeInBytes = UINT(size);
      ib.Format = DXGI_FORMAT(field<uint32_t>(impl, 8));
    }

    auto func = fixed->depth.DepthFunc;
    float clear = func == D3D12_COMPARISON_FUNC_GREATER || func == D3D12_COMPARISON_FUNC_GREATER_EQUAL ? 0.0f : 1.0f;

    // A compared target's pass ends when the recorded draws move on to another depth view
    if (view && view.Get() != g_lastDsv) {
      if (Compare* last = cmpOf(g_lastDsv); last && !last->captured)
        capture(*last, "a draw to another depth target", device, list, d3d);

      g_lastDsv = view.Get();

      if (game && g_compareOn.load(std::memory_order_relaxed) && !cmpOf(view.Get()) && g_cmps.size() < MaxCompared)
        pickTarget(view.Get(), game.Get(), st.depth, clear);
    }

    // shortcut: diagnosis only. A mismatch already after K = 1 or 16 draws is per-frame data (camera, jitter); one that
    // appears later is certain draws. The cutoff cycles 1, 16, 128, all by census; remove once the depth matches.
    if (Compare* c = view ? cmpOf(view.Get()) : nullptr; c && !c->captured && g_cutoff && c->draws >= g_cutoff)
      capture(*c, "the draw-count cutoff", device, list, d3d);

    const uint32_t type = uint32_t(desc[0]);
    const UINT inst = slot >= 2u ? UINT(a3) : 1u;
    // An indirect draw's counts are on the GPU: 0 here
    const FrameNote note = { pso, slot, indirect ? 0u : countOf(type, desc[indexed ? 4 : 2]), indirect ? 0u : inst,
      { tables[0].table[RootCbvs].ptr, tables[1].table[RootCbvs].ptr } };

    // Targets into their target states (cleared on their first use this census), then what this draw samples
    if (st.hasDepth) {
      moveTo(list, st.depth.resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);

      if (!kept && !dsvFor(device, list, view.Get(), st.depth.resource.Get(), clear, st.dsv)) {
        noTarget(view.Get(), "no depth view");
        return skip(SkipTarget);
      }
    }

    for (uint32_t i = 0; i < st.rtCount; i++) {
      moveTo(list, st.rt[i].resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
      float rtClear = fixed->rtvFormats[i] == DXGI_FORMAT_R32_FLOAT ? clear : 0.0f;   // R32_FLOAT: linear depth

      if (!kept && !rtvFor(device, list, rtViews[i].Get(), st.rt[i].resource.Get(), rtClear, st.rtvs[i])) {
        noTarget(rtViews[i].Get(), "no render target view");
        return skip(SkipTarget);
      }
    }

    for (uint32_t stage = 0; stage < 2u; stage++) {
      for (uint32_t i = 0; i < tables[stage].readCount; i++)
        moveTo(list, tables[stage].reads[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    for (auto b : computeWritten) {
      if (b)
        moveTo(list, b, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    }

    setHeaps(list, frame.id);
    list->SetPipelineState(state.Get());

    // Tables bound earlier in this list stay bound (a dispatch has its own)
    if (g_boundList != frame.id) {
      std::memset(g_bound, 0, sizeof(g_bound));
      g_boundList = frame.id;
    }

    for (uint32_t i = 0; i < 2u * RootTables; i++) {
      auto table = tables[i / RootTables].table[i % RootTables];

      if (g_bound[i] != table.ptr) {
        list->SetGraphicsRootDescriptorTable(i, table);
        g_bound[i] = table.ptr;
      }
    }

    list->IASetVertexBuffers(0, 8, vbs);

    if (indexed)
      list->IASetIndexBuffer(&ib);

    list->IASetPrimitiveTopology(topologyOf(uint32_t(desc[0])));

    if (!kept) {
      readFixed(d3d, st);
      st.version = version;
      st.key = key;                 // complete: the next draw may use it
    }

    g_scissorEmpty += st.emptyScissor;

    if (st.list != frame.id) {
      list->RSSetViewports(1, &st.viewport);
      list->RSSetScissorRects(1, &st.scissor);
      list->OMSetStencilRef(st.ref);
      list->OMSetBlendFactor(st.blend);
      list->OMSetRenderTargets(st.rtCount, st.rtCount ? st.rtvs : nullptr, FALSE, st.hasDepth ? &st.dsv : nullptr);
      st.list = frame.id;
    }

    // Hw draw descs (FINDINGS: vf45-vf48): Draw {type, first vertex, prims}; DrawIndexed {type, base vertex,
    // first index (+ ctx+0x150), ?, prims}; the instanced slots take the instance count as their third argument
    if (indirect) {
      // The args as D3D11 reads them (no index start added); the args buffer moves like a VB that compute writes
      ID3D12CommandSignature* sig = signatureFor(device, indexed ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW);

      if (!sig)
        return skip(SkipKind);

      moveTo(list, args.resource.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

      list->ExecuteIndirect(sig, 1, args.resource.Get(), a4, nullptr, 0);
    } else if (!indexed)
      list->DrawInstanced(countOf(type, desc[2]), inst, UINT(desc[1]), 0);
    else
      list->DrawIndexedInstanced(countOf(type, desc[4]), inst, UINT(field<int32_t>(ctx, IndexStart) + desc[2]), desc[1], 0);

    frameNote(note);
    g_recorded++;
    g_lastSkipped = false;

    if (Compare* c = view ? cmpOf(view.Get()) : nullptr; c && !c->captured)
      c->draws++, c->bySlot[std::min(slot, 5u)]++;
  }


  const D3D12_VIEWPORT* drawPathViewport() {
    return g_lastSkipped || !g_state.list ? nullptr : &g_state.viewport;
  }


  void drawPathEnd(ID3D11DeviceContext* d3d) {
    auto device = dx12Device();
    auto frame = frameList();
    auto list = frame.list;

    // The pass ran to the end of the census frame: copy now (our list of that frame is still open only if no new
    // frame began; otherwise the copy lands in the next frame's list, after the census frame's draws)
    for (auto& c : g_cmps) {
      if (!c.captured && device && list && d3d)
        capture(c, "the end of the census frame", device, list, d3d);
    }

    if (device && list && d3d)
      captureColors(device, list, d3d);

    // The frame's last draw lands on the game's back buffer: that is our finished picture. Without that draw the last target
    // is a picture from halfway, so the window keeps the one it has. Same when things still loading were left out: a held
    // picture for some frames instead of black holes
    if (list && previewOn() && g_state.rtCount && !g_lastSkipped && dx12WaitsLate() == g_lateBefore) {
      moveTo(list, g_state.rt[0].resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
      previewCopy(list, frame.queue, g_state.rt[0].resource.Get());
    }

    restoreStates(list);   // every target copy back to its own state (or just forgotten if no list is open)

    if (!g_chained || g_compareOn)
      g_recording.store(false, std::memory_order_relaxed);

    char line[2048];
    int len = 0;
    addf(line, sizeof(line), len, "  draws on DX12 (every pass): %llu recorded, game clears %llu recorded / %llu skipped, "
      "target copies %llu recorded / %llu skipped", static_cast<unsigned long long>(g_recorded), static_cast<unsigned long long>(g_clears),
      static_cast<unsigned long long>(g_clearsSkipped), static_cast<unsigned long long>(g_copies), static_cast<unsigned long long>(g_copiesSkipped));
    addf(line, sizeof(line), len, ", draws with an empty scissor %llu", static_cast<unsigned long long>(g_scissorEmpty));

    addf(line, sizeof(line), len, ", dispatches %llu recorded", static_cast<unsigned long long>(g_dispatches));

    addf(line, sizeof(line), len, ", state read from D3D11 %llu times, kept state checked %llu (wrong %llu)",
      static_cast<unsigned long long>(g_stateReads), static_cast<unsigned long long>(g_stateChecks), static_cast<unsigned long long>(g_stateWrong));

    for (uint32_t d = 0; d < DsCount; d++) {
      if (g_dispatchSkipped[d])
        addf(line, sizeof(line), len, ", dispatch skipped (%s) %llu", DispatchSkipName[d],
          static_cast<unsigned long long>(g_dispatchSkipped[d]));
    }

    for (uint32_t s = 0; s < SkipCount; s++) {
      if (g_skipped[s])
        addf(line, sizeof(line), len, ", skipped %llu (%s)", static_cast<unsigned long long>(g_skipped[s]), SkipName[s]);
    }

    if (g_depthOld)
      addf(line, sizeof(line), len, ", %u depth targets drawn on with no clear this frame (kept on purpose, or a clear we missed):%s",
        g_depthOld, g_depthOldList.c_str());

    // The 6 biggest target sets
    std::vector<std::pair<uint64_t, uint64_t>> sets(g_targetSets.begin(), g_targetSets.end());
    std::sort(sets.begin(), sets.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    addf(line, sizeof(line), len, " | draws by targets (RTs, RT0 fmt, DSV fmt, viewport):");

    for (size_t i = 0; i < sets.size() && i < 6u && len < int(sizeof(line)) - 48; i++) {
      uint64_t s = sets[i].first;
      addf(line, sizeof(line), len, " %llu x [%llu, %llu, %llu, %llux%llu]", static_cast<unsigned long long>(sets[i].second),
        s & 0xFu, (s >> 4) & 0xFFu, (s >> 12) & 0xFFu, (s >> 20) & 0xFFFFu, (s >> 36) & 0xFFFFu);
    }

    // Drawing every frame: a compared frame waits for the game's copies while the next frames are drawn, their lines are dropped
    if (!g_waiting) {
      g_line = line;
      g_pending = std::move(g_cmps);
      g_waiting = true;
    }

    g_cmps.clear();
    drawPathPoll(d3d);
  }


  bool drawPathWaiting() {
    return g_waiting.load(std::memory_order_relaxed);
  }


  void drawPathPoll(ID3D11DeviceContext* d3d) {
    if (!g_waiting)
      return;

    for (auto& c : g_pending) {
      if (c.read || !c.staging)
        continue;

      if (d3d != c.stagingCtx)
        return;

      // Never stall the game: a copy is read once the game's GPU is past it
      D3D11_MAPPED_SUBRESOURCE m;
      HRESULT hr = d3d->Map(c.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);

      if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
        return;

      c.read = true;

      if (SUCCEEDED(hr)) {
        const size_t row = size_t(c.width) * (c.dsv ? 4u : texelLayout(c.format)->bytes);   // capture() let no other format in
        c.gameBytes.resize(row * c.height);

        for (UINT y = 0; y < c.height; y++)
          std::memcpy(c.gameBytes.data() + y * row, static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, row);

        d3d->Unmap(c.staging.Get(), 0);
      }
    }

    g_waiting = false;
    std::lock_guard lock(g_outLock);

    if (g_pending.empty() && g_outReady && !g_out.empty())
      return;                                     // a comparison the reporter has not logged yet

    g_summary.assign(g_line.begin(), g_line.end());
    g_summary.push_back('\0');
    g_out = std::move(g_pending);
    g_pending.clear();
    g_outReady = true;
    ::QueryPerformanceCounter(&g_outTime);
  }


  void drawPathSkips(uint32_t seconds) {
    char line[512];
    int len = 0;

    for (uint32_t s = 0; s < SkipCount; s++) {
      if (uint64_t n = g_skippedAll[s].exchange(0))
        addf(line, sizeof(line), len, " %llu (%s)", static_cast<unsigned long long>(n), SkipName[s]);
    }

    if (len)
      log("%3us dx12 draws left out, in %llu frames:%s", seconds, static_cast<unsigned long long>(g_skipFrames.exchange(0)), line);
  }


  void drawPathReport() {
    std::vector<Compare> cmps;
    std::vector<char> summary;
    {
      std::lock_guard lock(g_outLock);

      if (!g_outReady)
        return;

      LARGE_INTEGER now, freq;
      ::QueryPerformanceCounter(&now);
      ::QueryPerformanceFrequency(&freq);

      bool late = now.QuadPart - g_outTime.QuadPart > 10 * freq.QuadPart;

      for (const auto& c : g_out) {
        if (c.readback && !frameDone(c.fence) && !late)
          return;                                 // our GPU has not run the census frame yet
      }

      g_outReady = false;
      cmps.swap(g_out);
      summary.swap(g_summary);
    }

    log("%s", summary.data());

    if (cmps.empty())
      log("    no depth target was drawn: nothing compared");

    for (auto& c : cmps)
      compare(c);
  }

}
