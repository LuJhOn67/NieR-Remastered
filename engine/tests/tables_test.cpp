// The descriptor tables and the recorded compute work against a software D3D11 / D3D12 device, with made-up copies instead of the game's
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstring>
#include <map>

#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include "../src/bindings.h"
#include "../src/drawpath.h"
#include "../src/dx12.h"
#include "../src/fixedstate.h"
#include "../src/frame.h"
#include "../src/tables.h"

using Microsoft::WRL::ComPtr;

namespace {

  ID3D12Device* g_device = nullptr;
  std::map<const void*, nier::BindKind> g_kinds;
  std::map<const void*, nier::DxCopy> g_copies, g_ring;
  ComPtr<ID3D12RootSignature> g_csRoot;
  ComPtr<ID3D12PipelineState> g_csPso;
  int g_lookups = 0;

}

namespace nier {

  // What tables.cpp and drawpath.cpp ask the rest of the engine
  ID3D12Device* dx12Device() {
    return g_device;
  }

  bool bindFind(const void* obj, const void*& key, BindKind& kind) {
    auto it = g_kinds.find(obj);

    if (it == g_kinds.end())
      return false;

    key = obj;
    kind = it->second;
    return true;
  }

  DxFind dx12FindCopy(BindKind kind, const void* key, DxCopy& copy) {
    g_lookups++;

    if (kind == BindKind::DynamicCB && g_ring.count(key)) {
      copy = g_ring[key];
      return DxFind::Ok;
    }

    auto it = g_copies.find(key);

    if (it == g_copies.end())
      return DxFind::NoCopy;

    copy = it->second;
    return dx12Filled(copy);
  }

  // The ring: one upload buffer per write here, the data not at its start
  void dx12DynamicWrite(const void* key, const void* data, uint32_t size, uint32_t align) {
    D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_UPLOAD };
    D3D12_RESOURCE_DESC d = { D3D12_RESOURCE_DIMENSION_BUFFER, 0u, std::max(256u, align) + size, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, { 1u, 0u }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
    DxCopy& c = g_ring[key];
    uint8_t* p = nullptr;
    assert(SUCCEEDED(g_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&c.resource))));
    assert(SUCCEEDED(c.resource->Map(0, nullptr, reinterpret_cast<void**>(&p))));
    c.offset = std::max(256u, align);
    std::memcpy(p + c.offset, data, size);
    c.size = size;
  }

  void dx12ReleaseBuffer(const void* key) {
    frameRetire(g_ring[key].resource);
    g_ring.erase(key);
  }

  bool dx12EnsureGpuResource(void* key) { return g_copies.count(key) != 0; }
  ID3D12RootSignature* dx12ComputeRootSignature() { return g_csRoot.Get(); }
  ID3D12PipelineState* dx12ComputePipeline(const std::shared_ptr<const std::vector<uint8_t>>&) { return g_csPso.Get(); }

  // Draws are not recorded here
  DxPso dx12FindPipeline(uint64_t, ComPtr<ID3D12PipelineState>*) { return DxPso(); }
  uint64_t dx12WaitsLate() { return 0; }
  std::shared_ptr<const FixedState> currentFixedState(void*) { return nullptr; }
  uint64_t drawStateVersion() { return 0; }

}

