#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include <d3d11.h>

#include "tables.h"


namespace nier {

  // Stage 3, draws on DX12: on the census frame every draw the census found ready (any pass: render targets, a depth
  // target or both) and the game's clears are recorded into our own command list with the game's shaders, buffers,
  // tables and states. Up to four depth targets (when their pass ends) and the frame's colour targets (when it ends) are
  // copied back on both sides, and the report says how many pixels match.
  void drawPathBegin(bool chained);   // chained: the frame before was drawn too
  void drawPathCompare(bool on);   // off: no target copies and no read-backs. Every-frame drawing: on for the asked frame only
  // Render thread, census frame, bindings lock held. slot / desc / instances as bindCensusDraw has them
  // ready = the census found everything this draw needs on DX12. Every census draw comes here: one that is not
  // recorded but draws onto the compared depth target ends the comparison before it
  void drawPathDraw(const void* ctx, ID3D11DeviceContext* d3d, bool ready, uint64_t pso, uint32_t slot, const int* desc,
    uint64_t a3, uint64_t a4, const TableHandles tables[2]);
  // The viewport of the draw just handed to drawPathDraw; null if that was not recorded
  const D3D12_VIEWPORT* drawPathViewport();
  // Render thread, census frame, bindings lock held: the game's clear (Context vf11) on our copies of the bound targets
  bool drawPathClear(ID3D11DeviceContext* d3d, const uint32_t* desc);   // false: some part was not recorded
  // Same, the game's target copy (Context vf18): rect {x, y, w, h} of src's subresource 0 to dst's at 0, 0.
  // Null resources: a copy the census cannot record, only counted
  bool drawPathCopy(ID3D11DeviceContext* d3d, ID3D11Resource* src, ID3D11Resource* dst, const int* rect);   // false: not recorded
  // Same, the game's ResolveSubresource: a multisampled target into a plain texture
  bool drawPathResolve(ID3D11Resource* src, UINT srcSub, ID3D11Resource* dst, UINT dstSub, DXGI_FORMAT format);   // false: not recorded
  // Same, a compute dispatch: the game's CS (ID3D11ComputeShader*, its DXBC) with its tables (stage 2)
  // args: the game's buffer with the group counts at byte `offset` (indirect), null = x, y, z
  bool drawPathDispatch(const void* cs, const std::shared_ptr<const std::vector<uint8_t>>& bytecode, const TableHandles& tables, UINT x, UINT y, UINT z,
    ID3D11Resource* args, UINT offset);   // false: not recorded
  // Same: contents the CPU gave a buffer that compute can write, onto our copy of it
  void drawPathFill(ID3D11Resource* game, const void* data, uint32_t size);
  // Any frame, bindings lock held: the CPU's data onto (a box of) one subresource of our copy of a texture.
  // fresh: the copy was made just now, nothing has read it
  void drawPathTexture(ID3D11Resource* game, UINT sub, const D3D11_BOX* box, const void* data, UINT rowPitch, bool fresh);
  // Same: the hidden counter of the game's append buffer is set / copied to byte `offset` of another buffer
  void drawPathCounterSet(ID3D11Resource* game, uint32_t count);
  void drawPathCounterCopy(ID3D11Resource* dst, UINT offset, ID3D11Resource* src);
  // The game mapped `buffer` to read what its compute wrote (particle counts): compares it with our words, taken when it
  // copied the buffer there (drawPathCountWatch: CopyResource of the immediate context. Keep: as for the other hooks on it)
  struct CountCompare {
    uint32_t compared = 0, nonzero = 0, differ = 0, game = 0, ours = 0;   // words; game / ours: the last that differed
    uint32_t early = 0;                                                   // reads whose copy of ours was not done yet
  };
  void drawPathCountCompare(const void* buffer, const uint32_t* mapped, uint32_t bytes, CountCompare& out);
  uint32_t drawPathCountCopies();   // buffers copied since the last call
  void drawPathCountWatch(ID3D11DeviceContext* immediate);
  void drawPathCountKeep();
  // Render thread, first draw of the next frame on the census context: copies the target if its pass ran to the end
  void drawPathEnd(ID3D11DeviceContext* d3d);
  // Render thread, bindings lock held, after drawPathEnd until it is done: reads the game's copy without waiting
  bool drawPathWaiting();
  void drawPathPoll(ID3D11DeviceContext* d3d);
  // Reporter thread: compares the two copies once both are in and logs the result
  void drawPathReport();
  void drawPathSkips(uint32_t seconds);   // draws left out since the last call, every frame

}
