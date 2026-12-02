#pragma once

#include "hooks.h"

namespace nier {

  // Typed hooks on the static buffer creators of Hw::cGraphicDeviceDx11 (2021 and 2026 builds, same layout):
  //   vf17 CreateVertexBuffer(device, hwVB, data, layout, stream, count): ByteWidth = layout stride[stream] * count,
  //        IMMUTABLE + VERTEX; hwVB +0x10 = 1, +0x14 stride, +0x18 count, +0x20 impl {ID3D11Buffer*, ...}
  //   vf20 CreateIndexBuffer(device, hwIB, data, indexSize, count): IMMUTABLE + INDEX; impl +8 = R32/R16_UINT;
  //        hwIB +8 = 1, +0xC indexSize, +0x10 count, +0x18 impl
  // and an inline hook on the impl release function (found from the Hw::cVertexBufferImpl element destructor),
  // so every static buffer gets a DX12 copy that is freed with it.
  void hookBuffers(HookedClass& device);
  void reportBuffers(uint32_t seconds);

}
