// The real copy worker on the default adapter: a copy or pipeline asked for right after its creation is there, not missing
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#undef NDEBUG
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <memory>
#include <thread>
#include <vector>

#include "../src/bindings.h"
#include "../src/dds.h"
#include "../src/dx12.h"
#include "../src/fixedstate.h"
#include "../src/hooks.h"
#include "../src/log.h"
#include "../src/passes.h"
#include "../src/texpack.h"

using namespace nier;
using Microsoft::WRL::ComPtr;

static std::shared_ptr<const std::vector<uint8_t>> shader(const char* code, const char* target) {
  ComPtr<ID3DBlob> blob;
  assert(SUCCEEDED(D3DCompile(code, std::strlen(code), nullptr, nullptr, nullptr, "main", target, 0, 0, &blob, nullptr)));
  auto p = static_cast<const uint8_t*>(blob->GetBufferPointer());
  return std::make_shared<const std::vector<uint8_t>>(p, p + blob->GetBufferSize());
}

// The first bytes of a copy, read back from the GPU
static std::vector<uint8_t> readBack(ID3D12Resource* from, uint32_t bytes) {
  auto device = dx12Device();
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12CommandAllocator> allocator;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  ComPtr<ID3D12Resource> back;
  D3D12_COMMAND_QUEUE_DESC qd = { };
  D3D12_HEAP_PROPERTIES heap = { D3D12_HEAP_TYPE_READBACK };
  D3D12_RESOURCE_DESC rd = from->GetDesc(), bd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 1u << 20, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
    { 1u, 0u }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR };
  assert(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))));
  assert(SUCCEEDED(device->CreateCommandAllocator(qd.Type, IID_PPV_ARGS(&allocator))));
  assert(SUCCEEDED(device->CreateCommandList(0, qd.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
  assert(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))));
  assert(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&back))));

  if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
    list->CopyBufferRegion(back.Get(), 0, from, 0, bytes);
  } else {
    D3D12_TEXTURE_COPY_LOCATION dst = { back.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT }, src = { from, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    device->GetCopyableFootprints(&rd, 0, 1, 0, &dst.PlacedFootprint, nullptr, nullptr, nullptr);
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
  }

  list->Close();
  ID3D12CommandList* lists[] = { list.Get() };
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(fence.Get(), 1);
  fence->SetEventOnCompletion(1, nullptr);                   // no event: returns once it is done
  uint8_t* p = nullptr;
  assert(SUCCEEDED(back->Map(0, nullptr, reinterpret_cast<void**>(&p))));
  return { p, p + bytes };
}

// A game texture: DXT5, one mip, every byte `fill`
static std::vector<uint8_t> gameTexture(uint32_t size, uint8_t fill) {
  std::vector<uint8_t> d(128u + size * size, fill);
  auto head = ddsHeader(DXGI_FORMAT_BC3_UNORM, size, size, 1u, 0u);
  std::memcpy(d.data(), head.data(), 128u);
  std::memcpy(&d[84], "DXT5", 4);
  return d;
}

static int g_gameCalls;
static uint64_t gameTargets(void*, void*, void*) { g_gameCalls++; return 7u; }

// Hw classes made up of one function: a change of render targets (vf16) through our hooks reaches the game's function, and
// the draw state kept from the last draw is no longer good
static void testTargetHook() {
  static void* slots[2][54];
  static HookedClass device, context;

  for (int i = 0; i < 2; i++) {
    std::fill(std::begin(slots[i]), std::end(slots[i]), reinterpret_cast<void*>(&gameTargets));
    HookedClass& c = i ? context : device;
    c.label = "test";
    c.vtable.slots = slots[i];
    c.vtable.count = 54u;
    assert(hookClass(c));
  }

  hookFixedState(context);
  hookPasses(context, device);
  const uint64_t before = drawStateVersion();
  assert(reinterpret_cast<decltype(&gameTargets)>(slots[1][16])(nullptr, nullptr, nullptr) == 7u);
  assert(g_gameCalls == 1 && drawStateVersion() != before);

  // A clear (vf11) and a target copy (vf18) that our list does not have must still reach the game
  assert(reinterpret_cast<decltype(&gameTargets)>(slots[1][11])(nullptr, nullptr, nullptr) == 7u);
  assert(reinterpret_cast<int(*)(void*, void*, int, const int*, uint8_t)>(slots[1][18])(nullptr, nullptr, 0, nullptr, 0) == 7);
  assert(g_gameCalls == 3);

  // Same for compute dispatches (vf29 / vf30): an unrecorded dispatch must still reach the game
  static void* computeSlots[35];
  static HookedClass compute;
  std::fill(std::begin(computeSlots), std::end(computeSlots), reinterpret_cast<void*>(&gameTargets));
  compute.label = "test-compute";
  compute.vtable.slots = computeSlots;
  compute.vtable.count = 35u;
  assert(hookClass(compute));
  hookDispatch(compute);
  assert(reinterpret_cast<int(*)(void*, const uint32_t*)>(computeSlots[29])(nullptr, nullptr) == 7);
  assert(reinterpret_cast<int(*)(void*, uint64_t, uint64_t, uint64_t)>(computeSlots[30])(nullptr, 0, 0, 0) == 7);
  assert(g_gameCalls == 5);
}

