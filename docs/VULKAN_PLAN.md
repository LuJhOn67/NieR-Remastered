# Vulkan Backend Plan

This document maps every DirectX 12 dependency in `engine/src/`, its Vulkan equivalent, the shared-engine vs. backend boundary for switching between DX12 and Vulkan, the DXBC-to-SPIR-V shader translation options, and an incremental migration order where the DX12 backend stays working and tested after every step.

**Target Vulkan version:** Use **Vulkan 1.3** as the minimum floor (for broad Android / Turnip compatibility), and automatically opt into **Vulkan 1.4** features (`push_descriptor`, `dynamic_rendering_local_reads`, `maintenance5/6`) on desktop Windows and PC Linux ports (NVIDIA, Mesa RADV, Mesa ANV) whenever the driver reports `apiVersion >= 1.4`.

---

## 1. Where the engine depends on DirectX 12 (file by file)

### A. Core DX12 backend files (5 `.cpp` files)

| File | DX12 / DXGI dependency |
|---|---|
| `engine/src/dx12.cpp` | `ID3D12Device`, `ID3D12CommandQueue` (copy queue), `ID3D12Fence`, `ID3D12CommandAllocator`, `ID3D12GraphicsCommandList`, `ID3D12Resource` (default & upload heaps), `ID3D12PipelineState` (graphics & compute PSOs built directly from raw DXBC bytecode), `ID3D12RootSignature`, `CreateDXGIFactory2` / `D3D12CreateDevice`, persistent upload ring (`dx12DynamicWrite` / `dx12DynamicWriteRanges`), GPU-resource mirroring (`dx12EnsureGpuResource`), and append/counter 4-byte buffers (`dx12Counter`). |
| `engine/src/frame.cpp` | `ID3D12CommandQueue` (graphics queue), 3-slot `ID3D12CommandAllocator` + `ID3D12GraphicsCommandList` ring (`FrameSlots = 3`), `ID3D12Fence` per slot, deferred retirement (`frameRetire`), `ID3D12QueryHeap` (`D3D12_QUERY_HEAP_TYPE_OCCLUSION`, 256-entry ring) + read-back buffer, 65536-word read-back ring (`frameCopyValue` / `frameReadValue`), DRED (`ID3D12DeviceRemovedExtendedDataSettings` / `ID3D12DeviceRemovedExtendedData1`), and `ID3D12GraphicsCommandList2::WriteBufferImmediate` for GPU hang breadcrumbs. |
| `engine/src/tables.cpp` | Two shader-visible `ID3D12DescriptorHeap`s (CBV/SRV/UAV + Sampler) partitioned across `FrameSlots`, `D3D12SerializeRootSignature` / `CreateRootSignature` (fixed layout: 14 CBV, 32 SRV + 8 UAV, 16 samplers per stage), `CreateConstantBufferView` / `CreateShaderResourceView` / `CreateUnorderedAccessView` / `CreateSampler`, and `D3D12_GPU_DESCRIPTOR_HANDLE` table caching (`tablesDraw`). |
| `engine/src/drawpath.cpp` | Command recording: `RSSetViewports`, `RSSetScissorRects`, `OMSetRenderTargets`, `OMSetStencilRef`, `OMSetBlendFactor`, `IASetVertexBuffers`, `IASetIndexBuffer`, `IASetPrimitiveTopology`, `SetPipelineState`, `SetGraphicsRootSignature` / `SetComputeRootSignature`, `SetGraphicsRootDescriptorTable` / `SetComputeRootDescriptorTable`, `DrawInstanced`, `DrawIndexedInstanced`, `Dispatch`, `ExecuteIndirect` (`ID3D12CommandSignature` for Draw, DrawIndexed, Dispatch), `ClearRenderTargetView`, `ClearDepthStencilView`, `CopyTextureRegion`, `CopyBufferRegion`, `ResolveSubresource`, `ResourceBarrier` (explicit state tracking via `moveTo` / `homeOf` + UAV barriers), `WriteBufferImmediate` (`drawPathCounterSet`), CPU-only RTV/DSV descriptor heaps, and depth/colour comparison read-backs. |
| `engine/src/preview.cpp` | Loads Windows' system `dxgi.dll` (avoiding DXVK's `dxgi.dll` in the game folder), creates `IDXGISwapChain3` (`DXGI_SWAP_EFFECT_FLIP_DISCARD`, 3 images) on a dedicated window thread, `GetCurrentBackBufferIndex`, `CopyTextureRegion` + `PRESENT`/`COPY_DEST` barriers, `Present(0, 0)`, and `ResizeBuffers` after waiting on a temporary `ID3D12Fence`. |

