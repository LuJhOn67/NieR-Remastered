#include "frame.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cwchar>
#include <mutex>
#include <thread>
#include <vector>

#include "log.h"
#include "preview.h"

using Microsoft::WRL::ComPtr;

namespace nier {

  namespace {

    struct Slot {
      ComPtr<ID3D12CommandAllocator>      allocator;
      uint64_t                            fence = 0;     // signalled when the GPU finished this slot's last frame
      std::vector<ComPtr<ID3D12Resource>> garbage;       // retired while that frame was recorded
      std::vector<FrameNote>              notes;         // its draws and dispatches, in order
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
    std::mutex                         g_listLock;     // g_list and g_open: frame changes vs. recording threads
    uint64_t                           g_listId = 0;   // under g_listLock

    std::mutex                          g_pendingLock;
    std::vector<ComPtr<ID3D12Resource>> g_pending;      // retired since the current frame began

    // How far the GPU is in each slot's list: {draws finished, draws started}. In our own memory, so that it can still be
    // read after the device is removed. Without them (an old driver) a hang report only says why
    ComPtr<ID3D12GraphicsCommandList2> g_list2;
    ComPtr<ID3D12Resource>             g_markBuffer;
    volatile uint32_t*                 g_marks = nullptr;

    void initMarks(ID3D12Device* device) {
      ComPtr<ID3D12Device3> device3;
      ComPtr<ID3D12Heap> heap;
      constexpr UINT64 Size = 65536u;
      void* memory = ::VirtualAlloc(nullptr, Size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);

      if (!memory || FAILED(g_list.As(&g_list2)) || FAILED(device->QueryInterface(IID_PPV_ARGS(&device3)))
       || FAILED(device3->OpenExistingHeapFromAddress(memory, IID_PPV_ARGS(&heap))))
        return;

      D3D12_RESOURCE_DESC d = { };
      d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      d.Width = Size;
      d.Height = d.DepthOrArraySize = d.MipLevels = 1;
      d.SampleDesc.Count = 1;
      d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      d.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;

      if (SUCCEEDED(device->CreatePlacedResource(heap.Get(), 0, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_markBuffer))))
        g_marks = static_cast<volatile uint32_t*>(memory);
    }

    std::atomic<uint64_t> g_frames, g_waits, g_waitTicks, g_freed, g_otherThread;
    DWORD                 g_thread = 0;                  // the thread that opened the first frame

    // Occlusion counts of what we record. shortcut: a ring, a count is read before 256 later ones began (the game reads
    // its own within a few frames, about 2 a frame)
    constexpr uint32_t       Queries = 256u;
    ComPtr<ID3D12QueryHeap>  g_queryHeap;
    ComPtr<ID3D12Resource>   g_queryBuffer;
    const volatile uint64_t* g_queryCounts = nullptr;
    uint32_t                 g_queryNext = 0;         // under g_listLock, as g_queriesOpen
    std::vector<uint32_t>    g_queriesOpen;

    constexpr uint32_t       Values = 1u << 16;         // frameCopyValue's ring
    ComPtr<ID3D12Resource>   g_valueBuffer;
    const volatile uint32_t* g_values = nullptr;
    uint64_t                 g_valueNext = 0;         // under g_listLock

