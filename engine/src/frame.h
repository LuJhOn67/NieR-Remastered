#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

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
    ID3D12CommandQueue*          queue = nullptr; // the one it will run on
    uint64_t                     id = 0;          // changes with every list opened: per-list state (heaps) is set again
  };
  FrameList frameList();
  // Render thread: the fence value the open frame signals once the GPU has run it. Any thread: frameDone(v) = it has
  uint64_t frameFence();
  bool frameDone(uint64_t value);

  // What a recorded draw or dispatch was, so that a GPU hang can be traced to it
  struct FrameNote {
    uint64_t pso;                                 // the game's PSO hash, or its compute shader
    uint32_t kind;                                // Hw draw slot 0-5, FrameNoteDispatch for a dispatch
    uint32_t count, instances;                    // vertices or indices and instances; groups x and y * z for a dispatch
    uint64_t cbvs[2] = { };                       // a draw's VS and PS constant buffer tables
  };
  constexpr uint32_t FrameNoteDispatch = 6u;

  // Called at the end of the hang report (on its thread) to save what the draws from `finished` to `started` used
  inline void (*g_hangDump)(const std::vector<FrameNote>& notes, uint32_t finished, uint32_t started) = nullptr;

  // Render thread, frameList()'s lock held: call right after recording the draw or dispatch
  void frameNote(const FrameNote& note);

  // Occlusion counting of what is recorded next. Begin: its index, or -1 with no open list. End: false if the frame
  // changed since Begin; `fence` is then the one to wait for. Read: false until the GPU ran it
  int frameQueryBegin();
  bool frameQueryEnd(int index, uint64_t& fence);
  bool frameQueryRead(int index, uint64_t fence, uint64_t& samples);

  // 32-bit words of ours read back on the CPU (the particle counts). Copy: frameList()'s lock held, list open, `src` in
  // COPY_SOURCE. Read: false until the GPU ran that frame, and once 65536 later words took their place
  struct FrameValue {
    uint64_t seq = 0, fence = 0;                  // fence 0: nothing was copied
  };
  FrameValue frameCopyValue(ID3D12Resource* src, uint64_t offset = 0, uint32_t words = 1);
  bool frameReadValue(const FrameValue& value, uint32_t* out, uint32_t words);

  // The GPU did not finish a frame: our queue takes no more work until the game restarts
  bool frameStopped();

  // Before our device is made: the D3D12 runtime then keeps the address of a GPU page fault (DRED)
  void frameTraceHangs();

  // How many of the notes of a slot's frame the GPU has finished and started; false without marks (an old driver)
  bool frameMarks(uint32_t slot, uint32_t& finished, uint32_t& started);

  // Logs why the device was removed and the draws the GPU was at; notes: the draws of the frame it was running in `slot`
  void frameLogHang(ID3D12Device* device, const std::vector<FrameNote>& notes, uint32_t slot);

  void frameReport(uint32_t seconds);

}