### B. Headers and shared files that currently leak DX12/DXGI types

| File | What leaks |
|---|---|
| `engine/src/dx12.h`, `frame.h`, `tables.h`, `drawpath.h`, `preview.h` | Public signatures expose `ID3D12Device*`, `ID3D12GraphicsCommandList*`, `ID3D12CommandQueue*`, `ID3D12Resource*`, `ID3D12PipelineState*`, `ID3D12RootSignature*`, `D3D12_GPU_DESCRIPTOR_HANDLE`, `D3D12_VIEWPORT`, `D3D12_PRIMITIVE_TOPOLOGY_TYPE`. |
| `engine/src/fixedstate.h`, `fixedstate.cpp` | Stores D3D11/DXGI format enums (`DXGI_FORMAT`), blend/raster/depth enums, and topology types translated to `D3D12_PRIMITIVE_TOPOLOGY_TYPE` in `dx12.cpp`. |
| `engine/src/srvdesc.h`, `samplerset.h` | Translates `D3D11_SHADER_RESOURCE_VIEW_DESC` / `D3D11_SAMPLER_DESC` directly into `D3D12_SHADER_RESOURCE_VIEW_DESC` / `D3D12_SAMPLER_DESC`. |
| `engine/src/dds.h`, `texeldiff.h`, `texpack.h` | Uses `DXGI_FORMAT` enum values as format identifiers (purely numeric/data, no DX12 runtime calls). |
| `engine/src/bindings.h`, `bindings.cpp` | Calls `dx12*` / `tables*` / `drawPath*` / `frame*` / `preview*`; only 3 direct D3D12 mentions (resource state/flag checks). |
| `engine/src/dynamic.cpp`, `textures.cpp`, `shaders.cpp` | Calls `dx12DynamicWrite*`, `dx12MirrorTexture`, `dx12ValidatePipeline`; uses `DXGI_FORMAT` and `D3D12_PRIMITIVE_TOPOLOGY_TYPE` in `shaders.cpp`. |

### C. Already backend-agnostic (zero DX12 dependencies)

`main.cpp`, `game.cpp`, `hooks.cpp`, `detour.cpp`, `log.cpp`, `state.cpp`, `draws.cpp`, `buffers.cpp`, `passes.cpp`, `occlusion.cpp` (only calls `frameQueryBegin`/`End`/`Read`).

---

## 2. Vulkan 1.3 equivalent of each DX12 feature (and what is hard)

