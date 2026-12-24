#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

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

  // Census frames (render thread, bindings lock held): every draw's VS / PS bindings become DX12 descriptor
  // tables laid out like the root signature (14 CBV; 32 SRV + 8 UAV; 16 samplers) in shader-visible heaps. The constant
  // buffers have a table of their own: the game writes new ones for nearly every draw, the textures mostly stay.
  // Identical tables are built once. Each slot is counted by what it found, so the report says how far a real draw
  // would get.
  // The root signature's tables of one stage, in this order: graphics has VS then PS, compute only its own
  enum RootTable : uint32_t { RootCbvs, RootSrvs, RootSamplers, RootTables };

  // Where a stage's tables are in the shader-visible heaps (ok = all built, heap not full, a copy
  // behind every slot the shader reads)
  struct TableHandles {
    bool                        ok = false;
    D3D12_GPU_DESCRIPTOR_HANDLE table[RootTables] = { };
    // Render / depth target copies this stage reads: they live in target states, the draw path moves them
    ID3D12Resource*             reads[32];        // readCount of them, the rest is not set
    uint32_t                    readCount = 0;
    // Copies this stage writes through UAVs (CS), also when not ok: they are out of date then
    ID3D12Resource*             writes[8];
    uint32_t                    writeCount = 0;
  };

  // The root signature every game shader gets (graphics: VS and PS tables, or compute), null if it failed. Any thread
  Microsoft::WRL::ComPtr<ID3D12RootSignature> tablesRootSignature(ID3D12Device* device, bool compute);

  // The constant buffers written into the table at GPU handle `table` (last FrameSlots frames). After a GPU hang only:
  // nothing records then
  struct TableCb { uint64_t table; ID3D12Resource* resource; uint64_t offset, size; uint32_t slot; };
  std::vector<TableCb> tablesCbs(uint64_t table);

  void tablesBegin();   // the next part of the descriptor heap (a third of it)
  TableHandles tablesDraw(uint32_t stage, const StageBindings& b, bool sample = false);   // sample: time this call (the report scales)
  void tablesReport(std::vector<std::string>& lines, double scale);
  // The two shader-visible heaps (null before the first census)
  void tablesHeaps(ID3D12DescriptorHeap*& resources, ID3D12DescriptorHeap*& samplers);

}
