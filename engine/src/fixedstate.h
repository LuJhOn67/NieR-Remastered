#pragma once

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <memory>

#include "hooks.h"

namespace nier {

  // The fixed-function part of a pipeline as the game has it bound at draw time, already in D3D12 form.
  // Blend / rasterizer / depth-stencil states and render targets are applied straight to D3D11 by the Hw context
  // (vf2 / vf33 render targets, vf38 blend, vf39 rasterizer, vf40 depth-stencil, vf18 utility passes), so they are
  // read back from the game's ID3D11DeviceContext (ctx+8) with the D3D11 getters whenever one of those slots ran.
  struct FixedState {
    D3D12_BLEND_DESC          blend;
    D3D12_RASTERIZER_DESC     raster;
    D3D12_DEPTH_STENCIL_DESC  depth;
    uint32_t                  sampleMask;
    uint32_t                  numRenderTargets;
    uint32_t                  rtvFormats[8];
    uint32_t                  dsvFormat;
    uint32_t                  sampleCount;
    uint64_t                  hash;              // of everything above
  };

  // context = the hooked Hw::cGraphicContextDx11 (its call counters tell when the state may have changed)
  void hookFixedState(HookedClass& context);

  // The current state for a draw on this Hw context; the same object is returned while nothing changed
  std::shared_ptr<const FixedState> currentFixedState(void* ctx);

  // Changes whenever the game may have changed that state, the scissor or the viewport (vf13, vf14); 0 = not known
  uint64_t drawStateVersion();

}
