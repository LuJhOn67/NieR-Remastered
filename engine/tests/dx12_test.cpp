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
#include <memory>
#include <vector>

#include "../src/bindings.h"
#include "../src/dx12.h"

using namespace nier;
using Microsoft::WRL::ComPtr;

static std::shared_ptr<const std::vector<uint8_t>> shader(const char* code, const char* target) {
  ComPtr<ID3DBlob> blob;
  assert(SUCCEEDED(D3DCompile(code, std::strlen(code), nullptr, nullptr, nullptr, "main", target, 0, 0, &blob, nullptr)));
  auto p = static_cast<const uint8_t*>(blob->GetBufferPointer());
  return std::make_shared<const std::vector<uint8_t>>(p, p + blob->GetBufferSize());
}

int main() {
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
