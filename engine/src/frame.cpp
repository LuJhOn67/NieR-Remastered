#include "frame.h"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <vector>

#include "log.h"

using Microsoft::WRL::ComPtr;

namespace nier {

  namespace {

    struct Slot {
      ComPtr<ID3D12CommandAllocator>      allocator;
      uint64_t                            fence = 0;     // signalled when the GPU finished this slot's last frame
      std::vector<ComPtr<ID3D12Resource>> garbage;       // retired while that frame was recorded
    };

    // Render thread only, except g_ready and g_pending
    std::atomic<bool>                  g_ready, g_failed;
    ComPtr<ID3D12CommandQueue>         g_queue;
    ComPtr<ID3D12GraphicsCommandList>  g_list;
    ComPtr<ID3D12Fence>                g_fence;
    HANDLE                             g_event = nullptr;
    uint64_t                           g_fenceValue = 0;
    Slot                               g_slots[FrameSlots];
    uint32_t                           g_slot = 0;
    bool                               g_open = false;

    std::mutex                          g_pendingLock;
    std::vector<ComPtr<ID3D12Resource>> g_pending;      // retired since the current frame began

    std::atomic<uint64_t> g_frames, g_waits, g_waitTicks, g_freed, g_otherThread;
    DWORD                 g_thread = 0;                  // the thread that opened the first frame

    bool init(ID3D12Device* device) {
      D3D12_COMMAND_QUEUE_DESC qd = { };
      qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;

      if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)))
       || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))))
        return false;

      for (auto& s : g_slots) {
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))))
          return false;
      }

      if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_slots[0].allocator.Get(), nullptr,
            IID_PPV_ARGS(&g_list))))
        return false;

      g_list->Close();
      g_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
      return g_event != nullptr;
    }

    void submit() {
      g_list->Close();
      ID3D12CommandList* lists[] = { g_list.Get() };
      g_queue->ExecuteCommandLists(1, lists);
      g_queue->Signal(g_fence.Get(), ++g_fenceValue);

      Slot& s = g_slots[g_slot];
      s.fence = g_fenceValue;
      {
        std::lock_guard lock(g_pendingLock);

        for (auto& r : g_pending)
          s.garbage.push_back(std::move(r));

        g_pending.clear();
      }

      g_open = false;
      g_frames.fetch_add(1, std::memory_order_relaxed);
    }

  }


  void frameNext(ID3D12Device* device, ID3D12RootSignature* root, uint32_t frame) {
    if (!device || g_failed.load(std::memory_order_relaxed))
      return;

    if (!g_ready.load(std::memory_order_relaxed)) {
      if (!init(device)) {
        g_failed = true;
        log("dx12 frame: graphics queue FAILED, frames not submitted");
        return;
      }

      g_thread = ::GetCurrentThreadId();
      g_ready = true;
      log("dx12 frame: graphics queue ready (%u frames in flight), thread %lu", FrameSlots, g_thread);
    }

    // Recording is single-threaded: a frame change from another thread is a bug to fix before draws are recorded
    if (::GetCurrentThreadId() != g_thread)
      g_otherThread.fetch_add(1, std::memory_order_relaxed);

    if (g_open)
      submit();

    g_slot = frame % FrameSlots;
    Slot& s = g_slots[g_slot];

    if (g_fence->GetCompletedValue() < s.fence) {
      LARGE_INTEGER t0, t1;
      ::QueryPerformanceCounter(&t0);
      g_fence->SetEventOnCompletion(s.fence, g_event);
      ::WaitForSingleObject(g_event, INFINITE);
      ::QueryPerformanceCounter(&t1);
      g_waits.fetch_add(1, std::memory_order_relaxed);
      g_waitTicks.fetch_add(uint64_t(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
    }

    g_freed.fetch_add(s.garbage.size(), std::memory_order_relaxed);
    s.garbage.clear();
    s.allocator->Reset();
    g_list->Reset(s.allocator.Get(), nullptr);

    if (root)
      g_list->SetGraphicsRootSignature(root);

    g_open = true;
  }


  void frameRetire(ComPtr<ID3D12Resource> resource) {
    if (!resource || !g_ready.load(std::memory_order_acquire))
      return;                                   // no frame submitted yet: the GPU never saw it, it goes now

    std::lock_guard lock(g_pendingLock);
    g_pending.push_back(std::move(resource));
  }


  void frameReport(uint32_t seconds) {
    uint64_t frames = g_frames.exchange(0), waits = g_waits.exchange(0), ticks = g_waitTicks.exchange(0);
    uint64_t freed = g_freed.exchange(0), other = g_otherThread.exchange(0);

    if (!frames)
      return;

    LARGE_INTEGER freq;
    ::QueryPerformanceFrequency(&freq);
    size_t pending;
    {
      std::lock_guard lock(g_pendingLock);
      pending = g_pending.size();
    }
    log("%3us dx12 frame: %llu frames submitted, waited on the GPU %llu times (%.2f ms), %llu retired resources freed, "
      "%zu waiting, %llu from ANOTHER thread", seconds, static_cast<unsigned long long>(frames), static_cast<unsigned long long>(waits),
      double(ticks) * 1000.0 / double(freq.QuadPart), static_cast<unsigned long long>(freed), pending, static_cast<unsigned long long>(other));
  }

}
