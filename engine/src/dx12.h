#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "dxbc.h"
#include "fixedstate.h"
#include "frame.h"

namespace nier {

  enum class BindKind : uint8_t;

  // Stage 2: our own DX12 device next to the game's renderer. Every texture the game creates from a DDS is copied
  // into a DX12 texture on a worker thread (the game keeps drawing with its own D3D11 / DXVK path for now), so the
  // DX12 side builds up the same resources before it takes over any drawing.
  void dx12MirrorTexture(const void* hwTexture, const uint8_t* dds, uint32_t size, bool srgb);

  // The game destroyed this Hw texture object: drop its waiting job and its DX12 copy
  void dx12ReleaseTexture(const void* hwTexture);

  // Static vertex / index buffers, keyed by the Hw buffer impl block (the Hw buffer objects live in reused pools,
  // the impl is allocated per buffer and freed by the game's buffer release function)
  void dx12MirrorBuffer(const void* impl, const void* data, uint32_t size);
  // Same, but there when this returns: for small buffers the game makes and draws with in the same frame. Lives in upload
  // memory, so it can only be read by shaders (no state changes)
  void dx12MirrorBufferNow(const void* impl, const void* data, uint32_t size);
  void dx12ReleaseBuffer(const void* impl);

  // A combination of the game's own shaders (DXBC) and input layout seen at draw time. The DX12 side builds a
  // graphics pipeline state object from it (root signature: VS / PS tables of 14 CBV, 32 SRV, 16 samplers like the
  // Hw state cache, plus 8 UAV for PS) to prove the original shaders run on DX12 as they are.
  struct PipelineElement {
    const char* semantic = nullptr;     // the game's own string (static, in the exe)
    uint32_t    semanticIndex = 0;
    uint32_t    format = 0;             // DXGI_FORMAT
    uint32_t    slot = 0;
    uint32_t    offset = 0;

    bool operator==(const PipelineElement&) const = default;
  };

  struct PipelineJob {
    std::shared_ptr<const std::vector<uint8_t>>         vs, ps;      // ps may be null (depth only)
    std::shared_ptr<const std::vector<PipelineElement>> elements;    // may be null (no vertex input)
    std::shared_ptr<const FixedState>                   fixed;       // real blend / raster / depth / targets
    D3D12_PRIMITIVE_TOPOLOGY_TYPE                       topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    uint64_t                                            key = 0;     // notePipeline's hash of the combination
  };

  void dx12ValidatePipeline(PipelineJob job);

  // The PSO built for a notePipeline key. Pending = not built yet (queued, or its shaders were never seen)
  enum class DxPso : uint8_t { Ok, Pending, Failed };
  DxPso dx12FindPipeline(uint64_t key, Microsoft::WRL::ComPtr<ID3D12PipelineState>* out = nullptr);

  // The slots the PSO's vertex and pixel shader read. false = not known (PSO not built yet, or a shader without RDEF):
  // the caller then treats every slot as used
  bool dx12PipelineUse(uint64_t key, DxbcUse& vs, DxbcUse& ps);

  // Data the game rewrites every frame (constant buffer updates, structured buffer uploads): each write is copied
  // into the current frame's segment of one persistently mapped upload buffer (RingFrames segments, 256-byte aligned like a
  // CBV) and the latest version per key (the game's buffer impl) is remembered for the draw path (stage 3).
  // elementAlign: the version's place in the ring is a multiple of it (structured buffers: their stride, so an SRV
  // can start at a whole element); constant buffers keep the 256-byte CBV alignment
  void dx12DynamicWrite(const void* key, const void* data, uint32_t size, uint32_t elementAlign = 0);

  // A ring version may be drawn with up to RingAge frames after its write. Its segment comes round only when the GPU is
  // done with all those frames, and one more: a draw can look a version up just before the frame changes
  constexpr uint32_t RingAge = 2u;
  constexpr uint32_t RingFrames = FrameSlots + RingAge + 1u;
  inline bool ringFresh(uint32_t now, uint32_t written) {
    return now - written <= RingAge;
  }
  struct DynamicVersion {
    uint64_t offset = 0;                      // in the ring buffer
    uint32_t size = 0;
    uint32_t frame = 0;
    // The contents, up to ShadowMax bytes: a buffer the game writes once and draws with for many frames is put in the
    // ring again when its version is older than RingAge
    static constexpr uint32_t ShadowMax = 65536u;
    std::vector<uint8_t> shadow;
    uint32_t align = 0;                       // the write's elementAlign, for that second write

    // Every write, also one of only some ranges: data is the whole buffer
    void keep(const uint8_t* data, uint32_t bytes, uint32_t elementAlign) {
      align = elementAlign;

      if (bytes <= ShadowMax)
        shadow.assign(data, data + bytes);
      else
        shadow.clear();
    }
  };
  // Bytes a ring version takes: room to move its start up to a whole element, rounded to 256 so the ring head
  // stays 256-aligned for the CBVs after it (a stride of 48 once moved it off 256 and D3D12 removed the device)
  inline uint64_t ringSpan(uint32_t size, uint32_t elementAlign) {
    uint64_t pad = elementAlign > 1u ? elementAlign - 1u : 0u;
    return (uint64_t(size) + pad + 255u) & ~uint64_t(255u);
  }

