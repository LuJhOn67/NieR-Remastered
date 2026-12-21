#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <d3d12.h>

namespace nier {

  // Stage 3, descriptor tables: one draw's bindings of one shader stage (0 = VS, 1 = PS) from the Hw state cache,
  // or a dispatch's (2 = CS) read back from the D3D11 compute state
  struct StageBindings {
    const void* cb[14] = { };        // ID3D11Buffer*
    const void* srv[32] = { };       // ID3D11ShaderResourceView*
    const void* sampler[16] = { };   // ID3D11SamplerState*
    const void* uav[8] = { };        // ID3D11UnorderedAccessView* (CS only)
    // The slots the shader reads (a bit each); the others were not looked at. All of them when the shader is not known
    uint32_t cbUsed = ~0u, samplerUsed = ~0u;
    uint64_t srvUsed = ~0ull, uavUsed = ~0ull;
  };

  // Census frame only (render thread, bindings lock held): every draw's VS / PS bindings become DX12 descriptor
  // tables laid out like the root signature (14 CBV + 32 SRV [+ 8 UAV for PS], 16 samplers) in shader-visible heaps.
  // Identical tables are built once. Each slot is counted by what it found, so the report says how far a real draw
  // would get. shortcut: built on the census frame only and not bound to a command list yet; the draw path
  // (stage 3 step 5) builds them every frame and sets them per draw.
  // Where a stage's tables are in the shader-visible heaps (ok = both built, heap not full)
  struct TableHandles {
    bool                        ok = false;
    D3D12_GPU_DESCRIPTOR_HANDLE table = { }, samplers = { };
    // Render / depth target copies this stage reads: they live in target states, the draw path moves them
    ID3D12Resource*             reads[32] = { };
    uint32_t                    readCount = 0;
    // Copies this stage writes through UAVs (CS)
    ID3D12Resource*             writes[8] = { };
    uint32_t                    writeCount = 0;
  };

  void tablesBegin(uint64_t frame);   // this frame's part of the descriptor heap (a third of it)
  TableHandles tablesDraw(uint32_t stage, const StageBindings& b, bool sample = false);   // sample: time this call (the report scales)
  void tablesReport(std::vector<std::string>& lines, double scale);
  // The two shader-visible heaps (null before the first census)
  void tablesHeaps(ID3D12DescriptorHeap*& resources, ID3D12DescriptorHeap*& samplers);

}
