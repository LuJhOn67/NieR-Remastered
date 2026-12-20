#pragma once

#include <d3d11.h>
#include <d3d12.h>

#include <cstdint>

namespace nier {

  constexpr uint32_t SharedTestTexels = 64u * 64u;

  // Stage 4, first question: can a texture made by a DX12 device be opened by a D3D11 device (the game's, DXVK) and read
  // there? One try, with the immediate context on the render thread. Returns how many of the SharedTestTexels came back as
  // written (0 when a step failed); every step is in the log ("shared texture test: ...").
  uint32_t sharedTestRun(ID3D12Device* dev12, ID3D11DeviceContext* ctx);

}