// D3D11 destroys an object under its own lock while another thread, holding the bindings lock, waits for D3D11: the
// destruction must not wait for the bindings (the game froze like this, 2026-12-25). The made-up resource is that D3D11
// call: it returns only after the destruction on the other thread went through.
static const char g_gone = 0, g_goneView = 0;

struct BusyResource final : ID3D11Resource {
  bool passed = false;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void**) override { return E_NOINTERFACE; }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  void STDMETHODCALLTYPE GetDevice(ID3D11Device** out) override { *out = nullptr; }
  HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_FAIL; }
  HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_FAIL; }
  void STDMETHODCALLTYPE GetType(D3D11_RESOURCE_DIMENSION* out) override { *out = D3D11_RESOURCE_DIMENSION_UNKNOWN; }
  void STDMETHODCALLTYPE SetEvictionPriority(UINT) override { }
  UINT STDMETHODCALLTYPE GetEvictionPriority() override { return 0; }

  HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override {
    std::promise<void> done;
    auto landed = done.get_future();
    std::thread([done = std::move(done)]() mutable { bindUnregisterKey(&g_gone); done.set_value(); }).detach();
    passed = landed.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    return E_FAIL;
  }
};

static void testReleaseDuringCall() {
  const void* key = nullptr;
  BindKind kind;
  bindRegister(&g_goneView, &g_gone, BindKind::Texture);
  assert(bindFind(&g_goneView, key, kind) && key == &g_gone);
  BusyResource busy;
  bindRegisterBuffer(&busy, nullptr);
  assert(busy.passed);
  assert(!bindFind(&g_goneView, key, kind));      // and it is forgotten before anyone looks again
  bindRegister(&g_goneView, &g_gone, BindKind::Texture);
  assert(bindFind(&g_goneView, key, kind));       // a new object at the same address is not hit by the old release
  bindUnregisterKey(&g_gone);
  assert(!bindFind(&g_goneView, key, kind));
}

