#include "occlusion.h"

#include <windows.h>
#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "frame.h"
#include "log.h"
#include "slotkeep.h"

using Microsoft::WRL::ComPtr;

namespace nier {

  namespace {

    constexpr uint32_t MaxWaits = 1000u;   // then the game gets D3D11's answer: never leave it asking for ever

    struct Query {
      int      index = -1;                 // ours, in frame.cpp's ring
      uint64_t fence = 0;
      uint32_t waits = 0;
      bool     ended = false, answer = false, noted = false;
    };

    struct Pending {                       // the game's count, until ours of the same query arrives
      int      index;
      uint64_t fence, game;
    };

    std::mutex                                       g_lock;      // before frame.cpp's list lock, never after
    std::unordered_map<ID3D11Asynchronous*, Query>   g_queries;   // one entry per query object the game reuses
    std::vector<Pending>                             g_pending;
    bool                                           (*g_counting)() = nullptr;
    bool                                           (*g_answering)() = nullptr;
    KeptSlot                                         g_begin, g_end, g_get;
    std::atomic<uint64_t>                            g_counted, g_answered, g_compared, g_differ, g_lost, g_gameCount, g_ourCount;

    using BeginFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*);
    using GetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Asynchronous*, void*, UINT, UINT);

    bool occlusion(ID3D11Asynchronous* asked) {
      ComPtr<ID3D11Query> query;

      if (!asked || FAILED(asked->QueryInterface(IID_PPV_ARGS(&query))))
        return false;

      D3D11_QUERY_DESC d;
      query->GetDesc(&d);
      return d.Query == D3D11_QUERY_OCCLUSION;
    }

    // g_lock held. D3D11 often answers before our frame was even submitted: compare once ours is there
    void settle() {
      std::erase_if(g_pending, [](const Pending& p) {
        uint64_t ours;

        if (!frameQueryRead(p.index, p.fence, ours))
          return false;

        const uint64_t apart = p.game > ours ? p.game - ours : ours - p.game;
        g_compared++;

        if (apart > (p.game > ours ? p.game : ours) / 10u + 16u) {
          g_differ++;
          g_gameCount = p.game;
          g_ourCount = ours;
        }

        return true;
      });
    }

    void STDMETHODCALLTYPE beginHook(ID3D11DeviceContext* ctx, ID3D11Asynchronous* asked) {
      reinterpret_cast<BeginFn>(g_begin.original)(ctx, asked);
      g_begin.keep();

      if (!occlusion(asked))
        return;

      std::lock_guard lock(g_lock);
      settle();
      const int index = g_counting() ? frameQueryBegin() : -1;

      if (index < 0)
        g_queries.erase(asked);            // D3D11 answers this one
      else
        g_queries[asked] = { index, 0, 0, false, g_answering(), false };
    }

    void STDMETHODCALLTYPE endHook(ID3D11DeviceContext* ctx, ID3D11Asynchronous* asked) {
      reinterpret_cast<BeginFn>(g_end.original)(ctx, asked);
      g_end.keep();
      std::lock_guard lock(g_lock);
      auto it = g_queries.find(asked);

      if (it == g_queries.end() || it->second.ended)
        return;

      if (frameQueryEnd(it->second.index, it->second.fence)) {
        it->second.ended = true;
        g_counted++;
      } else {
        g_lost++;                          // our frame changed in between
        g_queries.erase(it);
      }
    }

    HRESULT STDMETHODCALLTYPE getHook(ID3D11DeviceContext* ctx, ID3D11Asynchronous* asked, void* data, UINT size, UINT flags) {
      uint64_t samples = 0;
      bool ready = false, answer = false;
      {
        std::lock_guard lock(g_lock);
        auto it = g_queries.find(asked);

        // The type again: the address of a freed occlusion query may now be another kind of query
        if (it != g_queries.end() && it->second.ended && (size == 0u || size == sizeof(samples)) && occlusion(asked)) {
          ready = frameQueryRead(it->second.index, it->second.fence, samples);
          answer = it->second.answer && !frameStopped() && it->second.waits < MaxWaits;

          if (answer && !ready)
            it->second.waits++;
        }
      }

      if (answer) {
        if (!ready)
          return S_FALSE;

        if (data && size)
          std::memcpy(data, &samples, sizeof(samples));

        g_answered++;
        return S_OK;
      }

      HRESULT hr = reinterpret_cast<GetFn>(g_get.original)(ctx, asked, data, size, flags);
      g_get.keep();

      // Both drew the frame: the counts should agree
      if (hr == S_OK && data && size == sizeof(samples)) {
        std::lock_guard lock(g_lock);
        auto it = g_queries.find(asked);

        if (it != g_queries.end() && it->second.ended && !it->second.answer && !it->second.noted && occlusion(asked)) {
          uint64_t game;
          std::memcpy(&game, data, sizeof(game));
          it->second.noted = true;

          if (g_pending.size() >= 64u)     // ours never came (a stopped queue): do not grow
            g_pending.erase(g_pending.begin());

          g_pending.push_back({ it->second.index, it->second.fence, game });
          settle();
        }
      }

      return hr;
    }

  }


  void occlusionWatch(ID3D11DeviceContext* immediate, bool (*counting)(), bool (*answering)()) {
    static std::once_flag once;

    if (!immediate || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return;

    std::call_once(once, [&] {
      g_counting = counting;
      g_answering = answering;
      void** slots = *reinterpret_cast<void***>(immediate);

      // GetData first: it passes everything on until Begin has noted a query
      if (!g_get.install(slots + 29, reinterpret_cast<void*>(&getHook))
       || !g_end.install(slots + 28, reinterpret_cast<void*>(&endHook))
       || !g_begin.install(slots + 27, reinterpret_cast<void*>(&beginHook)))
        return log("occlusion: D3D11 queries could NOT be hooked: wrong counts with the game's draws left out");

      log("occlusion: D3D11 Begin / End / GetData hooked");
    });
  }


  void occlusionKeep() {
    g_begin.keep();
    g_end.keep();
    g_get.keep();
  }


  uint64_t occlusionReport(uint32_t seconds, uint64_t* differOut) {
    {
      std::lock_guard lock(g_lock);
      settle();
    }

    const uint64_t counted = g_counted.exchange(0), answered = g_answered.exchange(0), compared = g_compared.exchange(0), differ = g_differ.exchange(0),
      lost = g_lost.exchange(0);

    if (differOut)
      *differOut = differ;

    if (counted || compared || lost)
      log("%3us occlusion queries: %llu counted on DX12, %llu answered from it, %llu compared with the game's, %llu differ (last: game %llu, ours %llu), "
        "%llu cut by a frame change", seconds, static_cast<unsigned long long>(counted), static_cast<unsigned long long>(answered), static_cast<unsigned long long>(compared),
        static_cast<unsigned long long>(differ), static_cast<unsigned long long>(g_gameCount.load()),
        static_cast<unsigned long long>(g_ourCount.load()), static_cast<unsigned long long>(lost));

    return compared;
  }

}
