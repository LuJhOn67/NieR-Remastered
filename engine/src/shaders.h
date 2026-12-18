#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "hooks.h"

namespace nier {

  // Typed hooks on the shader creators of Hw::cGraphicDeviceDx11 (2021 and 2026 builds, same layout):
  //   vf22 CreateInputLayout(device, hwLayout, elements, count, vsObject)   impl {ID3D11InputLayout*} at hwLayout+0x130
  //        game element (16 bytes): +0 u16 slot, +2 u16 offset, +4 int format index, +8 int semantic, +0xC u8 index
  //   vf23 CreateVertexShader(device, hwVS, desc {+8 bytecode, +0x10 size})  impl {ID3D11VertexShader*, ...} at hwVS+8
  //   vf24 CreatePixelShader(device, hwPS, bytecode, size)                   impl {ID3D11PixelShader*} at hwPS+8
  //   vf25 CreateComputeShader(device, &block, bytecode, size)               block {ID3D11ComputeShader*}
  // The DXBC bytecode and the input layouts are kept, keyed by impl (what the context state cache points to).
  void hookShaders(HookedClass& device);

  // Called before every draw with the context's current VS / PS / input layout impl, the Hw context (for the
  // fixed-function state, see fixedstate.h) and the Hw primitive type (0 points, 1 / 2 lines, 3 / 4 triangles,
  // 5 patches): each new combination is sent to the DX12 side, which builds the full pipeline state object.
  // Returns the combination's key for dx12FindPipeline.
  uint64_t notePipeline(const void* vsImpl, const void* psImpl, const void* layoutImpl, void* ctx, uint32_t hwType);

  // The compute shader's DXBC seen at creation (key: the ID3D11ComputeShader*), null if not seen
  std::shared_ptr<const std::vector<uint8_t>> computeShaderBytecode(const void* cs);

  void reportShaders(uint32_t seconds);

}
