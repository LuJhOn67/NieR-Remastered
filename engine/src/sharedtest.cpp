#include "sharedtest.h"

#include <d3d11_1.h>
#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>

#include "log.h"

using Microsoft::WRL::ComPtr;

namespace nier {

  namespace {

    constexpr UINT     Size = 64;                    // 64 x 64 texels, 256 bytes a row: the copy needs no padding
    constexpr uint32_t Pixel = 0xFFFF00FFu;          // R8G8B8A8_UNORM bytes FF 00 FF FF: magenta, easy to tell from zero

    // One copy of the pattern into the texture, on a queue of its own, waited for. A texture that DX12 made itself with
    // simultaneous access is promoted from COMMON; one opened from another API is moved to COPY_DEST and back by hand
    bool fill(ID3D12Device* dev, ID3D12Resource* tex, bool barriers) {
      D3D12_HEAP_PROPERTIES up = { D3D12_HEAP_TYPE_UPLOAD };
      D3D12_RESOURCE_DESC bd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, Size * Size * 4u, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                                 D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
      ComPtr<ID3D12Resource> buffer;

      if (FAILED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                              IID_PPV_ARGS(&buffer))))
        return false;

      void* mapped = nullptr;

      if (FAILED(buffer->Map(0, nullptr, &mapped)))
        return false;

      for (UINT i = 0; i < Size * Size; i++)
        static_cast<uint32_t*>(mapped)[i] = Pixel;

      buffer->Unmap(0, nullptr);

