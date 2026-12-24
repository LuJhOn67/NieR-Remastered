#include "hooks.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "bindings.h"
#include "buffers.h"
#include "draws.h"
#include "dx12.h"
#include "drawpath.h"
#include "dynamic.h"
#include "log.h"
#include "passes.h"
#include "shaders.h"
#include "state.h"
#include "textures.h"

namespace nier {

  // mov rax, &count ; lock inc qword [rax] ; mov rax, original ; jmp rax
  // rax is volatile at a call boundary in the Win64 ABI, so the thunk needs no saving.
  constexpr size_t ThunkSize = 32u;

  static uint8_t* makeThunk(uint8_t* at, uint64_t* counter, void* target) {
    uint8_t* p = at;
    *p++ = 0x48; *p++ = 0xB8; std::memcpy(p, &counter, 8); p += 8;   // mov rax, imm64
    *p++ = 0xF0; *p++ = 0x48; *p++ = 0xFF; *p++ = 0x00;              // lock inc qword ptr [rax]
    *p++ = 0x48; *p++ = 0xB8; std::memcpy(p, &target, 8); p += 8;    // mov rax, imm64
    *p++ = 0xFF; *p++ = 0xE0;                                         // jmp rax
    while (p < at + ThunkSize)
      *p++ = 0xCC;
    return at;
  }

  bool hookClass(HookedClass& cls) {
    uint32_t n = cls.vtable.count;

    if (!cls.vtable.slots || !n)
      return false;

    cls.original = new void*[n];
    cls.counts = new uint64_t[n]();
    cls.totals = new uint64_t[n]();
    std::memcpy(cls.original, cls.vtable.slots, n * sizeof(void*));

    auto thunks = static_cast<uint8_t*>(::VirtualAlloc(nullptr, n * ThunkSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));

    if (!thunks)
      return false;

    for (uint32_t i = 0; i < n; i++)
      makeThunk(thunks + i * ThunkSize, &cls.counts[i], cls.original[i]);

    ::FlushInstructionCache(::GetCurrentProcess(), thunks, n * ThunkSize);

    // The vtable is in .rdata: make it writable only while the slots are swapped
    DWORD old = 0;

    if (!::VirtualProtect(cls.vtable.slots, n * sizeof(void*), PAGE_READWRITE, &old))
      return false;

    for (uint32_t i = 0; i < n; i++)
      cls.vtable.slots[i] = thunks + i * ThunkSize;

    ::VirtualProtect(cls.vtable.slots, n * sizeof(void*), old, &old);

    log("hooked %s: %u slots (thunks at %p)", cls.label, n, static_cast<void*>(thunks));
    return true;
  }

  struct Reporter {
    HookedClass* classes;
    uint32_t     count;
  };

  static DWORD WINAPI reporterThread(void* param) {
    auto r = static_cast<Reporter*>(param);

    for (uint32_t tick = 1; ; tick++) {
      ::Sleep(10000);

      for (uint32_t c = 0; c < r->count; c++) {
        HookedClass& cls = r->classes[c];

        if (!cls.counts)
          continue;

        // Calls per slot in the last 10 s, busiest first
        std::vector<std::pair<uint64_t, uint32_t>> busy;

        for (uint32_t i = 0; i < cls.vtable.count; i++) {
          // Counters only grow (passes.cpp uses one as the frame id); this thread keeps the last snapshot
          uint64_t now = *reinterpret_cast<volatile uint64_t*>(&cls.counts[i]);
          uint64_t v = now - cls.totals[i];
          cls.totals[i] = now;

          if (v)
            busy.emplace_back(v, i);
        }

        std::sort(busy.rbegin(), busy.rend());

        char line[900];
        int len = snprintf(line, sizeof(line), "%3us %-8s", tick * 10u, cls.label);

        for (size_t k = 0; k < busy.size() && k < 14 && len < int(sizeof(line)) - 24; k++)
          len += snprintf(line + len, sizeof(line) - len, " vf%u:%llu", busy[k].second, static_cast<unsigned long long>(busy[k].first));

        log("%s", busy.empty() ? (std::string(line) + " (idle)").c_str() : line);
      }

      reportDraws(tick * 10u);
      reportTextures(tick * 10u);
      reportBuffers(tick * 10u);
      reportDynamic(tick * 10u);
      reportPasses(tick * 10u);
      reportShaders(tick * 10u);
      reportBindings(tick * 10u);
      reportState(tick * 10u);
      dx12Report(tick * 10u);
      drawPathSkips(tick * 10u);
    }
  }

  bool patchSlot(HookedClass& cls, uint32_t slot, void* hook) {
    DWORD old = 0;
    void** p = cls.vtable.slots + slot;

    if (!::VirtualProtect(p, sizeof(void*), PAGE_READWRITE, &old))
      return false;

    *p = hook;
    ::VirtualProtect(p, sizeof(void*), old, &old);
    return true;
  }


  void startReporter(HookedClass* classes, uint32_t count) {
    auto r = new Reporter{ classes, count };
    ::CloseHandle(::CreateThread(nullptr, 0, reporterThread, r, 0, nullptr));
  }

}