// The compute work of a frame through our own command list: args the CPU filled, an indirect dispatch that appends, its
// counter copied into the args of the next one
static void testDispatches(ID3D12Device* device, ID3D11Device* d3d11) {
  using namespace nier;
  const char* hlsl = "AppendStructuredBuffer<uint> o : register(u1); [numthreads(5, 1, 1)] void main() { o.Append(7); }";
  ComPtr<ID3DBlob> code;
  assert(SUCCEEDED(D3DCompile(hlsl, std::strlen(hlsl), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr)));
  g_csRoot = tablesRootSignature(device, true);
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd = { };
  pd.pRootSignature = g_csRoot.Get();
  pd.CS = { code->GetBufferPointer(), code->GetBufferSize() };
  assert(SUCCEEDED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_csPso))));

  constexpr uint32_t Bytes = 512u;
  D3D11_BUFFER_DESC bd = { Bytes, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0u, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4u };
  D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0u, Bytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, { 1u, 0u }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
  D3D12_HEAP_PROPERTIES gpu = { D3D12_HEAP_TYPE_DEFAULT }, back = { D3D12_HEAP_TYPE_READBACK };
  ComPtr<ID3D11Buffer> buffers[4];
  const auto& [list, args, result, lone] = buffers;     // lone: the game's buffer we have no copy of

  for (auto& b : buffers) {
    assert(SUCCEEDED(d3d11->CreateBuffer(&bd, nullptr, &b)));
    DxCopy& c = g_copies[b.Get()];
    c.size = Bytes;
    c.flags = rd.Flags;
    assert(SUCCEEDED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.resource))));
  }

  g_copies.erase(lone.Get());
  D3D11_UNORDERED_ACCESS_VIEW_DESC vd = { DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER };
  vd.Buffer = { 0u, Bytes / 4u, D3D11_BUFFER_UAV_FLAG_APPEND };
  ComPtr<ID3D11UnorderedAccessView> uav;
  assert(SUCCEEDED(d3d11->CreateUnorderedAccessView(list.Get(), &vd, &uav)));
  StageBindings b;
  b.uav[1] = uav.Get();
  const auto bytecode = std::make_shared<const std::vector<uint8_t>>(1);
  const uint32_t groups[6] = { 99u, 99u, 99u, 2u, 1u, 1u };

  drawPathBegin(true);
  TableHandles tables = tablesDraw(2u, b);
  assert(tables.ok && tables.writeCount == 1u);
  drawPathFill(args.Get(), groups, sizeof(groups));
  drawPathCounterSet(list.Get(), 3u);
  assert(drawPathDispatch(&bytecode, bytecode, tables, 0u, 0u, 0u, args.Get(), 12u));     // 3 + 2 groups of 5 = 13
  assert(!drawPathDispatch(&bytecode, bytecode, tables, 0u, 0u, 0u, lone.Get(), 0u));     // args unknown: skipped
  drawPathCounterCopy(args.Get(), 12u, list.Get());
  assert(drawPathDispatch(&bytecode, bytecode, tables, 0u, 0u, 0u, args.Get(), 12u));     // 13 + 13 groups of 5 = 78
  assert(drawPathDispatch(&bytecode, bytecode, tables, 1u, 2u, 1u, nullptr, 0u));         // direct: + 10 = 88
  drawPathCounterCopy(result.Get(), 4u, list.Get());
  drawPathCounterCopy(result.Get(), Bytes, list.Get());                            // past the end: ignored

  // The game copies a compute buffer to read it: ours is taken at the same point. A source we lack leaves nothing
  ComPtr<ID3D11DeviceContext> immediate;
  d3d11->GetImmediateContext(&immediate);
  ComPtr<ID3D11Buffer> twin, regionTwin, unknown;
  assert(SUCCEEDED(d3d11->CreateBuffer(&bd, nullptr, &twin)) && SUCCEEDED(d3d11->CreateBuffer(&bd, nullptr, &regionTwin))
      && SUCCEEDED(d3d11->CreateBuffer(&bd, nullptr, &unknown)));
  drawPathCountWatch(immediate.Get());
  immediate->CopyResource(twin.Get(), result.Get());
  D3D11_BOX box = { 4u, 0u, 0u, 8u, 1u, 1u };
  immediate->CopySubresourceRegion(regionTwin.Get(), 0u, 0u, 0u, 0u, result.Get(), 0u, &box);
  drawPathCountKeep();
  immediate->CopyResource(unknown.Get(), lone.Get());
  assert(drawPathCountCopies() == 2u);
  drawPathEnd(nullptr);
  immediate->CopyResource(twin.Get(), result.Get());                               // outside a recorded frame: ignored
  assert(drawPathCountCopies() == 0u);

  ComPtr<ID3D12Resource> readback;
  rd.Flags = D3D12_RESOURCE_FLAG_NONE;
  assert(SUCCEEDED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));
  frameList().list->CopyResource(readback.Get(), g_copies[result.Get()].resource.Get());
  uint64_t fence = frameFence();
  frameNext(device, nullptr, 5);

  for (int i = 0; i < 200 && !frameDone(fence); i++)
    Sleep(10);

  const uint32_t* got = nullptr;
  assert(frameDone(fence) && SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint32_t**>(&got)))));
  assert(got[0] == 0u && got[1] == 88u && got[2] == 0u);
  uint32_t game[Bytes / 4u] = { 0u, 87u };
  CountCompare counts;
  drawPathCountCompare(unknown.Get(), game, Bytes, counts);
  assert(counts.compared == 0u);
  drawPathCountCompare(twin.Get(), game, Bytes, counts);
  assert(counts.compared == Bytes / 4u && counts.nonzero == 1u && counts.differ == 1u && counts.game == 87u && counts.ours == 88u);
  CountCompare again;
  drawPathCountCompare(twin.Get(), game, Bytes, again);                            // consumed after reading once
  assert(again.compared == 0u);
  // Second copy into the same dst buffer must survive (watchRelease must not fire and erase it)
  drawPathBegin(true);
  immediate->CopyResource(twin.Get(), result.Get());
  D3D11_BOX emptyBox = { 4u, 0u, 0u, 4u, 1u, 1u };
  immediate->CopySubresourceRegion(twin.Get(), 0u, 0u, 0u, 0u, result.Get(), 0u, &emptyBox);   // empty box: ignored
  assert(drawPathCountCopies() == 1u);
  drawPathEnd(nullptr);
  frameNext(device, nullptr, 6u);
  for (int i = 0; i < 200 && !frameDone(fence + 1u); i++)
    Sleep(10);
  CountCompare second;
  drawPathCountCompare(twin.Get(), game, Bytes, second);
  assert(second.compared == Bytes / 4u && second.differ == 1u && second.ours == 88u);
  CountCompare reg;
  uint32_t regGame = 88u;
  drawPathCountCompare(regionTwin.Get(), &regGame, sizeof(regGame), reg);
  assert(reg.compared == 1u && reg.nonzero == 1u && reg.differ == 0u);
  assert(SUCCEEDED(device->GetDeviceRemovedReason()));
  g_copies.clear();
}

