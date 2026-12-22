// The descriptor tables against a software D3D11 / D3D12 device, with made-up copies instead of the game's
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
#include "../src/dx12.h"
#include "../src/tables.h"

using Microsoft::WRL::ComPtr;

namespace {

  ID3D12Device* g_device = nullptr;
  std::map<const void*, nier::BindKind> g_kinds;
  std::map<const void*, nier::DxCopy> g_copies;
  int g_lookups = 0;

}

namespace nier {

  // What tables.cpp asks the rest of the engine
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

  DxFind dx12FindCopy(BindKind, const void* key, DxCopy& copy) {
    g_lookups++;
    auto it = g_copies.find(key);

    if (it == g_copies.end())
      return DxFind::NoCopy;

    copy = it->second;
    return dx12Filled(copy);
  }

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
}