    void initQueries(ID3D12Device* device) {
      D3D12_QUERY_HEAP_DESC qh = { D3D12_QUERY_HEAP_TYPE_OCCLUSION, Queries };
      D3D12_HEAP_PROPERTIES back = { D3D12_HEAP_TYPE_READBACK };
      D3D12_RESOURCE_DESC d = { };
      d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      d.Width = Queries * sizeof(uint64_t);
      d.Height = d.DepthOrArraySize = d.MipLevels = 1;
      d.SampleDesc.Count = 1;
      d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      void* counts = nullptr;

      if (SUCCEEDED(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&g_queryHeap)))
       && SUCCEEDED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&g_queryBuffer)))
       && SUCCEEDED(g_queryBuffer->Map(0, nullptr, &counts)))
        g_queryCounts = static_cast<const volatile uint64_t*>(counts);

      d.Width = Values * sizeof(uint32_t);

      if (SUCCEEDED(device->CreateCommittedResource(&back, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&g_valueBuffer)))
       && SUCCEEDED(g_valueBuffer->Map(0, nullptr, &counts)))
        g_values = static_cast<const volatile uint32_t*>(counts);
    }

    // g_listLock held, list open
    void endQuery(uint32_t i) {
      g_list->EndQuery(g_queryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, i);
      g_list->ResolveQueryData(g_queryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, i, 1, g_queryBuffer.Get(), i * sizeof(uint64_t));
    }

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
      initMarks(device);
      initQueries(device);
      g_event = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
      return g_event != nullptr;
    }

    // Where a stuck thread is: suspend it, unwind up to 16 frames, resume, then name the modules (after the resume, so
    // a lock the thread holds cannot block the naming). Diagnostics for freezes inside other DLLs (ReShade, NGX)
    void logStack(DWORD threadId) {
      HANDLE t = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, threadId);

      if (!t)
        return;

      DWORD64 pcs[16];
      int n = 0;

      if (::SuspendThread(t) != DWORD(-1)) {
        CONTEXT c = { };
        c.ContextFlags = CONTEXT_FULL;

        __try {
          if (::GetThreadContext(t, &c)) {
            for (; n < 16 && c.Rip; n++) {
              pcs[n] = c.Rip;
              DWORD64 base = 0;
              auto fn = ::RtlLookupFunctionEntry(c.Rip, &base, nullptr);

              if (!fn) {                            // leaf function: the return address is on top of the stack
                c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
                c.Rsp += 8;
                continue;
              }

              void* handler = nullptr;
              DWORD64 frame = 0;
              ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c.Rip, fn, &c, &handler, &frame, nullptr);
            }
          }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
          // pcs[0..n) are good: the stack read for frame n failed
        }

        ::ResumeThread(t);
      }

      ::CloseHandle(t);

      for (int i = 0; i < n; i++) {
        HMODULE m = nullptr;
        wchar_t path[MAX_PATH] = L"?";

        if (::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
              reinterpret_cast<LPCWSTR>(pcs[i]), &m))
          ::GetModuleFileNameW(m, path, MAX_PATH);

        const wchar_t* name = wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path;
        log("    #%d %ls+0x%llX", i, name, static_cast<unsigned long long>(pcs[i] - reinterpret_cast<DWORD64>(m)));
      }
    }

    void logOtherThreads() {
      HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);

      if (snap == INVALID_HANDLE_VALUE)
        return;

      THREADENTRY32 te = { sizeof(te) };
      DWORD self = ::GetCurrentThreadId(), pid = ::GetCurrentProcessId();

      for (BOOL ok = ::Thread32First(snap, &te); ok; ok = ::Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == self || te.th32ThreadID == g_thread)
          continue;

        log("  thread %lu:", te.th32ThreadID);
        logStack(te.th32ThreadID);
      }

      ::CloseHandle(snap);
    }

    // A minimized game stops its frames on purpose: no stack dumps then
    bool gameMinimized() {
      bool minimized = false;
      ::EnumWindows([](HWND w, LPARAM out) -> BOOL {
        DWORD pid = 0;
        ::GetWindowThreadProcessId(w, &pid);

        if (pid == ::GetCurrentProcessId() && ::IsWindowVisible(w) && ::IsIconic(w))
          *reinterpret_cast<bool*>(out) = true;

        return TRUE;
      }, reinterpret_cast<LPARAM>(&minimized));
      return minimized;
    }

    std::atomic<double> g_parts[4];   // lock, submit, GPU wait, free (ms)

    double ticksMs(int64_t t) {
      static LARGE_INTEGER f = [] { LARGE_INTEGER x; ::QueryPerformanceFrequency(&x); return x; }();
      return 1000.0 * double(t) / double(f.QuadPart);
    }

    // Releasing a D3D12 buffer costs up to 17 ms (the lag spikes in the log), so it is done on a thread of its own: the
    // GPU is finished with these resources already (their frame's fence passed)
    std::mutex                                       g_freeLock;
    std::condition_variable                          g_freeWake;
    std::vector<std::vector<ComPtr<ID3D12Resource>>> g_freeQueue;
    std::once_flag                                   g_freeStart;

    void freeLater(std::vector<ComPtr<ID3D12Resource>>&& list) {
      if (list.empty())
        return;

      std::call_once(g_freeStart, [] {
        std::thread([] {
          for (;;) {
            std::vector<std::vector<ComPtr<ID3D12Resource>>> batch;
            {
              std::unique_lock lock(g_freeLock);
              g_freeWake.wait(lock, [] { return !g_freeQueue.empty(); });
              batch.swap(g_freeQueue);
            }
          }                                           // batch goes out of scope here: the resources are released
        }).detach();
      });
      {
        std::lock_guard lock(g_freeLock);
        g_freeQueue.push_back(std::move(list));
      }
      g_freeWake.notify_one();
    }

    uint32_t g_refused = 0;

    void submit() {
      // A list cannot close with a query open: the game's End did not come in this frame
      for (uint32_t i : g_queriesOpen)
        endQuery(i);

      g_queriesOpen.clear();

      // A refused command shows here; running the list anyway removes the device. Left out, every resource is still in the
      // state the next list expects: a list ends with them as it found them
      HRESULT hr = g_list->Close();

      if (SUCCEEDED(hr)) {
        ID3D12CommandList* lists[] = { g_list.Get() };
        g_queue->ExecuteCommandLists(1, lists);
      } else if (g_refused++ < 8u) {
        log("dx12 frame: commands REFUSED %08X, frame of %zu draws and dispatches left out", uint32_t(hr), g_slots[g_slot].notes.size());
      }

      previewPresent(SUCCEEDED(hr));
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


  void frameLastParts(double out[4]) {
    for (int i = 0; i < 4; i++)
      out[i] = g_parts[i].load(std::memory_order_relaxed);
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

    // The game changes frames on its main thread and draws on another: g_listLock keeps recording and frame changes apart
    if (::GetCurrentThreadId() != g_thread)
      g_otherThread.fetch_add(1, std::memory_order_relaxed);

    LARGE_INTEGER p0, p1, p2, p3, p4;
    ::QueryPerformanceCounter(&p0);
    std::lock_guard listLock(g_listLock);
    ::QueryPerformanceCounter(&p1);

    if (g_open)
      submit();

    ::QueryPerformanceCounter(&p2);
    g_parts[0].store(ticksMs(p1.QuadPart - p0.QuadPart), std::memory_order_relaxed);
    g_parts[1].store(ticksMs(p2.QuadPart - p1.QuadPart), std::memory_order_relaxed);
    g_parts[2].store(0.0, std::memory_order_relaxed);

    const uint32_t last = g_slot;
    g_slot = frame % FrameSlots;
    Slot& s = g_slots[g_slot];
    const uint64_t done = g_fence->GetCompletedValue();
    const bool lost = done == UINT64_MAX;         // a removed device: every fence counts as passed
    bool stuck = false;

    if (!lost && done < s.fence) {
      LARGE_INTEGER t0, t1;
      ::QueryPerformanceCounter(&t0);
      g_fence->SetEventOnCompletion(s.fence, g_event);

      // Never hang the game on our queue (a layer such as ReShade may hold it): log why and stop submitting
      stuck = ::WaitForSingleObject(g_event, 2000) == WAIT_TIMEOUT;
      ::QueryPerformanceCounter(&t1);
      g_parts[2].store(ticksMs(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
      g_waits.fetch_add(1, std::memory_order_relaxed);
      g_waitTicks.fetch_add(uint64_t(t1.QuadPart - t0.QuadPart), std::memory_order_relaxed);
    }

    if (lost || stuck) {
      log("dx12 frame: %s (fence %llu, completed %llu, device removed reason %08X): graphics queue STOPPED, frames no longer submitted",
        lost ? "the device is gone" : "GPU did not reach the fence in 2 s", static_cast<unsigned long long>(s.fence),
        static_cast<unsigned long long>(done), uint32_t(device->GetDeviceRemovedReason()));
      g_failed = true;

      // Windows resets the GPU a moment after our 2 s: wait for that on a thread of its own, not on the game's
      const uint32_t slot = lost ? last : g_slot;
      std::thread([dev = ComPtr<ID3D12Device>(device), notes = g_slots[slot].notes, slot] {
        for (int i = 0; i < 100 && dev->GetDeviceRemovedReason() == S_OK; i++)
          ::Sleep(100);

        frameLogHang(dev.Get(), notes, slot);
      }).detach();
      return;
    }

    ::QueryPerformanceCounter(&p3);
    g_freed.fetch_add(s.garbage.size(), std::memory_order_relaxed);
    freeLater(std::move(s.garbage));
    s.garbage.clear();
    s.notes.clear();

    if (g_marks)
      g_marks[2u * g_slot] = g_marks[2u * g_slot + 1u] = 0u;

    ::QueryPerformanceCounter(&p4);
    g_parts[3].store(ticksMs(p4.QuadPart - p3.QuadPart), std::memory_order_relaxed);
    s.allocator->Reset();

    // After a refused Close the list never resets again: a new one. If that fails too, this frame has no list
    if (!g_list || FAILED(g_list->Reset(s.allocator.Get(), nullptr))) {
      if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), nullptr, IID_PPV_ARGS(&g_list))))
        return;

      g_list.As(&g_list2);                        // the hang marks go on it
    }

    if (root)
      g_list->SetGraphicsRootSignature(root);

    g_open = true;
    g_listId++;
  }


  uint64_t frameFence() {
    return g_fenceValue + 1u;
  }


  bool frameDone(uint64_t value) {
    return g_ready.load(std::memory_order_acquire) && !g_failed.load(std::memory_order_relaxed)
        && g_fence->GetCompletedValue() >= value;
  }


  void frameRetire(ComPtr<ID3D12Resource> resource) {
    if (!resource || !g_ready.load(std::memory_order_acquire) || g_failed.load(std::memory_order_relaxed))
      return;                                   // no frame submitted yet, or the queue stopped: it goes now

    std::lock_guard lock(g_pendingLock);
    g_pending.push_back(std::move(resource));
  }


  int frameQueryBegin() {
    if (!g_ready.load(std::memory_order_acquire))
      return -1;

    std::lock_guard lock(g_listLock);

    if (!g_open || !g_queryCounts || g_failed.load(std::memory_order_relaxed))
      return -1;

    const uint32_t i = g_queryNext++ % Queries;
    g_list->BeginQuery(g_queryHeap.Get(), D3D12_QUERY_TYPE_OCCLUSION, i);
    g_queriesOpen.push_back(i);
    return int(i);
  }


  bool frameQueryEnd(int index, uint64_t& fence) {
    std::lock_guard lock(g_listLock);
    auto it = std::find(g_queriesOpen.begin(), g_queriesOpen.end(), uint32_t(index));

    if (it == g_queriesOpen.end() || !g_open)
      return false;

    endQuery(*it);
    g_queriesOpen.erase(it);
    fence = g_fenceValue + 1u;
    return true;
  }


  bool frameQueryRead(int index, uint64_t fence, uint64_t& samples) {
    if (!frameDone(fence))
      return false;

    samples = g_queryCounts[index];
    return true;
  }


  FrameValue frameCopyValue(ID3D12Resource* src, uint64_t offset, uint32_t words) {
    if (!g_open || !g_values || !words || words > Values || g_failed.load(std::memory_order_relaxed))
      return { };

    if (g_valueNext % Values + words > Values)
      g_valueNext += Values - g_valueNext % Values;    // in one piece: the rest of the ring is skipped

    const uint64_t seq = g_valueNext;
    g_valueNext += words;
    g_list->CopyBufferRegion(g_valueBuffer.Get(), seq % Values * sizeof(uint32_t), src, offset, words * sizeof(uint32_t));
    return { seq, g_fenceValue + 1u };
  }


  bool frameReadValue(const FrameValue& value, uint32_t* out, uint32_t words) {
    if (!value.fence || !frameDone(value.fence))
      return false;

    std::lock_guard lock(g_listLock);

    if (g_valueNext - value.seq > Values)
      return false;

    for (uint32_t i = 0; i < words; i++)
      out[i] = g_values[value.seq % Values + i];

    return true;
  }


  FrameList frameList() {
    FrameList out;

    if (!g_ready.load(std::memory_order_acquire))
      return out;

    out.lock = std::unique_lock(g_listLock);

    if (g_open && !g_failed.load(std::memory_order_relaxed)) {
      out.list = g_list.Get();
      out.queue = g_queue.Get();
      out.id = g_listId;
    }

    return out;
  }


  void frameNote(const FrameNote& note) {
    Slot& s = g_slots[g_slot];
    s.notes.push_back(note);

    if (!g_list2 || !g_marks)
      return;

    auto at = g_markBuffer->GetGPUVirtualAddress() + 8u * g_slot;
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER w[2] = { { at, UINT32(s.notes.size()) }, { at + 4u, UINT32(s.notes.size()) } };
    const D3D12_WRITEBUFFERIMMEDIATE_MODE modes[2] = { D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN };
    g_list2->WriteBufferImmediate(2, w, modes);
  }


  bool frameStopped() {
    return g_failed.load(std::memory_order_relaxed);
  }


  void frameTraceHangs() {
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;

    if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred))))
      return;

    dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
  }


  bool frameMarks(uint32_t slot, uint32_t& finished, uint32_t& started) {
    if (!g_marks)
      return false;

    finished = g_marks[2u * slot];
    started = g_marks[2u * slot + 1u];
    return true;
  }


  void frameLogHang(ID3D12Device* device, const std::vector<FrameNote>& notes, uint32_t slot) {
    log("GPU hang: device removed reason %08X, the frame had %zu draws and dispatches", uint32_t(device->GetDeviceRemovedReason()),
      notes.size());
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    D3D12_DRED_PAGE_FAULT_OUTPUT fault = { };

    if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dred))) && SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault))) {
      log("  page fault at %llX", static_cast<unsigned long long>(fault.PageFaultVA));

      for (auto n = fault.pHeadExistingAllocationNode; n; n = n->pNext)
        log("    in a live allocation of type %d", int(n->AllocationType));

      for (auto n = fault.pHeadRecentFreedAllocationNode; n; n = n->pNext)
        log("    in a FREED allocation of type %d", int(n->AllocationType));
    }

    uint32_t finished, started;

    if (!frameMarks(slot, finished, started)) {
      log("  no marks from this driver: the draw is unknown");
      return;
    }

    // Draws the GPU finished, in order, and draws it had started by then: the one that hangs is between the
    // two, or the next one (a draw's marks are written after it)
    log("  the GPU finished %u and started %u of them (the running one, or a clear or copy just before it):", finished, started);

    for (size_t i = finished > 8u ? finished - 8u : 0u; i < notes.size() && i < size_t(started) + 3u && i < size_t(finished) + 60u; i++)
      log("    %s #%zu: kind %u, PSO %llX, count %u, instances %u", i < finished ? "done    " : i <= started ? "RUNNING " : "not yet ",
        i, notes[i].kind, static_cast<unsigned long long>(notes[i].pso), notes[i].count, notes[i].instances);

    if (g_hangDump)
      g_hangDump(notes, finished, started);

    log("  end of the GPU hang report");
  }


  void frameReport(uint32_t seconds) {
    previewReport(seconds);
    uint64_t frames = g_frames.exchange(0), waits = g_waits.exchange(0), ticks = g_waitTicks.exchange(0);
    uint64_t freed = g_freed.exchange(0), other = g_otherThread.exchange(0);

    static uint32_t emptyReports = 0, shown = 0;

    if (frames)
      emptyReports = 0;

    if (!frames) {
      // Frames stopped for 20 s while the queue runs and the game is not minimized: the render thread is stuck
      // somewhere, show where (first 3 times). Suspending threads of a healthy game could deadlock it, hence the checks.
      if (++emptyReports >= 2u && g_ready.load() && !g_failed.load() && !gameMinimized() && shown++ < 3u) {
        log("%3us dx12 frame: NO frames in the last 20 s, render thread %lu is at:", seconds, g_thread);
        logStack(g_thread);

        // The first time also every other thread: a render thread waiting inside D3D11 waits for another one
        // (DXVK's submit thread, ReShade, NGX), and that one shows who holds what
        if (shown == 1u)
          logOtherThreads();
      }

      return;
    }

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