// MSAA: a multisampled target is cleared, and the game's resolve of it reaches the plain texture
static void testResolve(ID3D12Device* device, ID3D11Device* d3d11) {
  using namespace nier;
  constexpr UINT Size = 64u;
  D3D11_TEXTURE2D_DESC td = { Size, Size, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 4u, 0u }, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET };
  D3D12_HEAP_PROPERTIES gpu = { D3D12_HEAP_TYPE_DEFAULT }, back = { D3D12_HEAP_TYPE_READBACK };
  D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, Size, Size, 1u, 1u, td.Format, { 4u, 0u }, D3D12_TEXTURE_LAYOUT_UNKNOWN,
    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
  ComPtr<ID3D11Texture2D> ms, plain, unknown;
  ComPtr<ID3D11RenderTargetView> view;
  ComPtr<ID3D11DeviceContext> context;
  assert(SUCCEEDED(d3d11->CreateTexture2D(&td, nullptr, &ms)) && SUCCEEDED(d3d11->CreateRenderTargetView(ms.Get(), nullptr, &view)));
  assert(SUCCEEDED(d3d11->CreateTexture2D(&td, nullptr, &unknown)));
  td.SampleDesc.Count = 1u;
  assert(SUCCEEDED(d3d11->CreateTexture2D(&td, nullptr, &plain)));

  for (auto t : { ms.Get(), plain.Get() }) {
    DxCopy& c = g_copies[t];
    c.flags = rd.Flags;
    assert(SUCCEEDED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&c.resource))));
    rd.SampleDesc.Count = 1u;
  }

  ID3D12Resource* result = g_copies[plain.Get()].resource.Get();
  const uint32_t clear[4] = { 0x80FF4020u, 0u, 0u, 1u };      // ARGB, colour only
  d3d11->GetImmediateContext(&context);
  context->OMSetRenderTargets(1, view.GetAddressOf(), nullptr);
  drawPathBegin(true);
  assert(!drawPathClear(nullptr, clear));
  assert(drawPathClear(context.Get(), clear));
  assert(drawPathResolve(ms.Get(), 0u, plain.Get(), 0u, td.Format));
  assert(!drawPathResolve(unknown.Get(), 0u, plain.Get(), 0u, td.Format));   // a target we have no copy of: left out
  drawPathEnd(nullptr);
  context->OMSetRenderTargets(0, nullptr, nullptr);

  ComPtr<ID3D12Resource> readback;
  D3D12_RESOURCE_DESC bd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0u, Size * Size * 4u, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, { 1u, 0u }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
  assert(SUCCEEDED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));
  D3D12_RESOURCE_BARRIER b = { };
  b.Transition = { result, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
  D3D12_TEXTURE_COPY_LOCATION dl = { readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, sl = { result, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
  dl.PlacedFootprint.Footprint = { td.Format, Size, Size, 1u, Size * 4u };
  {
    auto frame = frameList();
    assert(frame.list);
    frame.list->ResourceBarrier(1, &b);
    frame.list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  }
  uint64_t fence = frameFence();
  frameNext(device, nullptr, 7);

  for (int i = 0; i < 200 && !frameDone(fence); i++)
    Sleep(10);

  const uint32_t* got = nullptr;
  assert(frameDone(fence) && SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint32_t**>(&got)))));
  assert(got[0] == 0x802040FFu && got[Size * Size - 1u] == 0x802040FFu);   // RGBA in memory
  assert(SUCCEEDED(device->GetDeviceRemovedReason()));
  g_copies.clear();
}

