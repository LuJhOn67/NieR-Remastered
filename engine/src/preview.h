#pragma once

#include <cstdint>

#include <d3d12.h>

namespace nier {

  // Our DX12 picture in a window of its own that covers the game's (that one belongs to DXVK's swap chain) while the game
  // has the focus. Any thread: off hides it
  void previewSet(bool on);
  bool previewOn();
  // frameList()'s lock held: copies `picture` (in COPY_SOURCE state) to the window's next image. False if the window is not
  // ready yet, or the picture has another size or format than the window's
  bool previewCopy(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, ID3D12Resource* picture);
  // Once a list is done with: shows the image if that list has a previewCopy and `ran` (went to the queue)
  void previewPresent(bool ran);
  void previewReport(uint32_t seconds);
  uint64_t previewShown();
  bool previewVisible();   // the window covers the game's now; hidden, it still takes pictures

}
