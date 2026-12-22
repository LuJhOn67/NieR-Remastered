// The shader hooks with a made-up device: which draws ask for a new pipeline
#undef NDEBUG
#include <cassert>
#include <windows.h>

#include "../src/dx12.h"
#include "../src/shaders.h"

namespace {

  std::vector<nier::PipelineJob> g_jobs;

  int __fastcall made(void*, void*, void*, void*) {
    return 1;
  }

}

namespace nier {

  // What shaders.cpp asks the rest of the engine
  Game& game() {
    static Game g;
    g.base = reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));   // no .rdata range: no vertex element tables
    return g;
  }

  bool patchSlot(HookedClass& cls, uint32_t slot, void* hook) {
    cls.vtable.slots[slot] = hook;
    return true;
  }

  void dx12ValidatePipeline(PipelineJob job) {
    g_jobs.push_back(std::move(job));
  }

}

void testShaders() {
  using namespace nier;
  void* original[26];
  void* slots[26];

  for (auto& f : original)
    f = reinterpret_cast<void*>(&made);

  HookedClass device;
  device.vtable.slots = slots;
  device.vtable.count = 26u;
  device.original = original;
  hookShaders(device);

  int vs = 0, ps = 0;                       // their addresses are the game's impl pointers
  auto create = [&](uint32_t slot, void* impl, uint8_t contents) {
    uint8_t code[64] = { contents };
    void* hw[2] = { nullptr, impl };
    const uint64_t desc[3] = { 0u, reinterpret_cast<uintptr_t>(code), sizeof(code) };

    if (slot == 23u)
      reinterpret_cast<int(__fastcall*)(void*, void*, const void*)>(slots[slot])(nullptr, hw, desc);
    else
      reinterpret_cast<int(__fastcall*)(void*, void*, const void*, uint64_t)>(slots[slot])(nullptr, hw, code, sizeof(code));
  };
  auto draw = [&] { return notePipeline(&vs, &ps, nullptr, nullptr, 3u); };

  create(23u, &vs, 1u);
  create(24u, &ps, 2u);
  const uint64_t first = draw();
  assert(g_jobs.size() == 1u && draw() == first && g_jobs.size() == 1u);

  // The same shader made again at its address: the pipeline stays
  create(24u, &ps, 2u);
  assert(draw() == first && g_jobs.size() == 1u);

  // Another one there: a new pipeline, from the new contents
  create(24u, &ps, 3u);
  assert(draw() != first && g_jobs.size() == 2u && (*g_jobs[1].ps)[0] == 3u && g_jobs[1].key == draw());
}