// The CPU's writes into a light map (texture array): all of a big slice, then a box of it. Only that box changes
static void testTextureUpdate(ID3D12Device* device, ID3D11Device* d3d11) {
  using namespace nier;
  constexpr UINT Size = 512u, Bytes = Size * Size * 8u;
  D3D12_HEAP_PROPERTIES gpu = { D3D12_HEAP_TYPE_DEFAULT }, back = { D3D12_HEAP_TYPE_READBACK };
  D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, Size, Size, 2u, 1u, DXGI_FORMAT_R16G16B16A16_FLOAT, { 1u, 0u },
    D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
  D3D11_BUFFER_DESC kd = { 256u, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE };
  ComPtr<ID3D11Buffer> key;                       // only its address is used
  assert(SUCCEEDED(d3d11->CreateBuffer(&kd, nullptr, &key)));
  DxCopy& c = g_copies[key.Get()];
  c.flags = rd.Flags;
  assert(SUCCEEDED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&c.resource))));

  std::vector<uint64_t> whole(Size * Size, 1u), part(20u * 4u, 2u);
  D3D11_BOX box = { 7u, 9u, 0u, 17u, 13u, 1u };   // 10 x 4, rows 20 texels apart in memory
  drawPathTexture(key.Get(), 1u, nullptr, whole.data(), Size * 8u, true);
  drawPathTexture(key.Get(), 1u, &box, part.data(), 20u * 8u, false);

  ComPtr<ID3D12Resource> readback;
  D3D12_RESOURCE_DESC bd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0u, Bytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, { 1u, 0u }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
  assert(SUCCEEDED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))));
  D3D12_RESOURCE_BARRIER b = { };
  b.Transition = { c.resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE };
  D3D12_TEXTURE_COPY_LOCATION dl = { readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, sl = { c.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
  sl.SubresourceIndex = 1u;
  dl.PlacedFootprint.Footprint = { rd.Format, Size, Size, 1u, Size * 8u };
  {
    auto frame = frameList();
    assert(frame.list);
    frame.list->ResourceBarrier(1, &b);
    frame.list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
  }
  uint64_t fence = frameFence();
  frameNext(device, nullptr, 6);

  for (int i = 0; i < 200 && !frameDone(fence); i++)
    Sleep(10);

  const uint64_t* got = nullptr;
  assert(frameDone(fence) && SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint64_t**>(&got)))));

  for (UINT y = 0; y < Size; y++) {
    for (UINT x = 0; x < Size; x++)
      assert(got[y * Size + x] == (x >= 7u && x < 17u && y >= 9u && y < 13u ? 2u : 1u));
  }

  assert(SUCCEEDED(device->GetDeviceRemovedReason()));
  g_copies.clear();
}