int main() {
  testReleaseDuringCall();
  testTargetHook();

  // Our pack holds a 256 texture for the 128 one filled with 3
  wchar_t temp[MAX_PATH];
  ::GetTempPathW(MAX_PATH, temp);
  const std::wstring root = std::wstring(temp) + L"nier_dx12_test\\", pack = root + L"nier_textures\\";
  ::CreateDirectoryW(root.c_str(), nullptr);
  ::CreateDirectoryW(pack.c_str(), nullptr);
  logInit(root);
  auto small3 = gameTexture(128u, 3u);
  wchar_t name[24];
  swprintf(name, 24, L"%016llx.dds", static_cast<unsigned long long>(textureKey(&small3[128], small3.size() - 128u, 128u, 128u)));
  auto ours = ddsHeader(DXGI_FORMAT_BC7_UNORM, 256u, 256u, 1u, 256u * 256u);
  std::memset(&ours[148], 42, 256u * 256u);
  std::ofstream(pack + name, std::ios::binary).write(reinterpret_cast<const char*>(ours.data()), std::streamsize(ours.size()));

  static int keys[400];
  std::vector<uint8_t> data(1u << 20, 7u);
  DxCopy copy;

  // Device creation takes longer than a draw may wait
  dx12MirrorBuffer(&keys[0], data.data(), 256u);
  for (int i = 0; i < 500 && dx12FindCopy(BindKind::StaticBuffer, &keys[0], copy) != DxFind::Ok; i++) {
    dx12FrameEnd();
    Sleep(10);
  }
  assert(copy.resource);

  for (int i = 1; i < 400; i++) {
    dx12FrameEnd();
    dx12MirrorBuffer(&keys[i], data.data(), uint32_t(data.size()));
    assert(dx12FindCopy(BindKind::StaticBuffer, &keys[i], copy) == DxFind::Ok && copy.resource);
    dx12ReleaseBuffer(&keys[i]);
  }

  // Copies made together keep their own bytes, also one too big for the shared upload memory
  {
    static int k[60];
    std::vector<uint8_t> big(65u << 20, 200u);
    dx12FrameEnd();
    for (int i = 0; i < 60; i++) {
      if (i % 2) {
        auto t = gameTexture(256u, uint8_t(100 + i));
        dx12MirrorTexture(&k[i], t.data(), uint32_t(t.size()), false);
      } else {
        std::vector<uint8_t> b(size_t(1000 + 77 * i), uint8_t(100 + i));
        dx12MirrorBuffer(&k[i], b.data(), uint32_t(b.size()));
      }
    }
    dx12MirrorBuffer(&keys[2], big.data(), uint32_t(big.size()));
    for (int i = 0; i < 200 && dx12FindCopy(BindKind::StaticBuffer, &keys[2], copy) != DxFind::Ok; i++)
      dx12FrameEnd();
    assert(readBack(copy.resource.Get(), 1000u) == std::vector<uint8_t>(1000u, 200u));
    for (int i = 0; i < 60; i++) {
      assert(dx12FindCopy(i % 2 ? BindKind::Texture : BindKind::StaticBuffer, &k[i], copy) == DxFind::Ok);
      assert(readBack(copy.resource.Get(), 1000u) == std::vector<uint8_t>(1000u, uint8_t(100 + i)));
    }
    dx12ReleaseBuffer(&keys[2]);
  }

  // The game's texture is there at once, ours takes its place after it; a released one does not come back
  {
    auto width = [&](const void* key) { return dx12FindCopy(BindKind::Texture, key, copy) == DxFind::Ok ? copy.resource->GetDesc().Width : 0u; };
    dx12FrameEnd();
    dx12MirrorTexture(&keys[3], small3.data(), uint32_t(small3.size()), false);
    assert(width(&keys[3]) != 0u);
    dx12MirrorTexture(&keys[4], small3.data(), uint32_t(small3.size()), false);
    dx12ReleaseTexture(&keys[4]);
    for (int i = 0; i < 300 && width(&keys[3]) != 256u; i++)
      Sleep(10);
    assert(width(&keys[3]) == 256u && readBack(copy.resource.Get(), 1000u) == std::vector<uint8_t>(1000u, 42u));
    Sleep(50);
    assert(!width(&keys[4]));
    dx12ReleaseTexture(&keys[3]);
    ::DeleteFileW((pack + name).c_str());
  }

  // The newest contents of a changing buffer can be read back; asking for more than there is fails
  std::vector<uint8_t> back;
  data[5] = 9u;
  dx12DynamicWrite(&keys[1], data.data(), 256u);
  assert(dx12DynamicRead(&keys[1], back, 128u) && back.size() == 128u && back[5] == 9u && !dx12DynamicRead(&keys[1], back, 512u));
  dx12ReleaseBuffer(&keys[1]);

  // Never created, or released: missing at once, no wait
  auto t = std::chrono::steady_clock::now();
  for (int i = 1; i < 400; i++)
    assert(dx12FindCopy(BindKind::StaticBuffer, &keys[i], copy) == DxFind::NoCopy);
  assert(dx12FindPipeline(99u) == DxPso::Pending);
  assert(std::chrono::steady_clock::now() - t < std::chrono::milliseconds(20));

  PipelineJob job;
  job.vs = shader("float4 main(uint i : SV_VertexID) : SV_Position { return i; }", "vs_5_0");
  job.ps = shader("float4 main() : SV_Target { return 1; }", "ps_5_0");
  job.key = 5u;
  dx12ValidatePipeline(job);
  DxPso pso = DxPso::Pending;
  for (int i = 0; i < 100 && pso == DxPso::Pending; i++) {   // a first build may take longer than one frame's wait
    dx12FrameEnd();
    pso = dx12FindPipeline(5u);
  }
  assert(pso == DxPso::Ok);

  std::puts("dx12_test: all checks passed");
  std::fflush(stdout);
  ::TerminateProcess(::GetCurrentProcess(), 0);              // the worker threads never end
}
