// The descriptor tables against a software D3D11 / D3D12 device, with made-up copies instead of the game's
#undef NDEBUG
#include <cassert>
#include <map>

#include <d3d11.h>
#include <d3d12.h>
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
    return DxFind::Ok;
  }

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
  g_copies[late.Get()] = copy;
  assert(tablesDraw(1u, b).table[RootSrvs].ptr != missing.table[RootSrvs].ptr);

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
}
