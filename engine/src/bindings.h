#pragma once

#include <cstdint>

#include "hooks.h"

namespace nier {

  // Stage 3: the D3D11 objects the Hw state cache holds (ID3D11Buffer* for vertex / constant buffers,
  // ID3D11ShaderResourceView*, ID3D11SamplerState*; the index buffer as its impl) mapped to what the DX12 side has
  // for them. Creation hooks register each D3D11 object with the key of its DX12 copy.
  enum class BindKind : uint8_t {
    Texture,          // key = Hw texture object (dx12MirrorTexture)
    StaticBuffer,     // key = buffer impl (dx12MirrorBuffer: static VB / IB)
    ImmutableCB,      // key = buffer impl (dx12MirrorBuffer)
    DynamicCB,        // key = buffer impl (dx12DynamicWrite ring versions)
    DynamicBuffer,    // dynamic VB / IB: not on DX12 yet (copied per draw in stage 3)
    Structured,       // key = structured buffer impl (dx12DynamicWrite ring versions)
    GpuResource,      // key = ID3D11Resource* (dx12EnsureGpuResource: render targets, depth, compute buffers)
    EmptyTexture,     // key = ID3D11Resource*: a texture outside the hooks copied empty (filled by a GPU copy, or by the
                      // CPU through a path not hooked yet: the census keeps counting them so that stays visible)
    Count
  };

  void bindRegister(const void* d3dObject, const void* key, BindKind kind);

  // What a bound D3D11 object (buffer, view) was registered as; false if nobody registered it
  bool bindFind(const void* d3dObject, const void*& key, BindKind& kind);
  void bindUnregisterKey(const void* key);

  // A buffer made with its data by Device vf16 / vf19 / vf28 and mirrored keyed by the ID3D11Buffer itself: registers
  // the buffer and its SRV (may be null); copy and registration go when D3D11 destroys the buffer
  void bindRegisterBuffer(void* buffer, const void* view);

  // Hw context state cache layout (ctx+0xA0): see FINDINGS "Hw layer ABI". Every 30 s one whole frame is checked:
  // each draw's bound vertex / index / constant buffers, shader resource views and samplers are looked up here, and
  // the ones nobody registered are sorted out (render targets, other textures, other buffers).
  void hookBindings(const HookedClass& device);
  // pso = notePipeline's key: the census also checks whether this draw could be sent to DX12 as it is.
  // slot = Context draw slot - 45 (0 Draw, 1 DrawIndexed, 2 / 3 instanced, 4 / 5 indirect), desc = its Hw draw desc,
  // instances = the instanced slots' count
  // a3 / a4: the draw's 3rd / 4th arguments (instances for vf47 / vf48; args buffer object and offset for vf49 / vf50)
  void bindCensusDraw(const void* ctx, uint64_t pso, uint32_t slot, const int* desc, uint64_t a3, uint64_t a4);
  // Render thread, Context vf11 (clear): recorded on the census frame
  void bindCensusClear(const void* ctx, const uint32_t* desc);
  // Render thread, Context vf18 (copy of a bound render target into another target): recorded on the census frame
  void bindCensusCopy(const void* ctx, const void* dst, int index, const int* rect);
  // Compute context vf29 (Dispatch {x, y, z, ...}): on the census frame its D3D11 compute state is counted like a
  // draw's bindings, made into compute tables and recorded on DX12
  void bindCensusDispatch(const void* computeCtx, const uint32_t* desc);
  // Compute context dispatch hook (vf29)
  void hookDispatch(HookedClass& compute);
  void reportBindings(uint32_t seconds);

}
