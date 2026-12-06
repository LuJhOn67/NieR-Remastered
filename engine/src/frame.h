#pragma once

#include <cstdint>

#include <d3d12.h>
#include <wrl/client.h>

namespace nier {

  // Stage 3: our own graphics queue next to the game's. One command list per game frame, FrameSlots frames in
  // flight, one fence value per slot. What the GPU may still read (the slot's ring segment, resources the game
  // destroyed) is reused or freed only after that slot's fence.
  constexpr uint32_t FrameSlots = 3u;

  // Render thread, once per game frame: submits the previous frame's list, waits until the GPU is done with
  // slot `frame % FrameSlots`, frees what was retired there and opens a new list
  void frameNext(ID3D12Device* device, ID3D12RootSignature* root, uint32_t frame);

  // Any thread: keeps `resource` alive until the GPU has finished every frame submitted so far
  void frameRetire(Microsoft::WRL::ComPtr<ID3D12Resource> resource);

  void frameReport(uint32_t seconds);

}
