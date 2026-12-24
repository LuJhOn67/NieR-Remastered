#pragma once

#include <cstdint>

#include <d3d12.h>

namespace nier {

  // Our DX12 picture in a window of its own beside the game's (the game's window belongs to DXVK's swap chain).
  // Any thread: off hides the window
  void previewSet(bool on);
  bool previewOn();
  // frameList()'s lock held: copies `picture` (in COPY_SOURCE state) to the window's next image. False if the window is not
  // ready yet, or the picture has another size or format than the window's
  bool previewCopy(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, ID3D12Resource* picture);
  // Right after a list went to the queue: shows the image if that list has a previewCopy
  void previewPresent();
  void previewReport(uint32_t seconds);
  uint64_t previewShown();

}
