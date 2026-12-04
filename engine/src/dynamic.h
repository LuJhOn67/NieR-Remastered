#pragma once

#include "hooks.h"

namespace nier {

  // Stage 2, dynamic data. Typed hooks (same offsets in the 2021 and 2026 builds):
  //   Device  vf18 CreateDynamicVertexBuffer(dev, hw, size)              impl at hw+0x20
  //           vf21 CreateDynamicIndexBuffer(dev, hw, indexSize, count)   impl at hw+0x18
  //           vf26 CreateConstantBuffer(dev, hw, data, size)  immutable  impl at hw+0x60 -> static DX12 mirror
  //           vf27 CreateConstantBuffer(dev, hw, size, ?)     dynamic    impl at hw+0x60
  //   Context vf5 / vf6   map (WRITE_DISCARD) / unmap a texture (impl at tex+0x68)
  //           vf7 / vf8   map (WRITE_DISCARD) / unmap a dynamic vertex buffer: vf7(ctx, void** out, vb)
  //           vf9 / vf10  the same for a dynamic index buffer
  //           vf29 UpdateBuffer(ctx, cb, data, size): Map WRITE_DISCARD + memcpy + Unmap -> DX12 dynamic ring
  //           vf30 SetStructuredBuffer(ctx, stage, slot < 32, ring): uploads ring+0x38 impl's CPU copy (impl+0x30,
  //                size ring+0x18 * ring+0x14) with UpdateSubresource when ring+0 == 1 (ready) -> DX12 dynamic ring
  // Dynamic vertex / index buffers and texture maps are only measured for now: the game writes them straight into
  // DXVK's mapped memory, which may be write-combined (slow to read back).
  void hookDynamic(HookedClass& device, HookedClass& context);

  void reportDynamic(uint32_t seconds);

  // The game freed this buffer impl (buffers.cpp release hook): its address may be reused by any buffer now
  void forgetImpl(const void* impl);

}