// Draws one pixel with the engine's root signature and tables. The shaders read slot 1 of everything, slot 0 holds wrong
// values: a descriptor in the wrong slot, table or stage changes the pixel
static void testTableContents(ID3D12Device* device, ID3D11Device* d3d11) {
  using namespace nier;
  const char* hlsl =
    "cbuffer C : register(b1) { float4 value; };"
    "Texture2D<float4> tex : register(t1);"
    "SamplerState smp : register(s1);"
    "struct V { float4 pos : SV_Position; float2 v : V; };"
    "V vs(uint id : SV_VertexID) {"
    "  V o; o.pos = float4(id == 1 ? 3 : -1, id == 2 ? 3 : -1, 0, 1); o.v = float2(value.x, tex.Load(int3(0, 0, 0)).x); return o; }"
    "float4 ps(V i) : SV_Target { return float4(i.v, value.x + tex.Load(int3(0, 0, 0)).x, tex.SampleLevel(smp, float2(5, 5), 0).x); }";
  ComPtr<ID3DBlob> vsCode, psCode;
  assert(SUCCEEDED(D3DCompile(hlsl, std::strlen(hlsl), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, nullptr)));
  assert(SUCCEEDED(D3DCompile(hlsl, std::strlen(hlsl), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, nullptr)));

  auto root = tablesRootSignature(device, false);
  assert(root && tablesRootSignature(device, true));

  constexpr DXGI_FORMAT Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = { };
  pd.pRootSignature = root.Get();
  pd.VS = { vsCode->GetBufferPointer(), vsCode->GetBufferSize() };
  pd.PS = { psCode->GetBufferPointer(), psCode->GetBufferSize() };
  pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
  pd.SampleMask = ~0u;
  pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  pd.NumRenderTargets = 1u;
  pd.RTVFormats[0] = Format;
  pd.SampleDesc.Count = 1u;
  ComPtr<ID3D12PipelineState> pso;
  assert(SUCCEEDED(device->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso))));

  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  D3D12_COMMAND_QUEUE_DESC qd = { };
  assert(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
  assert(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))));
  assert(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
  assert(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));

  // 1x1 textures of one value each, by clearing them; number 0 is the target
  const float texels[] = { 0.0f, 100.0f, 4.0f, 200.0f, 16.0f };
  ComPtr<ID3D12Resource> textures[5];
  ComPtr<ID3D12DescriptorHeap> rtvs;
  D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 5u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u };
  assert(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs))));
  const D3D12_CPU_DESCRIPTOR_HANDLE target = rtvs->GetCPUDescriptorHandleForHeapStart();

  auto barrier = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER rb = { };
    rb.Transition = { res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, to };
    list->ResourceBarrier(1, &rb);
  };

  for (UINT i = 0; i < 5u; i++) {
    D3D12_HEAP_PROPERTIES hp = { };
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = { };
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = 1u;
    rd.DepthOrArraySize = rd.MipLevels = 1u;
    rd.Format = Format;
    rd.SampleDesc.Count = 1u;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    assert(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&textures[i]))));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = { target.ptr + SIZE_T(i) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV) };
    device->CreateRenderTargetView(textures[i].Get(), nullptr, rtv);
    const float color[] = { texels[i], texels[i], texels[i], texels[i] };
    list->ClearRenderTargetView(rtv, color, 0, nullptr);

    if (i)
      barrier(textures[i].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
  }

  auto buffer = [&](D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = { };
    hp.Type = type;
    D3D12_RESOURCE_DESC rd = { };
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = 1024u;
    rd.Height = rd.DepthOrArraySize = rd.MipLevels = 1u;
    rd.SampleDesc.Count = 1u;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> res;
    assert(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&res))));
    return res;
  };

  // Constant buffers at 256-byte steps of one buffer: wrong, VS, wrong, PS
  const float values[] = { 300.0f, 2.0f, 400.0f, 8.0f };
  auto upload = buffer(D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
  auto readback = buffer(D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
  uint8_t* mapped = nullptr;
  assert(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
  int cbs[4] = { };
  ComPtr<ID3D11ShaderResourceView> views[4];

  for (uint32_t i = 0; i < 4u; i++) {
    std::memcpy(mapped + 256u * i, &values[i], sizeof(float));
    g_kinds[&cbs[i]] = BindKind::DynamicCB;
    DxCopy& cb = g_copies[&cbs[i]];
    cb.resource = upload;
    cb.offset = 256u * i;
    cb.size = 256u;

    D3D11_TEXTURE2D_DESC td = { 1u, 1u, 1u, 1u, Format, { 1u, 0u }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u };
    ComPtr<ID3D11Texture2D> tex;
    assert(SUCCEEDED(d3d11->CreateTexture2D(&td, nullptr, &tex)) && SUCCEEDED(d3d11->CreateShaderResourceView(tex.Get(), nullptr, &views[i])));
    g_kinds[views[i].Get()] = BindKind::Texture;
    g_copies[views[i].Get()].resource = textures[i + 1u];
  }

  // Slot 0 clamps to the texel, slot 1 gives its border colour (1) outside the texture
  D3D11_SAMPLER_DESC sd = { };
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  ComPtr<ID3D11SamplerState> clamp, border;
  assert(SUCCEEDED(d3d11->CreateSamplerState(&sd, &clamp)));
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;
  sd.BorderColor[0] = sd.BorderColor[1] = sd.BorderColor[2] = sd.BorderColor[3] = 1.0f;
  assert(SUCCEEDED(d3d11->CreateSamplerState(&sd, &border)));

  tablesBegin();
  TableHandles tables[2];

  for (uint32_t s = 0; s < 2u; s++) {
    StageBindings b;
    b.cbUsed = b.samplerUsed = 3u;
    b.srvUsed = 3u;
    b.uavUsed = 0u;
    b.cb[0] = &cbs[2u * s];
    b.cb[1] = &cbs[2u * s + 1u];
    b.srv[0] = views[2u * s].Get();
    b.srv[1] = views[2u * s + 1u].Get();
    b.sampler[0] = clamp.Get();
    b.sampler[1] = border.Get();
    tables[s] = tablesDraw(s, b);
    assert(tables[s].ok);
  }

  ID3D12DescriptorHeap* heaps[2];
  tablesHeaps(heaps[0], heaps[1]);
  list->SetDescriptorHeaps(2, heaps);
  list->SetGraphicsRootSignature(root.Get());
  list->SetPipelineState(pso.Get());

  for (uint32_t i = 0; i < 2u * RootTables; i++)
    list->SetGraphicsRootDescriptorTable(i, tables[i / RootTables].table[i % RootTables]);

  D3D12_VIEWPORT viewport = { 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
  D3D12_RECT scissor = { 0, 0, 1, 1 };
  list->RSSetViewports(1, &viewport);
  list->RSSetScissorRects(1, &scissor);
  list->OMSetRenderTargets(1, &target, FALSE, nullptr);
  list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  list->DrawInstanced(3, 1, 0, 0);
  barrier(textures[0].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);

  D3D12_TEXTURE_COPY_LOCATION from = { textures[0].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
  D3D12_TEXTURE_COPY_LOCATION to = { readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
  to.PlacedFootprint.Footprint = { Format, 1u, 1u, 1u, 256u };
  list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);

  // Append through a table: the hidden counter goes with our copy of the buffer
  const char* append = "AppendStructuredBuffer<uint> o : register(u1); [numthreads(5, 1, 1)] void main() { o.Append(7); }";
  ComPtr<ID3DBlob> csCode;
  assert(SUCCEEDED(D3DCompile(append, std::strlen(append), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &csCode, nullptr)));
  auto csRoot = tablesRootSignature(device, true);
  D3D12_COMPUTE_PIPELINE_STATE_DESC cpd = { };
  cpd.pRootSignature = csRoot.Get();
  cpd.CS = { csCode->GetBufferPointer(), csCode->GetBufferSize() };
  ComPtr<ID3D12PipelineState> csPso;
  assert(SUCCEEDED(device->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&csPso))));
  D3D11_BUFFER_DESC ad = { 256u, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0u, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4u };
  D3D11_UNORDERED_ACCESS_VIEW_DESC av = { DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER };
  av.Buffer = { 0u, 64u, D3D11_BUFFER_UAV_FLAG_APPEND };
  ComPtr<ID3D11Buffer> appended;
  ComPtr<ID3D11UnorderedAccessView> appendUav;
  assert(SUCCEEDED(d3d11->CreateBuffer(&ad, nullptr, &appended)) && SUCCEEDED(d3d11->CreateUnorderedAccessView(appended.Get(), &av, &appendUav)));
  D3D12_HEAP_PROPERTIES gpu = { };
  gpu.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC od = upload->GetDesc();
  od.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  DxCopy& ours = g_copies[appended.Get()];
  ours.size = od.Width;
  ours.flags = od.Flags;
  assert(SUCCEEDED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &od, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&ours.resource))));
  assert(!dx12Counter(ours.resource.Get()));
  StageBindings ab;
  ab.uav[1] = appendUav.Get();
  TableHandles at = tablesDraw(2u, ab);
  auto counter = dx12Counter(ours.resource.Get());
  assert(at.ok && at.writeCount == 1u && counter && counter == dx12Counter(ours.resource.Get(), device));
  D3D12_RESOURCE_BARRIER cb = { };
  cb.Transition = { counter.Get(), 0u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS };
  list->ResourceBarrier(1, &cb);
  list->SetComputeRootSignature(csRoot.Get());
  list->SetPipelineState(csPso.Get());

  for (uint32_t i = 0; i < RootTables; i++)
    list->SetComputeRootDescriptorTable(i, at.table[i]);

  list->Dispatch(1, 1, 1);
  std::swap(cb.Transition.StateBefore, cb.Transition.StateAfter);
  cb.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  list->ResourceBarrier(1, &cb);
  list->CopyBufferRegion(readback.Get(), 512u, counter.Get(), 0u, sizeof(uint32_t));
  assert(SUCCEEDED(list->Close()));
  ID3D12CommandList* lists[] = { list.Get() };
  queue->ExecuteCommandLists(1, lists);
  assert(SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));

  const float* pixel = nullptr;
  assert(SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<float**>(&pixel)))));
  const float want[] = { 2.0f, 4.0f, 8.0f + 16.0f, 1.0f };   // VS buffer, VS texture, PS buffer + texture, PS sampler

  for (int i = 0; i < 4; i++)
    assert(std::fabs(pixel[i] - want[i]) < 0.001f);

  assert(reinterpret_cast<const uint32_t*>(pixel)[128] == 5u);   // five appends counted

  g_copies.clear();
  g_kinds.clear();
}