      D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT };
      ComPtr<ID3D12CommandQueue> queue;
      ComPtr<ID3D12CommandAllocator> alloc;
      ComPtr<ID3D12GraphicsCommandList> list;
      ComPtr<ID3D12Fence> fence;

      if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))
       || FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))
       || FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)))
       || FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;

      D3D12_TEXTURE_COPY_LOCATION dst = { tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
      D3D12_TEXTURE_COPY_LOCATION src = { buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
      src.PlacedFootprint.Footprint = { DXGI_FORMAT_R8G8B8A8_UNORM, Size, Size, 1, Size * 4u };
      D3D12_RESOURCE_BARRIER in = { D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, D3D12_RESOURCE_BARRIER_FLAG_NONE };
      in.Transition = { tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST };
      D3D12_RESOURCE_BARRIER out = in;
      out.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
      out.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;

      if (barriers)
        list->ResourceBarrier(1, &in);

      list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

      if (barriers)
        list->ResourceBarrier(1, &out);

      if (FAILED(list->Close()))
        return false;

      ID3D12CommandList* lists[] = { list.Get() };
      queue->ExecuteCommandLists(1, lists);
      HANDLE done = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
      bool ok = done && SUCCEEDED(queue->Signal(fence.Get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, done))
             && ::WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;

      if (done)
        ::CloseHandle(done);

      return ok;
    }

    // Copy the texture to a staging one, read it on the CPU and count the texels that hold Pixel
    uint32_t readBack(ID3D11Device* dev11, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const char* what) {
      D3D11_TEXTURE2D_DESC sd = { };
      tex->GetDesc(&sd);
      log("%s: %ux%u format %u", what, sd.Width, sd.Height, unsigned(sd.Format));
      sd.Usage = D3D11_USAGE_STAGING;
      sd.BindFlags = 0;
      sd.MiscFlags = 0;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ComPtr<ID3D11Texture2D> staging;
      D3D11_MAPPED_SUBRESOURCE m = { };

      if (FAILED(dev11->CreateTexture2D(&sd, nullptr, &staging))) {
        log("%s: the staging texture failed", what);
        return 0;
      }

      ctx->CopyResource(staging.Get(), tex);

      if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
        log("%s: reading it back failed", what);
        return 0;
      }

      uint32_t match = 0, first = *static_cast<const uint32_t*>(m.pData);

      for (UINT y = 0; y < Size && y < sd.Height; y++) {
        auto row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch);

        for (UINT x = 0; x < Size && x < sd.Width; x++)
          match += row[x] == Pixel;
      }

      ctx->Unmap(staging.Get(), 0);
      log("%s: %u of %u texels read back as written (first texel %08X, expected %08X)", what, match, Size * Size, first, Pixel);
      return match;
    }

  }


  uint32_t sharedTestRun(ID3D12Device* dev, ID3D11DeviceContext* ctx) {
    log("shared texture test: start");
    uint32_t result = 0;

    if (!ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !dev) {
      log("shared texture test: no DX12 device or no immediate D3D11 context");
      return 0;
    }

    // The render target flag is needed: without it a real D3D11 device refuses to open the texture (E_INVALIDARG),
    // found by running this against Microsoft's D3D11 in parsers_test
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC td = { D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, Size, Size, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 },
                               D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
    ComPtr<ID3D12Resource> tex;
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                              IID_PPV_ARGS(&tex));

    if (FAILED(hr)) {
      log("shared texture test: DX12 shared texture failed, 0x%08X", unsigned(hr));
      return 0;
    }

    if (!fill(dev, tex.Get(), false)) {
      log("shared texture test: filling the DX12 texture failed");
      return 0;
    }

    HANDLE handle = nullptr;
    hr = dev->CreateSharedHandle(tex.Get(), nullptr, GENERIC_ALL, nullptr, &handle);

    if (FAILED(hr)) {
      log("shared texture test: CreateSharedHandle failed, 0x%08X", unsigned(hr));
      return 0;
    }

    ComPtr<ID3D11Device> dev11;
    ComPtr<ID3D11Device1> dev11b;
    ctx->GetDevice(&dev11);
    ComPtr<ID3D11Texture2D> opened;

    if (!dev11 || FAILED(dev11.As(&dev11b)))
      log("shared texture test: the game's device has no ID3D11Device1");
    else if (FAILED(hr = dev11b->OpenSharedResource1(handle, IID_PPV_ARGS(&opened))))
      log("shared texture test: the game's D3D11 device could NOT open it, 0x%08X", unsigned(hr));
    else {
      log("shared texture test: opened in the game's device");
      result = readBack(dev11.Get(), ctx, opened.Get(), "shared texture test");
    }

    ::CloseHandle(handle);
    log("shared texture test: done");
    return result;
  }


  uint32_t sharedTestReverse(ID3D12Device* dev, ID3D11DeviceContext* ctx) {
    const char* what = "shared texture test (D3D11 makes it)";
    log("%s: start", what);

    if (!ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !dev) {
      log("%s: no DX12 device or no immediate D3D11 context", what);
      return 0;
    }

    ComPtr<ID3D11Device> dev11;
    ctx->GetDevice(&dev11);
    D3D11_TEXTURE2D_DESC d = { };
    d.Width = d.Height = Size;
    d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    ComPtr<ID3D11Texture2D> tex11;
    ComPtr<IDXGIResource1> dxgi;
    HRESULT hr = dev11->CreateTexture2D(&d, nullptr, &tex11);

    if (FAILED(hr)) {
      log("%s: the D3D11 shared texture failed, 0x%08X", what, unsigned(hr));
      return 0;
    }

    HANDLE handle = nullptr;

    if (FAILED(hr = tex11.As(&dxgi)) || FAILED(hr = dxgi->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle))) {
      log("%s: CreateSharedHandle failed, 0x%08X", what, unsigned(hr));
      return 0;
    }

    uint32_t result = 0;
    ComPtr<ID3D12Resource> opened;

    if (FAILED(hr = dev->OpenSharedHandle(handle, IID_PPV_ARGS(&opened))))
      log("%s: DX12 could NOT open it, 0x%08X", what, unsigned(hr));
    else if (!fill(dev, opened.Get(), true))
      log("%s: DX12 opened it, but writing it failed", what);
    else {
      log("%s: DX12 opened it and wrote it", what);
      result = readBack(dev11.Get(), ctx, tex11.Get(), what);
    }

    ::CloseHandle(handle);
    log("%s: done", what);
    return result;
  }

}
