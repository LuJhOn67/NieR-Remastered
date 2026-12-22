#include "fixedstate.h"

#include <d3d11.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "passes.h"

namespace nier {

  namespace {

    // Context slots that change render targets or fixed-function state without going through the state cache
    constexpr uint32_t WatchedSlots[] = { 16u, 33u, 38u, 39u, 40u };

    const uint64_t*                      g_counts = nullptr;
    std::mutex                           g_lock;
    uint64_t                             g_signature = ~0ull;
    std::shared_ptr<const FixedState>    g_current;

    uint64_t signature() {
      uint64_t s = renderTargetChanges() * 0x9E3779B97F4A7C15ull;

      for (uint32_t slot : WatchedSlots)
        s = (s ^ *reinterpret_cast<const volatile uint64_t*>(&g_counts[slot])) * 0x100000001B3ull;

      return s;
    }

    template<typename T> void release(T*& p) {
      if (p) {
        p->Release();
        p = nullptr;
      }
    }

    uint32_t viewSamples(ID3D11View* view) {
      ID3D11Resource* res = nullptr;
      view->GetResource(&res);

      if (!res)
        return 1u;

      uint32_t samples = 1u;
      ID3D11Texture2D* tex = nullptr;

      if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex)))) {
        D3D11_TEXTURE2D_DESC td;
        tex->GetDesc(&td);
        samples = td.SampleDesc.Count;
        tex->Release();
      }

      res->Release();
      return samples;
    }

    std::shared_ptr<FixedState> query(ID3D11DeviceContext* d3d) {
      auto st = std::make_shared<FixedState>();
      FixedState& s = *st;
      std::memset(&s, 0, sizeof(s));            // the hash covers padding bytes too

      // Blend (D3D11 default when none is bound: no blending, all channels written)
      ID3D11BlendState* bs = nullptr;
      FLOAT factor[4];
      UINT mask = 0xFFFFFFFFu;
      d3d->OMGetBlendState(&bs, factor, &mask);
      s.sampleMask = mask;
      D3D11_BLEND_DESC bd = { };

      if (bs) {
        bs->GetDesc(&bd);
        release(bs);
      } else {
        for (auto& rt : bd.RenderTarget) {
          rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE;
          rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_ZERO;
          rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
          rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        }
      }

      s.blend.AlphaToCoverageEnable = bd.AlphaToCoverageEnable;
      s.blend.IndependentBlendEnable = bd.IndependentBlendEnable;

      for (uint32_t i = 0; i < 8u; i++) {
        const auto& a = bd.RenderTarget[i];
        auto& b = s.blend.RenderTarget[i];
        b.BlendEnable = a.BlendEnable;
        b.SrcBlend = D3D12_BLEND(a.SrcBlend);
        b.DestBlend = D3D12_BLEND(a.DestBlend);
        b.BlendOp = D3D12_BLEND_OP(a.BlendOp);
        b.SrcBlendAlpha = D3D12_BLEND(a.SrcBlendAlpha);
        b.DestBlendAlpha = D3D12_BLEND(a.DestBlendAlpha);
        b.BlendOpAlpha = D3D12_BLEND_OP(a.BlendOpAlpha);
        b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = a.RenderTargetWriteMask;
      }

      // Rasterizer (default: solid, back culling, depth clip on)
      ID3D11RasterizerState* rs = nullptr;
      d3d->RSGetState(&rs);
      D3D11_RASTERIZER_DESC rd = { D3D11_FILL_SOLID, D3D11_CULL_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, FALSE };

      if (rs) {
        rs->GetDesc(&rd);
        release(rs);
      }

      s.raster.FillMode = D3D12_FILL_MODE(rd.FillMode);
      s.raster.CullMode = D3D12_CULL_MODE(rd.CullMode);
      s.raster.FrontCounterClockwise = rd.FrontCounterClockwise;
      s.raster.DepthBias = rd.DepthBias;
      s.raster.DepthBiasClamp = rd.DepthBiasClamp;
      s.raster.SlopeScaledDepthBias = rd.SlopeScaledDepthBias;
      s.raster.DepthClipEnable = rd.DepthClipEnable;
      s.raster.MultisampleEnable = rd.MultisampleEnable;
      s.raster.AntialiasedLineEnable = rd.AntialiasedLineEnable;

      // Depth-stencil (default: depth test LESS with writes, no stencil); same layout in both APIs
      ID3D11DepthStencilState* ds = nullptr;
      UINT ref = 0;
      d3d->OMGetDepthStencilState(&ds, &ref);
      D3D11_DEPTH_STENCIL_DESC dd = { TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS, FALSE, 0xFF, 0xFF,
        { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS },
        { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS } };

      if (ds) {
        ds->GetDesc(&dd);
        release(ds);
      }

      static_assert(sizeof(D3D11_DEPTH_STENCIL_DESC) == sizeof(D3D12_DEPTH_STENCIL_DESC));
      std::memcpy(&s.depth, &dd, sizeof(dd));

      // Render targets: formats of the bound views, count = highest bound slot + 1
      ID3D11RenderTargetView* rtv[8] = { };
      ID3D11DepthStencilView* dsv = nullptr;
      d3d->OMGetRenderTargets(8, rtv, &dsv);
      s.sampleCount = 1u;

      for (uint32_t i = 0; i < 8u; i++) {
        if (!rtv[i])
          continue;

        D3D11_RENDER_TARGET_VIEW_DESC vd;
        rtv[i]->GetDesc(&vd);
        s.rtvFormats[i] = vd.Format;
        s.numRenderTargets = i + 1u;

        if (vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS || vd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
          s.sampleCount = viewSamples(rtv[i]);

        release(rtv[i]);
      }

      if (dsv) {
        D3D11_DEPTH_STENCIL_VIEW_DESC vd;
        dsv->GetDesc(&vd);
        s.dsvFormat = vd.Format;

        if (vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS || vd.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY)
          s.sampleCount = viewSamples(dsv);

        release(dsv);
      }

      uint64_t h = 0xCBF29CE484222325ull;
      auto bytes = reinterpret_cast<const uint8_t*>(&s);

      for (size_t i = 0; i < offsetof(FixedState, hash); i++)
        h = (h ^ bytes[i]) * 0x100000001B3ull;

      s.hash = h;
      return st;
    }

  }


  void hookFixedState(HookedClass& context) {
    if (context.counts && context.vtable.count > 40u)
      g_counts = context.counts;
  }


  uint64_t drawStateVersion() {
    if (!g_counts)
      return 0;

    uint64_t s = signature();

    for (uint32_t slot : { 13u, 14u })
      s = (s ^ *reinterpret_cast<const volatile uint64_t*>(&g_counts[slot])) * 0x100000001B3ull;

    return s;
  }


  std::shared_ptr<const FixedState> currentFixedState(void* ctx) {
    if (!g_counts || !ctx)
      return nullptr;

    uint64_t sig = signature();
    std::lock_guard lock(g_lock);

    if (sig != g_signature || !g_current) {
      g_signature = sig;
      auto d3d = *reinterpret_cast<ID3D11DeviceContext* const*>(static_cast<const uint8_t*>(ctx) + 8);

      if (!d3d)
        return nullptr;

      auto next = query(d3d);

      if (!g_current || g_current->hash != next->hash)
        g_current = std::move(next);
    }

    return g_current;
  }

}
