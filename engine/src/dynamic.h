#pragma once

#include <d3d11.h>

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
  // Maps hand the game our own memory (DXVK's mapping may be write-combined, slow to read back): at unmap it goes to
  // DXVK and to DX12 (VB / IB: written pages to the ring; textures: mip 0 as a one-mip DDS mirror).
  void hookDynamic(HookedClass& device, HookedClass& context);
  // A Hw structured buffer the CPU just filled (before the game uploads it, which clears its ready flag) -> the ring
  void dynamicStructured(const void* buffer);

  void reportDynamic(uint32_t seconds);

  // Ends our frame if the game's frame number moved on since the last upload
  void dynamicNoteFrame();

  // The census found a DYNAMIC buffer no Hw hook registered: from now on its D3D11 Map / Unmap writes go to the DX12
  // dynamic ring (the census registers it as a ring buffer). False when its writes cannot be caught.
  bool watchUnhookedDynamic(ID3D11DeviceContext* immediate, ID3D11Buffer* buffer);

  // From now on the immediate context's UpdateSubresource calls reach bindTextureUpdate (Enlighten writes its light maps so)
  // and its ResolveSubresource calls bindResolve
  void watchContext(ID3D11DeviceContext* immediate);
  // Puts both hooks back if the runtime took them out; also right before the game may resolve (passes.cpp)
  void keepContextHooks();

  // The game freed this buffer impl (buffers.cpp release hook): its address may be reused by any buffer now
  void forgetImpl(const void* impl);

}
