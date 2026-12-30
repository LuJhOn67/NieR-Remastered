#include "preview.h"

#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <atomic>
#include <thread>
#include <utility>

#include "log.h"

using Microsoft::WRL::ComPtr;

namespace nier {

  namespace {

    constexpr UINT Images = 3u;

    std::atomic<bool>       g_on, g_failed, g_ready, g_visible;
    std::atomic<HWND>       g_game{ nullptr };
    std::atomic<uint64_t>   g_shown, g_other;
    bool                    g_started = false, g_copied = false;   // under frameList()'s lock
    ComPtr<IDXGISwapChain3> g_chain;                               // written before g_ready
    DXGI_SWAP_CHAIN_DESC1   g_desc = { };

    // The format a flip swap chain takes for a picture, UNKNOWN if it takes none
    DXGI_FORMAT chainFormat(DXGI_FORMAT f) {
      switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
          return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM:
          return DXGI_FORMAT_R10G10B10A2_UNORM;
        default:
          return DXGI_FORMAT_UNKNOWN;
      }
    }

    bool waitQueue(ID3D12CommandQueue* queue) {
      ComPtr<ID3D12Device> device;
      ComPtr<ID3D12Fence> fence;

      if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&device)))
       || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;

      HANDLE ev = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);

      if (!ev)
        return false;

      bool ok = SUCCEEDED(queue->Signal(fence.Get(), 1))
        && SUCCEEDED(fence->SetEventOnCompletion(1, ev))
        && ::WaitForSingleObject(ev, 2000) == WAIT_OBJECT_0;
      ::CloseHandle(ev);
      return ok;
    }

    HRESULT makeChain(ID3D12CommandQueue* queue, HWND window) {
      // Windows' own dxgi: the one linked by name is DXVK's in the game folder, and that refuses a DX12 queue
      wchar_t path[MAX_PATH + 16];
      ::GetSystemDirectoryW(path, MAX_PATH);
      wcscat_s(path, L"\\dxgi.dll");
      HMODULE dxgi = ::LoadLibraryW(path);
      auto make = dxgi ? reinterpret_cast<decltype(&CreateDXGIFactory2)>(::GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
      ComPtr<IDXGIFactory2> factory;
      ComPtr<IDXGISwapChain1> chain;
      HRESULT hr = make ? make(0, IID_PPV_ARGS(&factory)) : E_NOINTERFACE;

      if (SUCCEEDED(hr))
        hr = factory->CreateSwapChainForHwnd(queue, window, &g_desc, nullptr, nullptr, &chain);

      return SUCCEEDED(hr) ? chain.As(&g_chain) : hr;
    }

    // Lies exactly over the game's window while that has the focus and pictures keep coming; otherwise hidden, so it never
    // covers another program or leaves a stuck picture on screen
    void place(HWND window) {
      static uint64_t last = 0;
      static ULONGLONG moved = 0;
      uint64_t shown = g_shown.load();

      if (shown != last) {
        last = shown;
        moved = ::GetTickCount64();
      }

      HWND game = ::GetForegroundWindow();
      DWORD pid = 0;
      RECT r = { };
      ::GetWindowThreadProcessId(game, &pid);

      if (!previewOn() || !shown || ::GetTickCount64() - moved > 1000u || pid != ::GetCurrentProcessId() || game == window
       || !::GetClientRect(game, &r) || r.right <= 0 || r.bottom <= 0) {
        g_visible = false;
        ::ShowWindow(window, SW_HIDE);
        return;
      }

      g_game = game;
      ::MapWindowPoints(game, nullptr, reinterpret_cast<POINT*>(&r), 2);
      ::SetWindowPos(window, HWND_TOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS
        | (::IsWindowVisible(window) ? SWP_NOZORDER : 0u));   // on top once: overlays of other programs may go above it
      g_visible = true;
    }

    LRESULT CALLBACK windowProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
      // The mouse belongs to the game under it (same rectangle, so the same coordinates)
      if (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) {
        ::PostMessageW(g_game.load(), msg, wp, lp);
        return 0;
      }

      switch (msg) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_SETCURSOR:     ::SetCursor(nullptr); return TRUE;
        case WM_TIMER:         place(window); return 0;
        default:               return ::DefWindowProcW(window, msg, wp, lp);
      }
    }

    // A thread of its own: it must never wait for the render thread, whose Present may wait for this window
    void windowThread(ComPtr<ID3D12CommandQueue> queue) {
      WNDCLASSW wc = { };
      wc.lpfnWndProc = windowProc;
      wc.hInstance = ::GetModuleHandleW(nullptr);
      wc.lpszClassName = L"NierEnginePreview";
      ::RegisterClassW(&wc);

      // A hidden owner: scripts that look for the game's main window then never find this one. It takes no focus from the
      // game, and has no close or minimize button
      HWND owner = ::CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);
      // A tool window: programs that animate ordinary windows crash in Present when DXVK's DLLs are in the process
      HWND window = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, L"NieR DX12",
        WS_POPUP, 0, 0, 16, 16, owner, nullptr, wc.hInstance, nullptr);
      HRESULT hr = window ? makeChain(queue.Get(), window) : HRESULT_FROM_WIN32(::GetLastError());

      if (FAILED(hr)) {
        log("preview: window FAILED %08X", uint32_t(hr));
        g_failed = true;

        if (owner)
          ::DestroyWindow(owner);

        return;
      }

      log("preview: window ready, picture %ux%u format %d", g_desc.Width, g_desc.Height, int(g_desc.Format));
      ::SetTimer(window, 1, 100, nullptr);
      g_ready.store(true, std::memory_order_release);

      for (MSG m; ::GetMessageW(&m, nullptr, 0, 0) > 0; )
        ::DispatchMessageW(&m);
    }

  }


  void previewSet(bool on) {
    g_on = on;
  }


  bool previewOn() {
    return g_on.load(std::memory_order_relaxed) && !g_failed.load(std::memory_order_relaxed);
  }


  bool previewCopy(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue, ID3D12Resource* picture) {
    if (!previewOn() || g_copied)
      return false;

    D3D12_RESOURCE_DESC d = picture->GetDesc();
    DXGI_FORMAT format = chainFormat(d.Format);

    if (format == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1u) {
      g_other++;
      return false;
    }

    if (!g_started) {
      g_started = true;
      g_desc.Width = UINT(d.Width);
      g_desc.Height = d.Height;
      g_desc.Format = format;
      g_desc.SampleDesc.Count = 1u;
      g_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      g_desc.BufferCount = Images;
      g_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;       // stretched to the window
      std::thread(windowThread, ComPtr<ID3D12CommandQueue>(queue)).detach();
    }

    if (!g_ready.load(std::memory_order_acquire))
      return false;

    if (g_desc.Width != d.Width || g_desc.Height != d.Height || g_desc.Format != format) {
      if (!waitQueue(queue)) {
        g_other++;
        return false;
      }

      HRESULT hr = g_chain->ResizeBuffers(Images, UINT(d.Width), d.Height, format, 0);

      if (FAILED(hr)) {
        log("preview: ResizeBuffers %ux%u format %d FAILED %08X", UINT(d.Width), d.Height, int(format), uint32_t(hr));
        g_other++;
        return false;
      }

      g_desc.Width = UINT(d.Width);
      g_desc.Height = d.Height;
      g_desc.Format = format;
      log("preview: resized to %ux%u format %d", g_desc.Width, g_desc.Height, int(g_desc.Format));
    }

    ComPtr<ID3D12Resource> image;

    if (FAILED(g_chain->GetBuffer(g_chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&image))))
      return false;

    D3D12_RESOURCE_BARRIER b = { };
    b.Transition = { image.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST };
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION to = { image.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    D3D12_TEXTURE_COPY_LOCATION from = { picture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    g_copied = true;
    return true;
  }


  void previewPresent(bool ran) {
    if (!std::exchange(g_copied, false) || !ran)
      return;

    HRESULT hr = g_chain->Present(0, 0);

    if (SUCCEEDED(hr)) {
      g_shown++;
    } else {
      log("preview: Present FAILED %08X, preview off", uint32_t(hr));
      g_failed = true;
    }
  }


  void previewReport(uint32_t seconds) {
    static uint64_t last = 0;
    uint64_t shown = g_shown.load(), other = g_other.exchange(0);

    if (previewOn() || shown != last)
      log("%3us preview: %llu frames shown, %llu whose last target is not the window's picture", seconds,
        static_cast<unsigned long long>(shown - last), static_cast<unsigned long long>(other));

    last = shown;
  }


  uint64_t previewShown() {
    return g_shown.load();
  }


  bool previewVisible() {
    return g_visible.load(std::memory_order_relaxed);
  }

}
