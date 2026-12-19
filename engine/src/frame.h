#pragma once

#include <cstdint>
#include <mutex>

#include <d3d12.h>
#include <wrl/client.h>

namespace nier {

  // Stage 3: our own graphics queue next to the game's. One command list per game frame, FrameSlots frames in
  // flight, one fence value per slot. What the GPU may still read (the slot's ring segment, resources the game
  // destroyed) is reused or freed only after that slot's fence.
  constexpr uint32_t FrameSlots = 3u;

  // Render thread, once per game frame: submits the previous frame's list, waits until the GPU is done with
  // slot `frame % FrameSlots`, frees what was retired there and opens a new list
  // Where the last frameNext spent its time, in ms: waiting for the list lock, submitting, waiting for the GPU, freeing
  void frameLastParts(double out[4]);
  void frameNext(ID3D12Device* device, ID3D12RootSignature* root, uint32_t frame);

  // Any thread: keeps `resource` alive until the GPU has finished every frame submitted so far
  void frameRetire(Microsoft::WRL::ComPtr<ID3D12Resource> resource);

  // The current frame's open command list with its lock held (list null if none is open or the queue stopped).
  // The game draws on a worker thread while frames change on its main thread: whoever records holds this lock.
  struct FrameList {
    std::unique_lock<std::mutex> lock;
    ID3D12GraphicsCommandList*   list = nullptr;
    uint64_t                     id = 0;          // changes with every list opened: per-list state (heaps) is set again
  };
  FrameList frameList();
  // Render thread: the fence value the open frame signals once the GPU has run it. Any thread: frameDone(v) = it has
  uint64_t frameFence();
  bool frameDone(uint64_t value);

  void frameReport(uint32_t seconds);

}