  // The same for a dynamic vertex / index buffer of which the game rewrote only some byte ranges: the version keeps
  // the whole buffer size in the ring (draw offsets stay valid) but only the ranges are copied
  struct ByteRange { uint32_t offset, size; };
  void dx12DynamicWriteRanges(const void* key, const uint8_t* image, uint32_t size, const ByteRange* ranges, size_t count,
    uint32_t elementAlign = 0);

  // Called on the first write of a new frame (Device vf3 count changed): the next segment of the ring starts
  void dx12FrameEnd();

  // Resources the game creates on the GPU (render targets, depth buffers, buffers written by compute): made on the
  // DX12 side from the D3D11 resource's own desc (same format, size, mips, samples, bind flags) the first time a
  // draw needs one. Contents come from DX12 rendering in stage 3. Returns false if it could not be made.
  bool dx12EnsureGpuResource(void* d3d11Resource);

  // Stage 3 descriptor tables: the DX12 copy behind a binding registered as (kind, key) in bindings.h. Ring copies
  // (dynamic CB, structured) are the latest version; a constant buffer written more than FrameSlots frames ago (its
  // ring segment holds newer data) is written to the ring again from the CPU copy kept of it; Stale = no such copy,
  // or a buffer the game's compute fills that none of our dispatches wrote yet (out.resource is set then).
  enum class DxFind : uint8_t { Ok, NoCopy, Stale };
  struct DxCopy {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    uint64_t                               offset = 0;   // in the resource (ring copies)
    uint64_t                               size = 0;     // bytes from offset (buffers)
    D3D12_RESOURCE_FLAGS                   flags = D3D12_RESOURCE_FLAG_NONE;
  };
  // Goes up after any change of which D3D11 object has which copy (ring copies aside): answers kept from an older
  // version are looked up again
  inline std::atomic<uint32_t> g_copyVersion{ 0 };
  DxFind dx12FindCopy(BindKind kind, const void* key, DxCopy& out);
  // The newest contents of a buffer in the ring, at most `bytes`; false if it is unknown or too big to be kept
  bool dx12DynamicRead(const void* key, std::vector<uint8_t>& out, size_t bytes);
  uint64_t dx12WaitsLate();   // draws so far whose copy or pipeline did not come within a frame's wait

  // A mark on the copy itself, so a copy made again starts unwritten. The game's light loop only ends on a value its
  // compute shader writes: a draw that reads the list before that never finishes (GPU hang)
  inline constexpr GUID DxWrittenId = { 0x2f0c9a51, 0x7d1e, 0x4b36, { 0xa4, 0x18, 0x3e, 0x92, 0x6b, 0xd0, 0x57, 0xc3 } };
  inline bool dx12Written(ID3D12Resource* r) { UINT size = 0; return SUCCEEDED(r->GetPrivateData(DxWrittenId, &size, nullptr)) && size; }
  inline void dx12MarkWritten(ID3D12Resource* r) { if (!dx12Written(r)) r->SetPrivateData(DxWrittenId, 1u, "w"); }
  // The game wrote it and we did not: ours is out of date. An old light list has another row length than the new lights,
  // so the loop above steps over its end values
  inline void dx12MarkUnwritten(ID3D12Resource* r) {
    if (dx12Written(r)) {
      r->SetPrivateData(DxWrittenId, 0u, nullptr);
      g_copyVersion++;
    }
  }
  // D3D11 hides the counter of an append / counter buffer; D3D12 wants a buffer for it. It hangs on the copy and dies
  // with it. Null when there is none and `make` is null
  inline constexpr GUID DxCounterId = { 0x8e4d1b07, 0x35c2, 0x4f9a, { 0x9b, 0x60, 0xd4, 0x1f, 0x28, 0x7a, 0xe5, 0x3c } };
  inline Microsoft::WRL::ComPtr<ID3D12Resource> dx12Counter(ID3D12Resource* r, ID3D12Device* make = nullptr) {
    Microsoft::WRL::ComPtr<ID3D12Resource> c;
    UINT size = sizeof(void*);

    if (SUCCEEDED(r->GetPrivateData(DxCounterId, &size, c.GetAddressOf())) || !make)
      return c;

    D3D12_HEAP_PROPERTIES heap = { };
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = { };
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = sizeof(uint32_t);
    d.Height = d.DepthOrArraySize = d.MipLevels = 1u;
    d.SampleDesc.Count = 1u;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    if (SUCCEEDED(make->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c))))
      r->SetPrivateDataInterface(DxCounterId, c.Get());

    return c;
  }
  inline DxFind dx12Filled(const DxCopy& c) {
    return c.size && (c.flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && !dx12Written(c.resource.Get()) ? DxFind::Stale : DxFind::Ok;
  }
  ID3D12Device* dx12Device();   // null until the worker made it, or after it failed
  // Compute: root signature {14 CBVs; 32 SRVs + 8 UAVs; 16 samplers}; a PSO per game compute shader,
  // made on first use from its DXBC (the key: held, so its address is not used again); null if it failed (kept failed)
  ID3D12RootSignature* dx12ComputeRootSignature();
  ID3D12PipelineState* dx12ComputePipeline(const std::shared_ptr<const std::vector<uint8_t>>& bytecode);

  void dx12Report(uint32_t seconds);

}