| DX12 feature (and file) | Vulkan 1.3 equivalent | Difficulty |
|---|---|---|
| `ID3D12Device` + graphics/copy queues (`dx12.cpp`, `frame.cpp`) | `VkInstance` + `VkPhysicalDevice` + `VkDevice` with graphics and transfer queues; `VMA` (Vulkan Memory Allocator) or a small sub-allocator for `DEVICE_LOCAL` and `HOST_VISIBLE \| HOST_COHERENT` memory. | Easy |
| 3-slot command list + `ID3D12Fence` (`frame.cpp`) | 3 `VkCommandPool` + `VkCommandBuffer` + `VkSemaphore` / `VK_KHR_timeline_semaphore` (core in Vulkan 1.2). | Easy |
| Persistent upload ring (`dx12.cpp`) | One persistently mapped `HOST_VISIBLE \| HOST_COHERENT` `VkBuffer` partitioned into `RingFrames` segments (alignment: `max(256, minUniformBufferOffsetAlignment, minStorageBufferOffsetAlignment)`). | Easy |
| `IDXGISwapChain3` on overlay window (`preview.cpp`) | `VK_KHR_surface` + `VK_KHR_win32_surface` + `VK_KHR_swapchain` (`VK_PRESENT_MODE_IMMEDIATE_KHR` or `MAILBOX_KHR`), `vkQueueWaitIdle` + recreate swapchain on resize. No `dxgi.dll` conflict with DXVK. | Easy |
| Occlusion queries (`frame.cpp`, `occlusion.cpp`) | `VkQueryPool` (`VK_QUERY_TYPE_OCCLUSION`, `VK_QUERY_CONTROL_PRECISE_BIT`) + `vkCmdResetQueryPool` / `vkCmdBeginQuery` / `vkCmdEndQuery` / `vkCmdCopyQueryPoolResults` into a host-visible read-back buffer. | Easy |
| Render targets & clears without prebuilt `VkRenderPass` (`drawpath.cpp`) | `VK_KHR_dynamic_rendering` (core in Vulkan 1.3): `vkCmdBeginRendering` / `vkCmdEndRendering`. Eliminates `VkRenderPass`/`VkFramebuffer` permutation caches. | Medium |
| Resource barriers (`drawpath.cpp` `moveTo`) | `VK_KHR_synchronization2` (core in Vulkan 1.3): `vkCmdPipelineBarrier2` with `VkImageMemoryBarrier2` / `VkBufferMemoryBarrier2`. Depth-stencil layouts require `VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL` vs `DEPTH_STENCIL_READ_ONLY_OPTIMAL`. | Medium |
| `ExecuteIndirect` (`drawpath.cpp`) | `vkCmdDrawIndirect`, `vkCmdDrawIndexedIndirect`, `vkCmdDispatchIndirect`. Struct layouts match D3D11/D3D12 (`DrawInstanced`, `DrawIndexedInstanced`, `Dispatch`). | Easy |
| `ResolveSubresource` (`drawpath.cpp`) | `vkCmdResolveImage` (needs `TRANSFER_SRC_OPTIMAL` / `TRANSFER_DST_OPTIMAL` layouts). | Easy |
| **Raw DXBC -> PSO** (`dx12.cpp`, `shaders.cpp`) | **Hard.** Vulkan requires SPIR-V (`VkShaderModule`), not DXBC. Requires a DXBC-to-SPIR-V translator (see Section 4) and remapping D3D11 `b#`/`t#`/`s#`/`u#` registers to Vulkan `(set, binding)` slots. Also note D3D11's clip-space Y-up vs Vulkan's Y-down (solvable with negative viewport height via `VK_KHR_maintenance1`, core in 1.1). | **Hard** |
| **Per-stage descriptor tables** (`tables.cpp`) | **Hard.** `tables.cpp` caches 14 CBV + 32 SRV + 8 UAV + 16 samplers per stage with near-zero CPU overhead. On Vulkan: either `VK_EXT_descriptor_buffer` (closest 1:1 to DX12 descriptor heaps) or a ring of `VkDescriptorPool`s + `vkUpdateDescriptorSets` per unique table hash (matching `tables.cpp`'s existing deduplication). | **Hard** |
| **Typeless formats & reinterpreted views** (`srvdesc.h`, `dx12.cpp`) | **Hard.** NieR creates `*_TYPELESS` textures and views them as `UNORM`, `SRGB`, `UINT`, or `R32_FLOAT` (depth). Vulkan requires `VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT` + `VK_KHR_image_format_list` and explicit `VkImageAspectFlags` (`DEPTH_BIT` vs `STENCIL_BIT` vs `COLOR_BIT`) on every `VkImageView` and barrier. | **Hard** |
| **Append/consume hidden counters + `WriteBufferImmediate`** (`drawpath.cpp`, `dx12.cpp`) | **Hard.** `drawPathCounterSet` uses `WriteBufferImmediate` and `drawPathCounterCopy` copies a 4-byte counter buffer. In Vulkan: `vkCmdFillBuffer` / `vkCmdUpdateBuffer` (outside render pass) + `vkCmdCopyBuffer` on a dedicated 4-byte `VkBuffer`, bound at the counter binding emitted by the DXBC->SPIR-V translator. | **Hard** |
| **GPU hang breadcrumbs / DRED** (`frame.cpp`) | **Hard.** No universal Vulkan equivalent to DRED. Use `VK_NV_device_diagnostic_checkpoints` (NVIDIA) / `VK_AMD_buffer_marker` (AMD) when present, falling back to `vkCmdUpdateBuffer` markers into a host-visible buffer. | Medium |

---

## 3. Shared engine vs. backend boundary

Keep all game hooking, RTTI, state caching, D3D11 read-backs, DDS/texpack loading, and `nodraw` logic in the **shared engine** (`main`, `game`, `hooks`, `detour`, `draws`, `passes`, `buffers`, `textures`, `dynamic`, `shaders`, `bindings`, `occlusion`, `fixedstate`, `dds`, `texpack`, `log`).

Split everything below `bindings.cpp` / `dynamic.cpp` / `passes.cpp` behind one backend interface (`engine/src/backend.h`) selected once at startup (e.g. `nier_engine\vulkan` file -> Vulkan backend, default -> DX12 backend):

```text
Shared engine (D3D11 hooks + game ABI)
  bindings.cpp, dynamic.cpp, passes.cpp, draws.cpp, textures.cpp, buffers.cpp, shaders.cpp, occlusion.cpp
        │
        ▼  engine/src/backend.h  (opaque handles: GpuRes, GpuPso, GpuTable; BackendFormat = uint32_t DXGI_FORMAT)
┌───────────────────────────────┬───────────────────────────────┐
│  backend_dx12/                │  backend_vk/                  │
│  dx12.cpp, frame.cpp,         │  vk_device.cpp, vk_frame.cpp, │
│  tables.cpp, drawpath.cpp,    │  vk_tables.cpp, vk_draw.cpp,  │
│  preview.cpp                  │  vk_preview.cpp, vk_shader.cpp│
└───────────────────────────────┴───────────────────────────────┘
```

Key design rules for `backend.h`:
1. **No `ID3D12*` or `Vk*` types in `backend.h`:** use opaque 64-bit handles (`struct GpuRes { uint64_t id; };`, `GpuPso`, `GpuTable`) and plain structs (`Viewport`, `Rect`, `ClearDesc`, `StageBindings` keyed by `const void*` D3D11 pointers just like today).
2. **Keep `DXGI_FORMAT` as `uint32_t` across the boundary:** `dds.h`, `texpack.h`, `fixedstate.h`, and `bindings.cpp` already speak `DXGI_FORMAT`; only `backend_vk` maps `DXGI_FORMAT -> VkFormat`.
3. **One virtual interface or function-pointer table (`Backend* g_backend`):** single pointer dereference per frame/draw, zero template bloat, easy to swap at boot or mock in `parsers_test`.
4. **D3D11 resource descriptors stay read in `bindings.cpp`:** `dx12EnsureGpuResource(void* d3d11Resource)` becomes `backend->ensureGpuResource(key, ResourceDesc)` where `ResourceDesc` is a plain POD struct filled from `ID3D11Texture2D::GetDesc` / `ID3D11Buffer::GetDesc` in shared code. That removes all `<d3d11.h>` includes from `backend_vk/`.

---

## 4. Translating the game's DXBC shaders to SPIR-V

NieR:Automata ships compiled **DXBC** (Shader Model 5.0). DX12 consumes DXBC directly (`dx12.cpp`); Vulkan requires **SPIR-V**.

| Option | How it works | License | Pros | Cons |
|---|---|---|---|---|
| **DXVK `dxbc` compiler** (`src/dxbc/`) | Compiles DXBC directly to SPIR-V in-process (C++). | **zlib** (permissive; static linking OK) | Battle-tested on **NieR:Automata itself** (same shaders, append counters, structured buffers, `SV_Position`/clip-space); fast (~1 ms/shader); zero runtime DLLs; permissive license. | Needs trimming out DXVK's internal `DxvkShader` wrapper into a standalone static lib (~15 files from `src/dxbc/` + `src/spirv/`). |
| **vkd3d-shader** (Wine / Proton) | C library translating DXBC directly to SPIR-V (`vkd3d_shader_compile`). | **LGPL-2.1+** | Clean standalone C API; actively maintained; handles SM5.0 well. | **LGPL-2.1+** requires dynamic linking (`vkd3d-shader.dll` next to `dinput8.dll`) or releasing object files; slower build setup on MSVC (needs MinGW/Meson). |
| **dxil-spirv** (Valve / vkd3d-proton) | Translates DXIL -> SPIR-V (needs DXBC -> DXIL first, e.g. via `dxbc2dxil` / Mesa). | **LGPL-2.1+** | Modern, handles DX12 idioms. | Does **not** take DXBC directly; adds a two-hop pipeline + LGPL-2.1+. |
| **Mesa NIR (`dxbc_to_nir` -> `nir_to_spirv`)** | Translates DXBC -> NIR -> SPIR-V. | **MIT** | Permissive license. | Huge dependency footprint (Mesa build system) for a single DLL mod. |

**Recommendation:** Use **DXVK's `dxbc` + `spirv` compiler** (zlib license), extracted as a small CMake static library (`engine/third_party/dxbc_spirv/`). It is permissive, compiles cleanly with MSVC C++20, requires no extra DLL next to `dinput8.dll`, and is already proven against every shader in NieR:Automata. Cache translated SPIR-V on disk (`nier_engine\vk_cache\`, keyed by shader hash from `shaders.cpp`) so subsequent launches skip translation.

---

## 5. Step-by-step migration order (DX12 stays working after every step)

Every step below must keep `parsers_test.exe` and `dx12_test.exe` passing and DX12 rendering unchanged in-game:

1. **Decouple POD descriptions from D3D12 headers:**
   - Replace `D3D12_PRIMITIVE_TOPOLOGY_TYPE` in `dx12.h` / `shaders.cpp` / `fixedstate.h` with a small `enum class TopologyType : uint8_t` (mapped to `D3D12_*` inside `dx12.cpp`).
   - Extract `ResourceDesc` (width, height, mips, arraySize, samples, format, bindFlags, byteWidth) in `bindings.cpp` before calling `dx12EnsureGpuResource`.
2. **Introduce `engine/src/backend.h` wrapping the existing DX12 functions:**
   - Define `RenderBackend` with the exact surface already used by `bindings.cpp`, `dynamic.cpp`, `passes.cpp`, `textures.cpp`, `buffers.cpp`, `shaders.cpp`, `occlusion.cpp`.
   - Implement `Dx12Backend` as a thin forwarder to the existing `dx12.cpp` / `frame.cpp` / `tables.cpp` / `drawpath.cpp` / `preview.cpp`.
   - Remove all `<d3d12.h>` includes from `bindings.cpp`, `dynamic.cpp`, `textures.cpp`, `shaders.cpp`.
3. **Add standalone DXBC -> SPIR-V library + unit test:**
   - Build the zlib `dxbc_spirv` translator as a CMake target and add a `parsers_test` case compiling a minimal SM5 VS/PS/CS DXBC blob to valid SPIR-V (verified by magic `0x07230203` and binding map).
4. **Vulkan device, frame ring, and preview swapchain (`backend_vk` skeleton):**
   - Implement `VkBackend` init (`VkInstance`, `VkDevice`, timeline semaphore frame ring, `VK_KHR_win32_surface` preview window with resize) behind `nier_engine\vulkan`.
   - Verify with a `vk_test` target (clear swapchain + present + resize).
5. **Vulkan resource mirroring & upload ring:**
   - Mirror static textures (DDS + `texpack.h`), static buffers, GPU render targets/depth (`VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT`), and the persistently mapped dynamic upload ring.
6. **Vulkan descriptor tables & pipelines:**
   - Implement `vk_tables.cpp` (hash-cached descriptor sets or `VK_EXT_descriptor_buffer`) and graphics/compute `VkPipeline` creation from translated SPIR-V + `FixedState` (`VK_KHR_dynamic_rendering`, negative viewport height).
7. **Vulkan command recording, barriers, resolves, occlusion queries, and compute:**
   - Port `drawpath.cpp` recording to `vk_draw.cpp` (`vkCmdBeginRendering`, `vkCmdPipelineBarrier2`, `vkCmdDraw*`, `vkCmdDispatch*`, `vkCmdResolveImage`, occlusion query pool, append counters).
8. **In-game parity & `nodraw` verification on Vulkan:**
   - Run the same `census` comparison (D3D11 vs Vulkan depth/colour targets), then enable `continuous` + `preview` + `nodraw` on Vulkan and compare visual parity and frame times against DX12.
