#pragma once

#include <d3d11.h>

namespace nier {

  // Stage 4, first question: can a texture made by our DX12 device be opened by the game's D3D11 device (DXVK) and read
  // there? One try, on the render thread with the immediate context. The result is in the log ("shared texture test: ...").
  void sharedTestRun(ID3D11DeviceContext* ctx);

}