void testTables(ID3D12Device* device, IDXGIAdapter* warp) {
  using namespace nier;
  g_device = device;

  ComPtr<ID3D11Device> d3d11;
  assert(SUCCEEDED(D3D11CreateDevice(warp, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d3d11, nullptr, nullptr)));

  auto texture = [&] {
    D3D12_HEAP_PROPERTIES hp = { };
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd = { };
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = 4u;
    rd.DepthOrArraySize = rd.MipLevels = 1u;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.SampleDesc.Count = 1u;
    ComPtr<ID3D12Resource> res;
    assert(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res))));
    return res;
  };
  auto view = [&] {
    D3D11_TEXTURE2D_DESC td = { 4u, 4u, 1u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, { 1u, 0u }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0u, 0u };
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    assert(SUCCEEDED(d3d11->CreateTexture2D(&td, nullptr, &tex)) && SUCCEEDED(d3d11->CreateShaderResourceView(tex.Get(), nullptr, &srv)));
    g_kinds[srv.Get()] = BindKind::Texture;
    g_copies[srv.Get()].resource = texture();
    return srv;
  };

  D3D12_HEAP_PROPERTIES up = { };
  up.Type = D3D12_HEAP_TYPE_UPLOAD;
  D3D12_RESOURCE_DESC bd = { };
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 65536u;
  bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1u;
  bd.SampleDesc.Count = 1u;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> ring;
  assert(SUCCEEDED(device->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&ring))));

  int cb = 0;   // the tables never look into a constant buffer object
  g_kinds[&cb] = BindKind::DynamicCB;
  g_copies[&cb].resource = ring;
  g_copies[&cb].size = 256u;

  auto a = view(), c = view();
  StageBindings b;
  b.cbUsed = b.samplerUsed = 1u;
  b.srvUsed = 3u;
  b.uavUsed = 0u;
  b.cb[0] = &cb;
  b.srv[0] = a.Get();
  b.srv[1] = c.Get();

  tablesBegin();
  TableHandles first = tablesDraw(1u, b);
  assert(first.ok && first.table[RootCbvs].ptr != first.table[RootSrvs].ptr);

  // The constant buffer was written again: a new CBV table, the same textures without looking them up
  g_copies[&cb].offset = 256u;
  g_lookups = 0;
  TableHandles moved = tablesDraw(1u, b);
  assert(moved.ok && moved.table[RootCbvs].ptr != first.table[RootCbvs].ptr);
  assert(moved.table[RootSrvs].ptr == first.table[RootSrvs].ptr && g_lookups == 1);

  // Other textures, then the first ones again: found by content
  std::swap(b.srv[0], b.srv[1]);
  TableHandles swapped = tablesDraw(1u, b);
  assert(swapped.ok && swapped.table[RootSrvs].ptr != first.table[RootSrvs].ptr && swapped.table[RootCbvs].ptr == moved.table[RootCbvs].ptr);
  std::swap(b.srv[0], b.srv[1]);
  assert(tablesDraw(1u, b).table[RootSrvs].ptr == first.table[RootSrvs].ptr);

  // A texture whose copy was made again (as a render target now) gets a new table and is reported as read
  auto old = g_copies[a.Get()].resource;
  g_copies[a.Get()].resource = texture();
  g_copies[a.Get()].flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  g_copyVersion++;
  TableHandles remade = tablesDraw(1u, b);
  assert(remade.ok && remade.table[RootSrvs].ptr != first.table[RootSrvs].ptr);
  assert(remade.readCount == 1u && remade.reads[0] == g_copies[a.Get()].resource.Get());

  // The same as the last draw: the read target must still be reported, or it is sampled in the wrong state
  TableHandles again = tablesDraw(1u, b);
  assert(again.table[RootSrvs].ptr == remade.table[RootSrvs].ptr && again.readCount == 1u && again.reads[0] == remade.reads[0]);

  // A texture without a copy yet is not remembered: its copy may come later in the frame
  auto late = view();
  auto copy = g_copies[late.Get()];
  g_copies.erase(late.Get());
  b.srv[0] = late.Get();
  TableHandles missing = tablesDraw(1u, b);
  assert(!missing.ok);   // the draw is skipped: a null light list hangs the GPU
  g_copies[late.Get()] = copy;
  assert(tablesDraw(1u, b).ok);

  // A buffer compute fills: a dispatch can write it from the start, a draw can read it only after that
  D3D11_BUFFER_DESC ld = { 256u, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0u,
    D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4u };
  ComPtr<ID3D11Buffer> list;
  ComPtr<ID3D11ShaderResourceView> listSrv;
  ComPtr<ID3D11UnorderedAccessView> listUav;
  assert(SUCCEEDED(d3d11->CreateBuffer(&ld, nullptr, &list)) && SUCCEEDED(d3d11->CreateShaderResourceView(list.Get(), nullptr, &listSrv)));
  assert(SUCCEEDED(d3d11->CreateUnorderedAccessView(list.Get(), nullptr, &listUav)));
  D3D12_RESOURCE_DESC wd = bd;
  wd.Width = 256u;
  wd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  D3D12_HEAP_PROPERTIES gpu = { };
  gpu.Type = D3D12_HEAP_TYPE_DEFAULT;
  DxCopy filled;
  filled.size = 256u;
  filled.flags = wd.Flags;
  assert(SUCCEEDED(device->CreateCommittedResource(&gpu, D3D12_HEAP_FLAG_NONE, &wd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&filled.resource))));
  g_copies[list.Get()] = g_copies[listSrv.Get()] = filled;
  g_kinds[listSrv.Get()] = BindKind::GpuResource;

  StageBindings reader = b;
  reader.srv[0] = listSrv.Get();
  StageBindings feedback;
  feedback.srv[0] = listSrv.Get();
  assert(tablesDraw(2u, feedback).ok);   // compute may read it before (last frame's result), without making it readable for draws
  assert(!tablesDraw(1u, reader).ok);

  // An output without a copy does not stop the dispatch's other outputs
  ComPtr<ID3D11Buffer> lone;
  ComPtr<ID3D11UnorderedAccessView> loneUav;
  assert(SUCCEEDED(d3d11->CreateBuffer(&ld, nullptr, &lone)) && SUCCEEDED(d3d11->CreateUnorderedAccessView(lone.Get(), nullptr, &loneUav)));
  StageBindings cs;
  cs.uav[0] = loneUav.Get();
  cs.uav[1] = listUav.Get();
  TableHandles dispatch = tablesDraw(2u, cs);
  assert(dispatch.ok && dispatch.writeCount == 1u && dispatch.writes[0] == filled.resource.Get());
  dx12MarkWritten(dispatch.writes[0]);
  assert(tablesDraw(1u, reader).ok);

  // The next dispatch misses an input and is skipped: the list is the old one, draws must not read it until it is written
  const auto shader = std::make_shared<const std::vector<uint8_t>>(1);
  g_copies.erase(late.Get());
  g_copyVersion++;
  cs.srv[0] = late.Get();
  TableHandles skipped = tablesDraw(2u, cs);
  assert(!skipped.ok && skipped.writeCount == 1u && skipped.writes[0] == filled.resource.Get());
  assert(!drawPathDispatch(&shader, shader, skipped, 1u, 1u, 1u, nullptr, 0u));
  reader.srv[1] = nullptr;
  assert(!tablesDraw(1u, reader).ok);
  dx12MarkWritten(filled.resource.Get());
  assert(tablesDraw(1u, reader).ok);
  g_copies[late.Get()] = copy;

  // A new frame writes into another part of the heap
  tablesBegin();
  assert(tablesDraw(1u, b).table[RootCbvs].ptr != moved.table[RootCbvs].ptr);

  // The vertex stage has its own memory of the last textures
  StageBindings v = b;
  v.srv[0] = c.Get();
  TableHandles vs = tablesDraw(0u, v), ps = tablesDraw(1u, b);
  assert(vs.ok && ps.ok && vs.table[RootSrvs].ptr != ps.table[RootSrvs].ptr && tablesDraw(0u, v).table[RootSrvs].ptr == vs.table[RootSrvs].ptr);

  g_copies.clear();
  g_kinds.clear();
  testTableContents(device, d3d11.Get());
  testDispatches(device, d3d11.Get());
  testTextureUpdate(device, d3d11.Get());
  testResolve(device, d3d11.Get());
}
